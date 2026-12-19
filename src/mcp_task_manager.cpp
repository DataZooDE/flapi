#include "mcp_task_manager.hpp"

#include "runtime_metrics.hpp"

#include <cstdio>
#include <iomanip>
#include <random>
#include <sstream>

namespace flapi {

void MCPTaskManager::markFinishedLocked(Entry& entry) {
    entry.task.finished_at = std::chrono::steady_clock::now();
    // The tool series times the execution alone (a worker has no request in
    // scope). This is the number a caller experienced: submit to terminal,
    // including the wait behind busy workers.
    RuntimeMetrics::instance().recordMcpTask(
        entry.task.tool_name, entry.task.status != Status::Failed,
        std::chrono::duration_cast<std::chrono::microseconds>(entry.task.finished_at - entry.task.created_at));
}

MCPTaskManager::MCPTaskManager(size_t workers, size_t queue_depth, SqlExec sql_exec)
    : sql_exec_(std::move(sql_exec)), queue_depth_(queue_depth) {
    if (workers == 0) {
        workers = 1;
    }
    recoverTasks();  // no-op without persistence
    for (size_t i = 0; i < workers; ++i) {
        workers_.emplace_back([this] { workerLoop(); });
    }
}

namespace {
// DuckDB single-quote escaping for string literals.
std::string sqlLit(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') {
            out += "''";
        } else {
            out += c;
        }
    }
    out += "'";
    return out;
}

std::string statusToString(MCPTaskManager::Status s) {
    switch (s) {
        case MCPTaskManager::Status::Working:   return "working";
        case MCPTaskManager::Status::Completed: return "completed";
        case MCPTaskManager::Status::Failed:    return "failed";
        case MCPTaskManager::Status::Cancelled: return "cancelled";
    }
    return "working";
}

MCPTaskManager::Status statusFromString(const std::string& s) {
    if (s == "completed") {
        return MCPTaskManager::Status::Completed;
    }
    if (s == "failed") {
        return MCPTaskManager::Status::Failed;
    }
    if (s == "cancelled") {
        return MCPTaskManager::Status::Cancelled;
    }
    return MCPTaskManager::Status::Working;
}
} // namespace

void MCPTaskManager::persistTask(const Task& t) {
    if (!sql_exec_) {
        return;
    }
    try {
        // Upsert the task row. created_at is stored as epoch millis so recovery
        // can reconstruct the steady-clock offset approximately (TTL uses it
        // only for terminal-task reaping, so wall-clock is acceptable here).
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::string sql =
            "INSERT OR REPLACE INTO flapi_mcp_tasks "
            "(task_id, tool_name, principal, status, updated_at_ms, ttl_ms, "
            " poll_interval_ms, result_json, error_message) VALUES ("
            + sqlLit(t.task_id) + "," + sqlLit(t.tool_name) + "," + sqlLit(t.principal) + ","
            + sqlLit(statusToString(t.status)) + "," + std::to_string(now_ms) + ","
            + std::to_string(t.ttl_ms) + "," + std::to_string(t.poll_interval_ms) + ","
            + sqlLit(t.result_json) + "," + sqlLit(t.error_message) + ")";
        sql_exec_(sql);
    } catch (const std::exception& e) {
        // Persistence is best-effort; a DB hiccup must not break task execution.
        // (Durability is lost for this write, but the in-memory task is intact.)
    }
}

void MCPTaskManager::recoverTasks() {
    if (!sql_exec_) {
        return;
    }
    try {
        sql_exec_(
            "CREATE TABLE IF NOT EXISTS flapi_mcp_tasks ("
            "task_id VARCHAR PRIMARY KEY, tool_name VARCHAR, principal VARCHAR, "
            "status VARCHAR, updated_at_ms BIGINT, ttl_ms BIGINT, "
            "poll_interval_ms BIGINT, result_json VARCHAR, error_message VARCHAR)");
        // Any task still 'working' was interrupted by the previous process exit.
        sql_exec_(
            "UPDATE flapi_mcp_tasks SET status='failed', "
            "error_message='server restarted while task was running' "
            "WHERE status='working'");
        auto rows = sql_exec_("SELECT task_id, tool_name, principal, status, ttl_ms, "
                              "poll_interval_ms, result_json, error_message, updated_at_ms "
                              "FROM flapi_mcp_tasks");
        const auto now_wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& r : rows) {
            auto entry = std::make_shared<Entry>();
            auto get = [&r](const char* k) -> std::string {
                auto it = r.find(k);
                return it == r.end() ? std::string() : it->second;
            };
            entry->task.task_id = get("task_id");
            entry->task.tool_name = get("tool_name");
            entry->task.principal = get("principal");
            entry->task.status = statusFromString(get("status"));
            // Reconstruct created_at so the recovered task keeps its ORIGINAL age
            // (steady_clock can't be persisted, so age it by wall-clock elapsed
            // since the last persisted update) — otherwise recovery would reset
            // every task's TTL window.
            const int64_t updated_ms = std::atoll(get("updated_at_ms").c_str());
            const int64_t elapsed_ms = (updated_ms > 0 && now_wall_ms > updated_ms)
                ? (now_wall_ms - updated_ms) : 0;
            entry->task.created_at = std::chrono::steady_clock::now()
                - std::chrono::milliseconds(elapsed_ms);
            entry->task.ttl_ms = std::atoll(get("ttl_ms").c_str());
            entry->task.poll_interval_ms = std::atoll(get("poll_interval_ms").c_str());
            entry->task.result_json = get("result_json");
            entry->task.error_message = get("error_message");
            if (!entry->task.task_id.empty()) {
                // Recovered tasks are terminal (working ones were failed above);
                // they are queryable via tasks/get but not re-run.
                tasks_[entry->task.task_id] = entry;
            }
        }
    } catch (const std::exception& e) {
        // If recovery fails (e.g. schema drift or the DB is not ready), continue
        // with an empty store — task durability is best-effort.
        fprintf(stderr, "[flapi] MCP task recovery skipped: %s\n", e.what());
    }
}

MCPTaskManager::~MCPTaskManager() {
    shutdown();
}

std::string MCPTaskManager::newTaskId() {
    // thread_local so concurrent submit() calls never race on the RNG.
    thread_local std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<uint64_t> dist;
    std::ostringstream oss;
    oss << std::hex << std::setw(16) << std::setfill('0') << dist(rng)
        << std::setw(16) << std::setfill('0') << dist(rng);
    return "task_" + oss.str();
}

bool MCPTaskManager::isTaskExpiredLocked(const Task& t, std::chrono::steady_clock::time_point now) {
    if (t.ttl_ms <= 0 || t.status == Status::Working) {
        return false;
    }
    // Terminal TTL runs from completion time (`finished_at`), falling back to
    // `created_at` only for tasks recovered from persistence where `finished_at`
    // is unset and `created_at` encodes age since last update.
    const auto ref = (t.finished_at != std::chrono::steady_clock::time_point{})
        ? t.finished_at
        : t.created_at;
    const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(now - ref).count();
    return age > t.ttl_ms;
}

void MCPTaskManager::sweepExpiredLocked() {
    const auto now = std::chrono::steady_clock::now();
    for (auto it = tasks_.begin(); it != tasks_.end();) {
        if (isTaskExpiredLocked(it->second->task, now)) {
            it = tasks_.erase(it);
            continue;
        }
        ++it;
    }
}

std::string MCPTaskManager::submit(const std::string& tool_name, const std::string& principal,
                                   int64_t ttl_ms, int64_t poll_interval_ms, Work work,
                                   OnCancel on_cancel, std::string task_id) {
    auto entry = std::make_shared<Entry>();
    entry->task.task_id = task_id.empty() ? newTaskId() : std::move(task_id);
    entry->on_cancel = std::move(on_cancel);
    entry->task.tool_name = tool_name;
    entry->task.principal = principal;
    entry->task.status = Status::Working;
    entry->task.created_at = std::chrono::steady_clock::now();
    entry->task.ttl_ms = ttl_ms;
    entry->task.poll_interval_ms = poll_interval_ms;
    entry->work = std::move(work);
    if (const auto* rc = RequestContextScope::current()) {
        // Copy only owning/fixed-storage fields; raw_path and route_template
        // are non-owning string_views tied to the HTTP request buffer.
        RequestContext snapshot;
        snapshot.request_id = rc->request_id;
        snapshot.trace_id = rc->trace_id;
        snapshot.span_id = rc->span_id;
        snapshot.sampled = rc->sampled;
        snapshot.t0 = rc->t0;
        snapshot.http_method = rc->http_method;
        snapshot.auth_kind = rc->auth_kind;
        snapshot.client_ip = rc->client_ip;
        snapshot.principal = rc->principal;
        snapshot.authenticated = rc->authenticated;
        snapshot.mcp_method = rc->mcp_method;
        snapshot.mcp_tool = rc->mcp_tool;
        snapshot.mcp_session_id = rc->mcp_session_id;
        snapshot.trace_context_source = rc->trace_context_source;
        snapshot.endpoint_capture = rc->endpoint_capture;
        entry->request_context = std::move(snapshot);
    }

    {
        std::unique_lock<std::mutex> lock(mu_);
        if (stopping_) {
            return "";
        }
        sweepExpiredLocked();
        if (queue_.size() + pending_submits_ >= queue_depth_) {
            return "";  // backpressure
        }
        ++pending_submits_;
    }

    bool pending_released = false;
    struct PendingGuard {
        MCPTaskManager& mgr;
        bool& released;
        ~PendingGuard() {
            if (!released) {
                std::lock_guard<std::mutex> lock(mgr.mu_);
                if (mgr.pending_submits_ > 0) {
                    --mgr.pending_submits_;
                }
            }
        }
    } guard{*this, pending_released};

    // Persist the initial `working` row BEFORE the task becomes visible to a
    // worker. Otherwise a worker could dequeue, finish, and persist the terminal
    // state before this initial persist runs — clobbering it back to `working`.
    persistTask(entry->task);

    bool rejected_on_stop = false;
    {
        std::unique_lock<std::mutex> lock(mu_);
        if (pending_submits_ > 0) {
            --pending_submits_;
        }
        pending_released = true;
        if (stopping_ || queue_.size() >= queue_depth_) {
            rejected_on_stop = true;
            entry->task.status = Status::Cancelled;
            entry->task.error_message = stopping_ ? "server shutting down" : "queue full";
        } else {
            tasks_[entry->task.task_id] = entry;
            queue_.push_back(entry);
        }
    }
    if (rejected_on_stop) {
        persistTask(entry->task);
        return "";
    }
    cv_.notify_one();
    return entry->task.task_id;
}

void MCPTaskManager::workerLoop() {
    for (;;) {
        std::shared_ptr<Entry> entry;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_ && queue_.empty()) {
                return;
            }
            entry = queue_.front();
            queue_.pop_front();
        }

        // Skip work already cancelled before it started.
        if (entry->cancelled.load()) {
            {
                std::unique_lock<std::mutex> lock(mu_);
                if (entry->task.status == Status::Working) {
                    entry->task.status = Status::Cancelled;
                    markFinishedLocked(*entry);
                }
            }
            persistTask(entry->task);
            continue;
        }

        // Let the work publish a preemptive-cancel hook (e.g. an interrupt of the
        // DuckDB query it is about to run). Stored under mu_ so cancel()/shutdown()
        // on another thread see a consistent value.
        auto set_interrupt = [this, entry](std::function<void()> fn) {
            std::lock_guard<std::mutex> lock(mu_);
            entry->interrupt = std::move(fn);
        };

        std::optional<RequestContext> worker_rc = entry->request_context;
        if (worker_rc) {
            // Reset the execution clock when the worker actually starts running;
            // queue wait time is tracked separately on the task lifecycle, not as
            // tool execution duration.
            worker_rc->t0 = std::chrono::steady_clock::now();
        }
        RequestContextScope rc_scope(worker_rc ? &*worker_rc : nullptr);

        std::string result;
        std::string error;
        try {
            result = entry->work(entry->cancelled, set_interrupt);
        } catch (const std::exception& e) {
            error = e.what();
        } catch (...) {
            error = "Task execution failed with an unknown exception";
        }

        {
            std::unique_lock<std::mutex> lock(mu_);
            // The query has returned; a late cancel() must not fire a stale hook.
            entry->interrupt = nullptr;
            if (entry->cancelled.load()) {
                entry->task.status = Status::Cancelled;
            } else if (!error.empty()) {
                entry->task.status = Status::Failed;
                entry->task.error_message = error;
            } else {
                entry->task.status = Status::Completed;
                entry->task.result_json = std::move(result);
            }
            markFinishedLocked(*entry);
        }
        persistTask(entry->task);  // durable terminal state
    }
}

bool MCPTaskManager::get(const std::string& task_id, const std::string& principal,
                         Task& out, bool& found) const {
    std::unique_lock<std::mutex> lock(mu_);
    auto it = tasks_.find(task_id);
    if (it == tasks_.end()) {
        found = false;
        return false;
    }
    const auto& t = it->second->task;
    // Enforce TTL on read too (not only during submit's sweep): a terminal task
    // past its TTL must not keep returning potentially sensitive results on an
    // otherwise idle server.
    if (isTaskExpiredLocked(t, std::chrono::steady_clock::now())) {
        found = false;
        return false;
    }
    found = true;
    // A taskId is a name, not a capability: re-check ownership on every poll.
    if (t.principal != principal) {
        return false;
    }
    out = t;
    return true;
}

bool MCPTaskManager::cancel(const std::string& task_id, const std::string& principal) {
    std::shared_ptr<Entry> entry;
    OnCancel on_cancel;
    {
        std::unique_lock<std::mutex> lock(mu_);
        auto it = tasks_.find(task_id);
        if (it == tasks_.end() || it->second->task.principal != principal) {
            return false;
        }
        entry = it->second;
        if (entry->task.status != Status::Working) {
            return true;  // Already terminal; idempotent no-op.
        }
        entry->cancelled.store(true);
        // Only a task whose work runs is asked why it may not stop at once.
        if (entry->interrupt) {
            on_cancel = entry->on_cancel;
        }
    }
    std::string message;
    if (on_cancel) {
        try {
            message = on_cancel();
        } catch (const std::exception& e) {
            fprintf(stderr, "[flapi] MCP task %s: on_cancel failed: %s\n", task_id.c_str(), e.what());
        } catch (...) {
            fprintf(stderr, "[flapi] MCP task %s: on_cancel failed\n", task_id.c_str());
        }
    }
    std::unique_lock<std::mutex> lock(mu_);
    if (!message.empty() && entry->task.status == Status::Working) {
        entry->task.status_message = std::move(message);
    }
    // Preemptively interrupt a running query if the task published a hook (and
    // has not finished since: the worker clears it under this lock); otherwise
    // the worker flips a queued task on its pre-check, and a running task
    // without a hook is caught cooperatively when its work returns.
    if (entry->interrupt) {
        entry->interrupt();
    }
    return true;
}

void MCPTaskManager::shutdown() {
    {
        std::unique_lock<std::mutex> lock(mu_);
        if (stopping_) {
            return;
        }
        stopping_ = true;
        // Signal cancellation to everything so in-flight work can bail out, and
        // preemptively interrupt any running query so shutdown does not block on
        // a multi-minute task finishing on its own.
        for (auto& [id, entry] : tasks_) {
            entry->cancelled.store(true);
            if (entry->interrupt) {
                entry->interrupt();
            }
        }
    }
    cv_.notify_all();
    for (auto& t : workers_) {
        if (t.joinable()) {
            t.join();
        }
    }
}

} // namespace flapi
