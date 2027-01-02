#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <duckdb.h>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "cache_manager.hpp"
#include "job_engine.hpp"
#include "query_executor.hpp"
#include "test_utils.hpp"

using namespace flapi;
using namespace flapi::test;

namespace {

// Lightweight DuckDB file/memory-backed SqlExec supporting positional `?` and NULL.
class DuckDbJobStore {
public:
    explicit DuckDbJobStore(const std::string& path = ":memory:") {
        if (duckdb_open(path.c_str(), &db_) != DuckDBSuccess) {
            throw std::runtime_error("duckdb_open failed");
        }
        if (duckdb_connect(db_, &conn_) != DuckDBSuccess) {
            duckdb_close(&db_);
            throw std::runtime_error("duckdb_connect failed");
        }
    }

    ~DuckDbJobStore() {
        duckdb_disconnect(&conn_);
        duckdb_close(&db_);
    }

    std::vector<JobEngine::SqlRow> exec(const std::string& sql, const std::vector<JobEngine::SqlParam>& params) {
        std::lock_guard<std::mutex> lock(mu_);
        if (fail_next_.exchange(false)) {
            throw std::runtime_error("injected persistence failure");
        }
        duckdb_prepared_statement stmt = nullptr;
        if (duckdb_prepare(conn_, sql.c_str(), &stmt) != DuckDBSuccess) {
            std::string err = stmt && duckdb_prepare_error(stmt) ? duckdb_prepare_error(stmt) : "prepare failed";
            if (stmt) duckdb_destroy_prepare(&stmt);
            throw std::runtime_error(err + " | SQL: " + sql);
        }
        for (std::size_t i = 0; i < params.size(); ++i) {
            const idx_t idx = static_cast<idx_t>(i + 1);
            if (!params[i].has_value()) {
                duckdb_bind_null(stmt, idx);
            } else {
                duckdb_bind_varchar(stmt, idx, params[i]->c_str());
            }
        }
        duckdb_result res;
        const auto rc = duckdb_execute_prepared(stmt, &res);
        duckdb_destroy_prepare(&stmt);
        if (rc != DuckDBSuccess) {
            std::string err = duckdb_result_error(&res) ? duckdb_result_error(&res) : "execute failed";
            duckdb_destroy_result(&res);
            throw std::runtime_error(err + " | SQL: " + sql);
        }
        std::vector<JobEngine::SqlRow> rows;
        const idx_t col_count = duckdb_column_count(&res);
        const idx_t row_count = duckdb_row_count(&res);
        std::vector<std::string> col_names;
        col_names.reserve(col_count);
        for (idx_t c = 0; c < col_count; ++c) {
            const char* n = duckdb_column_name(&res, c);
            col_names.emplace_back(n ? n : "");
        }
        for (idx_t r = 0; r < row_count; ++r) {
            JobEngine::SqlRow row;
            for (idx_t c = 0; c < col_count; ++c) {
                if (duckdb_value_is_null(&res, c, r)) {
                    row[col_names[c]] = std::nullopt;
                } else {
                    char* v = duckdb_value_varchar(&res, c, r);
                    row[col_names[c]] = v ? std::optional<std::string>(v) : std::nullopt;
                    if (v) duckdb_free(v);
                }
            }
            rows.push_back(std::move(row));
        }
        duckdb_destroy_result(&res);
        return rows;
    }

    JobEngine::SqlExec callback() {
        return [this](const std::string& sql, const std::vector<JobEngine::SqlParam>& params) {
            return exec(sql, params);
        };
    }

    void failNext() { fail_next_.store(true); }

private:
    std::mutex mu_;
    duckdb_database db_ = nullptr;
    duckdb_connection conn_ = nullptr;
    std::atomic<bool> fail_next_{false};
};

class LambdaRunner : public IJobRunner {
public:
    explicit LambdaRunner(std::function<JobOutcome(JobContext&)> fn) : fn_(std::move(fn)) {}
    JobOutcome run(JobContext& ctx) override { return fn_(ctx); }

private:
    std::function<JobOutcome(JobContext&)> fn_;
};

bool waitForStatus(JobEngine& engine, const std::string& run_id, JobRunStatus want, int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto run = engine.getRun(run_id)) {
            if (run->status == want) return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

std::chrono::system_clock::time_point utcTime(int year, unsigned month, unsigned day, int hour, int minute) {
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = static_cast<int>(month) - 1;
    tm.tm_mday = static_cast<int>(day);
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = 0;
#ifdef _WIN32
    const time_t t = _mkgmtime(&tm);
#else
    const time_t t = timegm(&tm);
#endif
    return std::chrono::system_clock::from_time_t(t);
}

class StubCacheAdapter : public ICacheDatabaseAdapter {
public:
    std::string renderCacheTemplate(const EndpointConfig&, const CacheConfig&,
                                    std::map<std::string, std::string>&) override {
        return "CREATE OR REPLACE TABLE cache.main.orders AS SELECT 1";
    }
    void executeDuckLakeQuery(const std::string& query, const std::map<std::string, std::string>&) override {
        std::lock_guard<std::mutex> lock(mu_);
        queries.push_back(query);
    }
    std::optional<int64_t> executePopulateScript(const std::string& script, const PopulateTarget& target,
                                                 bool) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            queries.push_back(script);
        }
        if (target.record) {
            executeDuckLakeQuery(target.record(42), {});
        }
        return 42;
    }
    QueryResult executeDuckLakeQueryWithResult(const std::string& query) override {
        std::lock_guard<std::mutex> lock(mu_);
        queries.push_back(query);
        QueryResult r;
        r.data = crow::json::wvalue(std::vector<crow::json::wvalue>{});
        return r;
    }
    std::mutex mu_;
    std::vector<std::string> queries;
};

}  // namespace

TEST_CASE("JobEngine enum wire strings round-trip", "[job_engine]") {
    REQUIRE(triggerKindToString(TriggerKind::Schedule) == "schedule");
    REQUIRE(triggerKindToString(TriggerKind::DataEvent) == "data");
    REQUIRE(triggerKindToString(TriggerKind::Api) == "api");
    REQUIRE(triggerKindToString(TriggerKind::Mcp) == "mcp");
    REQUIRE(triggerKindToString(TriggerKind::Manual) == "manual");
    REQUIRE(parseTriggerKind("data") == TriggerKind::DataEvent);
    REQUIRE_FALSE(parseTriggerKind("invalid").has_value());

    REQUIRE(jobRunStatusToString(JobRunStatus::Queued) == "queued");
    REQUIRE(jobRunStatusToString(JobRunStatus::Running) == "running");
    REQUIRE(jobRunStatusToString(JobRunStatus::Succeeded) == "succeeded");
    REQUIRE(jobRunStatusToString(JobRunStatus::Failed) == "failed");
    REQUIRE(jobRunStatusToString(JobRunStatus::Cancelled) == "cancelled");
    REQUIRE(jobRunStatusToString(JobRunStatus::Skipped) == "skipped");
    REQUIRE(parseJobRunStatus("succeeded") == JobRunStatus::Succeeded);
    REQUIRE_FALSE(parseJobRunStatus("unknown").has_value());

    REQUIRE(concurrencyPolicyToString(ConcurrencyPolicy::Coalesce) == "coalesce");
    REQUIRE(concurrencyPolicyToString(ConcurrencyPolicy::Queue) == "queue");
    REQUIRE(concurrencyPolicyToString(ConcurrencyPolicy::Reject) == "reject");
    REQUIRE(parseConcurrencyPolicy("reject") == ConcurrencyPolicy::Reject);
    REQUIRE_FALSE(parseConcurrencyPolicy("drop").has_value());
}

TEST_CASE("CronSchedule supports shorthands, ranges, steps, lists, and Vixie literal-* rule", "[job_engine][cron]") {
    SECTION("shorthands") {
        auto h = CronSchedule::parse("@hourly");
        REQUIRE(h.has_value());
        REQUIRE(h->matches(utcTime(2027, 1, 2, 14, 0)));
        REQUIRE_FALSE(h->matches(utcTime(2027, 1, 2, 14, 5)));

        auto d = CronSchedule::parse("@daily");
        REQUIRE(d.has_value());
        REQUIRE(d->matches(utcTime(2027, 1, 2, 0, 0)));
        REQUIRE_FALSE(d->matches(utcTime(2027, 1, 2, 1, 0)));

        auto w = CronSchedule::parse("@weekly");
        REQUIRE(w.has_value());
        // 2027-01-03 is a Sunday
        REQUIRE(w->matches(utcTime(2027, 1, 3, 0, 0)));
        REQUIRE_FALSE(w->matches(utcTime(2027, 1, 4, 0, 0)));
    }

    SECTION("steps, ranges, lists, and dow 7 == Sunday") {
        auto c = CronSchedule::parse("*/15 9-11,17 * * 7");
        REQUIRE(c.has_value());
        // Sunday 2027-01-03
        REQUIRE(c->matches(utcTime(2027, 1, 3, 9, 0)));
        REQUIRE(c->matches(utcTime(2027, 1, 3, 9, 45)));
        REQUIRE(c->matches(utcTime(2027, 1, 3, 17, 30)));
        REQUIRE_FALSE(c->matches(utcTime(2027, 1, 3, 12, 0)));
        REQUIRE_FALSE(c->matches(utcTime(2027, 1, 4, 9, 0)));  // Monday
    }

    SECTION("Vixie DOM/DOW rule: ONLY literal * is wildcard") {
        // Both restricted: union (matches 15th OR any Monday).
        auto both = CronSchedule::parse("0 0 15 * 1");
        REQUIRE(both.has_value());
        REQUIRE(both->matches(utcTime(2027, 1, 15, 0, 0)));  // Friday the 15th
        REQUIRE(both->matches(utcTime(2027, 1, 4, 0, 0)));   // Monday the 4th
        REQUIRE_FALSE(both->matches(utcTime(2027, 1, 5, 0, 0)));

        // */2 is NOT literal *, so Vixie uses union with DOW=1 (Monday)!
        // DOM */2 starts at 1 -> 1,3,5,...; DOW 1 = Monday.
        auto step_dom = CronSchedule::parse("0 0 */2 * 1");
        REQUIRE(step_dom.has_value());
        // Monday 2027-01-04 (even DOM, matches by DOW union!)
        REQUIRE(step_dom->matches(utcTime(2027, 1, 4, 0, 0)));
        // Saturday 2027-01-02 (even DOM, not Monday — must NOT match)
        REQUIRE_FALSE(step_dom->matches(utcTime(2027, 1, 2, 0, 0)));
        // Tuesday 2027-01-05 (odd DOM, matches by */2)
        REQUIRE(step_dom->matches(utcTime(2027, 1, 5, 0, 0)));
    }

    SECTION("nextFireAfter handles rollover, leap year, and impossible dates") {
        auto leap = CronSchedule::parse("30 2 29 2 *");
        REQUIRE(leap.has_value());
        auto next = leap->nextFireAfter(utcTime(2027, 1, 1, 0, 0));
        REQUIRE(next.has_value());
        REQUIRE(*next == utcTime(2028, 2, 29, 2, 30));

        auto impossible = CronSchedule::parse("0 0 31 2 *");
        REQUIRE(impossible.has_value());
        REQUIRE_FALSE(impossible->nextFireAfter(utcTime(2027, 1, 1, 0, 0)).has_value());
    }

    SECTION("invalid expressions rejected") {
        std::string err;
        REQUIRE_FALSE(CronSchedule::parse("not a cron", &err).has_value());
        REQUIRE_FALSE(err.empty());
        REQUIRE_FALSE(CronSchedule::parse("60 * * * *").has_value());
        REQUIRE_FALSE(CronSchedule::parse("0 24 * * *").has_value());
        REQUIRE_FALSE(CronSchedule::parse("*/0 * * * *").has_value());
        REQUIRE_FALSE(CronSchedule::parse("0 0 0 * *").has_value());
        REQUIRE_FALSE(CronSchedule::parse("0 0 * 13 *").has_value());
        REQUIRE_FALSE(CronSchedule::parse("0 0 * * 8").has_value());
    }
}

TEST_CASE("JobEngine validates configs, self-triggers, and computes deterministic SHA-256", "[job_engine]") {
    JobEngine engine(JobEngine::Options{.enabled = false});

    SECTION("valid config and deterministic hash") {
        JobConfig a;
        a.id = "sync_orders";
        a.runner = "noop";
        a.params = {{"b", "2"}, {"a", "1"}};
        a.triggers.push_back(JobTriggerConfig{.kind = TriggerKind::Schedule, .interval = "@every 5m"});
        a.triggers.push_back(JobTriggerConfig{.kind = TriggerKind::Api});

        JobConfig b = a;
        b.params = {{"a", "1"}, {"b", "2"}};
        const auto ha = JobEngine::computeDefinitionSha256(a);
        REQUIRE(ha.size() == 64);
        REQUIRE(ha == JobEngine::computeDefinitionSha256(b));

        b.params["a"] = "999";
        REQUIRE(ha != JobEngine::computeDefinitionSha256(b));
    }

    SECTION("invalid fields rejected") {
        JobConfig bad_id;
        bad_id.id = "Invalid Id";
        bad_id.runner = "r";
        REQUIRE_THROWS_AS(engine.upsertJob(bad_id), std::invalid_argument);

        JobConfig bad_timeout;
        bad_timeout.id = "j1";
        bad_timeout.runner = "r";
        bad_timeout.timeout_s = 0;
        REQUIRE_THROWS_AS(engine.upsertJob(bad_timeout), std::invalid_argument);

        JobConfig bad_sched;
        bad_sched.id = "j2";
        bad_sched.runner = "r";
        bad_sched.triggers.push_back(JobTriggerConfig{.kind = TriggerKind::Schedule, .cron = "@daily", .interval = "5m"});
        REQUIRE_THROWS_AS(engine.upsertJob(bad_sched), std::invalid_argument);

        JobConfig bad_data;
        bad_data.id = "j3";
        bad_data.runner = "r";
        bad_data.triggers.push_back(JobTriggerConfig{.kind = TriggerKind::DataEvent, .table = ""});
        REQUIRE_THROWS_AS(engine.upsertJob(bad_data), std::invalid_argument);
    }

    SECTION("static self-trigger cycles rejected") {
        JobConfig self_cache;
        self_cache.id = "self_cache";
        self_cache.runner = "cache_refresh";
        self_cache.params = {{"catalog", "lake"}, {"schema", "cache"}, {"table", "orders"}};
        self_cache.triggers.push_back(
            JobTriggerConfig{.kind = TriggerKind::DataEvent, .table = "LAKE.cache.ORDERS", .event = "cache_refreshed"});
        REQUIRE_THROWS_AS(engine.upsertJob(self_cache), std::invalid_argument);

        JobConfig self_sql;
        self_sql.id = "self_sql";
        self_sql.runner = "sql_transform";
        self_sql.params = {{"sql", "SELECT 1"}, {"target_schema", "marts"}, {"target_table", "sales"}};
        self_sql.triggers.push_back(
            JobTriggerConfig{.kind = TriggerKind::DataEvent, .table = "lake.marts.sales", .event = "written"});
        REQUIRE_THROWS_AS(engine.upsertJob(self_sql), std::invalid_argument);
    }
}

TEST_CASE("JobEngine enforces concurrency policies (coalesce distinct pending id, queue, reject)", "[job_engine]") {
    JobEngine::Options opts;
    opts.workers = 2;
    opts.queue_depth = 2;
    opts.tick_interval = std::chrono::milliseconds(20);
    JobEngine engine(opts);

    std::atomic<int> started{0};
    std::atomic<int> completed{0};
    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool release_first = false;

    engine.registerRunner("gate", std::make_shared<LambdaRunner>([&](JobContext& ctx) {
        const int n = ++started;
        ctx.append_log("run", "started run " + std::to_string(n));
        if (n == 1) {
            std::unique_lock<std::mutex> lock(gate_mu);
            gate_cv.wait(lock, [&] { return release_first || ctx.cancelled.load(); });
        }
        ++completed;
        return JobOutcome{.ok = true, .rows_affected = n, .summary_json = "{\"ok\":true}", .error_message = ""};
    }));
    engine.start();

    SECTION("coalesce creates a distinct pending run_id and merges further triggers into it") {
        JobConfig cfg;
        cfg.id = "cjob";
        cfg.runner = "gate";
        cfg.concurrency_policy = ConcurrencyPolicy::Coalesce;
        engine.upsertJob(cfg);

        auto r1 = engine.triggerJob("cjob", TriggerKind::Manual, "alice");
        REQUIRE(r1.outcome == JobTriggerOutcome::Accepted);
        REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Running));

        auto r2 = engine.triggerJob("cjob", TriggerKind::Manual, "bob", "idem-bob");
        REQUIRE(r2.outcome == JobTriggerOutcome::Coalesced);
        REQUIRE(r2.run_id != r1.run_id);
        REQUIRE(r2.status == JobRunStatus::Queued);

        auto r3 = engine.triggerJob("cjob", TriggerKind::Manual, "carol", "idem-carol");
        REQUIRE(r3.outcome == JobTriggerOutcome::Coalesced);
        REQUIRE(r3.run_id == r2.run_id);

        // Idempotency key associated with coalesced pending run replays it cleanly.
        auto r2_replay = engine.triggerJob("cjob", TriggerKind::Manual, "bob", "idem-bob");
        REQUIRE(r2_replay.outcome == JobTriggerOutcome::IdempotencyReplay);
        REQUIRE(r2_replay.run_id == r2.run_id);

        {
            std::lock_guard<std::mutex> lock(gate_mu);
            release_first = true;
        }
        gate_cv.notify_all();
        REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Succeeded));
        REQUIRE(waitForStatus(engine, r2.run_id, JobRunStatus::Succeeded));
        REQUIRE(completed.load() == 2);
    }

    SECTION("reject refuses immediately when active") {
        JobConfig cfg;
        cfg.id = "rjob";
        cfg.runner = "gate";
        cfg.concurrency_policy = ConcurrencyPolicy::Reject;
        engine.upsertJob(cfg);

        auto r1 = engine.triggerJob("rjob", TriggerKind::Manual, "alice");
        REQUIRE(r1.outcome == JobTriggerOutcome::Accepted);
        REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Running));

        auto r2 = engine.triggerJob("rjob", TriggerKind::Manual, "bob");
        REQUIRE(r2.outcome == JobTriggerOutcome::RejectedBusy);

        {
            std::lock_guard<std::mutex> lock(gate_mu);
            release_first = true;
        }
        gate_cv.notify_all();
        REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Succeeded));
    }

    SECTION("queue executes FIFO and enforces queue_depth") {
        JobConfig cfg;
        cfg.id = "qjob";
        cfg.runner = "gate";
        cfg.concurrency_policy = ConcurrencyPolicy::Queue;
        engine.upsertJob(cfg);

        auto r1 = engine.triggerJob("qjob", TriggerKind::Manual, "alice");
        REQUIRE(r1.outcome == JobTriggerOutcome::Accepted);
        REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Running));

        // queue_depth is 2
        auto r2 = engine.triggerJob("qjob", TriggerKind::Manual, "u2");
        auto r3 = engine.triggerJob("qjob", TriggerKind::Manual, "u3");
        auto r4 = engine.triggerJob("qjob", TriggerKind::Manual, "u4");
        REQUIRE(r2.outcome == JobTriggerOutcome::Accepted);
        REQUIRE(r3.outcome == JobTriggerOutcome::Accepted);
        REQUIRE(r4.outcome == JobTriggerOutcome::QueueFull);

        {
            std::lock_guard<std::mutex> lock(gate_mu);
            release_first = true;
        }
        gate_cv.notify_all();
        REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Succeeded));
        REQUIRE(waitForStatus(engine, r2.run_id, JobRunStatus::Succeeded));
        REQUIRE(waitForStatus(engine, r3.run_id, JobRunStatus::Succeeded));
    }

    engine.stop();
}

TEST_CASE("JobEngine enforces idempotency replay/conflict/TTL and trigger-kind gating", "[job_engine]") {
    DuckDbJobStore store;
    JobEngine::Options opts;
    opts.workers = 1;
    opts.idempotency_ttl_s = 1;
    opts.tick_interval = std::chrono::milliseconds(20);
    JobEngine engine(opts, store.callback());

    std::atomic<int> runs{0};
    engine.registerRunner("ok", std::make_shared<LambdaRunner>([&](JobContext&) {
        ++runs;
        return JobOutcome{.ok = true, .rows_affected = 7, .summary_json = "{}", .error_message = ""};
    }));
    engine.start();

    JobConfig cfg;
    cfg.id = "api_job";
    cfg.runner = "ok";
    cfg.triggers.push_back(JobTriggerConfig{.kind = TriggerKind::Api});
    engine.upsertJob(cfg);

    // MCP trigger rejected when job only declares API trigger.
    REQUIRE(engine.triggerJob("api_job", TriggerKind::Mcp, "alice").outcome == JobTriggerOutcome::RejectedTriggerKind);
    REQUIRE(engine.triggerJob("missing", TriggerKind::Manual, "alice").outcome == JobTriggerOutcome::NotFound);

    auto r1 = engine.triggerJob("api_job", TriggerKind::Api, "alice", "k1", "fp-1");
    REQUIRE(r1.outcome == JobTriggerOutcome::Accepted);
    REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Succeeded));

    // Same principal + key + fingerprint -> replay
    auto r1_dup = engine.triggerJob("api_job", TriggerKind::Api, "alice", "k1", "fp-1");
    REQUIRE(r1_dup.outcome == JobTriggerOutcome::IdempotencyReplay);
    REQUIRE(r1_dup.run_id == r1.run_id);

    // Same principal + key + different fingerprint -> conflict
    auto r1_conflict = engine.triggerJob("api_job", TriggerKind::Api, "alice", "k1", "fp-2");
    REQUIRE(r1_conflict.outcome == JobTriggerOutcome::IdempotencyConflict);

    // Different principal + same key -> independent accepted run
    auto r2 = engine.triggerJob("api_job", TriggerKind::Api, "bob", "k1", "fp-1");
    REQUIRE(r2.outcome == JobTriggerOutcome::Accepted);
    REQUIRE(r2.run_id != r1.run_id);
    REQUIRE(waitForStatus(engine, r2.run_id, JobRunStatus::Succeeded));

    // Disabled job rejects triggers
    cfg.enabled = false;
    engine.upsertJob(cfg);
    REQUIRE(engine.triggerJob("api_job", TriggerKind::Manual, "alice").outcome == JobTriggerOutcome::RejectedDisabled);

    // After TTL expires, same key creates a new run
    cfg.enabled = true;
    engine.upsertJob(cfg);
    std::this_thread::sleep_for(std::chrono::milliseconds(1150));
    auto r3 = engine.triggerJob("api_job", TriggerKind::Api, "alice", "k1", "fp-1");
    REQUIRE(r3.outcome == JobTriggerOutcome::Accepted);
    REQUIRE(r3.run_id != r1.run_id);
    REQUIRE(waitForStatus(engine, r3.run_id, JobRunStatus::Succeeded));
    REQUIRE(runs.load() == 3);

    engine.stop();
}

TEST_CASE("JobEngine retries via delayed queue, enforces timeouts, and never retries cancelled runs", "[job_engine]") {
    JobEngine::Options opts;
    opts.workers = 1;
    opts.tick_interval = std::chrono::milliseconds(20);
    JobEngine engine(opts);

    std::atomic<int> attempts{0};
    engine.registerRunner("flaky", std::make_shared<LambdaRunner>([&](JobContext& ctx) {
        const int a = ++attempts;
        REQUIRE_FALSE(ctx.cancelled.load());
        if (a < 3) {
            return JobOutcome{.ok = false, .rows_affected = std::nullopt, .summary_json = "", .error_message = "transient"};
        }
        return JobOutcome{.ok = true, .rows_affected = 5, .summary_json = "{\"attempt\":3}", .error_message = ""};
    }));

    std::atomic<bool> timeout_interrupted{false};
    engine.registerRunner("slow", std::make_shared<LambdaRunner>([&](JobContext& ctx) {
        ctx.set_interrupt([&]() { timeout_interrupted.store(true); });
        for (int i = 0; i < 400 && !ctx.cancelled.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ctx.set_interrupt(nullptr);
        return JobOutcome{.ok = false, .rows_affected = std::nullopt, .summary_json = "", .error_message = "stopped"};
    }));

    engine.start();

    JobConfig flaky;
    flaky.id = "flaky_job";
    flaky.runner = "flaky";
    flaky.max_retries = 2;
    flaky.retry_backoff_s = 1;
    engine.upsertJob(flaky);

    auto r1 = engine.triggerJob("flaky_job", TriggerKind::Manual, "ops");
    REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Succeeded, 10000));
    REQUIRE(attempts.load() == 3);
    auto rec = engine.getRun(r1.run_id);
    REQUIRE(rec.has_value());
    REQUIRE(rec->attempt == 3);

    // Timeout
    JobConfig slow;
    slow.id = "slow_job";
    slow.runner = "slow";
    slow.timeout_s = 1;
    slow.max_retries = 0;
    engine.upsertJob(slow);

    auto rt = engine.triggerJob("slow_job", TriggerKind::Manual, "ops");
    REQUIRE(waitForStatus(engine, rt.run_id, JobRunStatus::Failed, 5000));
    REQUIRE(timeout_interrupted.load());
    auto trec = engine.getRun(rt.run_id);
    REQUIRE(trec.has_value());
    REQUIRE(trec->error_message.find("timed out") != std::string::npos);

    // Explicit cancel must NEVER retry even with max_retries > 0
    slow.max_retries = 3;
    engine.upsertJob(slow);
    auto rc = engine.triggerJob("slow_job", TriggerKind::Manual, "ops");
    REQUIRE(waitForStatus(engine, rc.run_id, JobRunStatus::Running));
    REQUIRE(engine.cancelRun(rc.run_id));
    REQUIRE(waitForStatus(engine, rc.run_id, JobRunStatus::Cancelled, 3000));
    auto crec = engine.getRun(rc.run_id);
    REQUIRE(crec.has_value());
    REQUIRE(crec->attempt == 1);

    engine.stop();
}

TEST_CASE("JobEngine lifetime-safe set_interrupt handles late registration and waits on clear", "[job_engine]") {
    JobEngine::Options opts;
    opts.workers = 1;
    opts.tick_interval = std::chrono::milliseconds(20);
    JobEngine engine(opts);

    std::atomic<bool> runner_started{false};
    std::atomic<bool> allow_register{false};
    std::atomic<bool> late_interrupt_fired{false};
    std::atomic<bool> clear_returned_while_in_interrupt{false};
    std::atomic<bool> inside_interrupt{false};

    engine.registerRunner("late_reg", std::make_shared<LambdaRunner>([&](JobContext& ctx) {
        runner_started.store(true);
        while (!allow_register.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // Cancelled is already true -> hook MUST fire immediately on registration.
        ctx.set_interrupt([&]() { late_interrupt_fired.store(true); });
        return JobOutcome{.ok = true, .rows_affected = std::nullopt, .summary_json = "", .error_message = ""};
    }));

    engine.registerRunner("clear_wait", std::make_shared<LambdaRunner>([&](JobContext& ctx) {
        ctx.set_interrupt([&]() {
            inside_interrupt.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            inside_interrupt.store(false);
        });
        runner_started.store(true);
        while (!ctx.cancelled.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // Wait for active interrupt callback before destroying handle.
        ctx.set_interrupt(nullptr);
        if (inside_interrupt.load()) {
            clear_returned_while_in_interrupt.store(true);
        }
        return JobOutcome{.ok = true, .rows_affected = std::nullopt, .summary_json = "", .error_message = ""};
    }));

    engine.start();

    JobConfig cfg;
    cfg.id = "j_late";
    cfg.runner = "late_reg";
    engine.upsertJob(cfg);
    auto r1 = engine.triggerJob("j_late", TriggerKind::Manual, "ops");
    while (!runner_started.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(engine.cancelRun(r1.run_id));
    allow_register.store(true);
    REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Cancelled));
    REQUIRE(late_interrupt_fired.load());

    runner_started.store(false);
    JobConfig cfg2;
    cfg2.id = "j_clear";
    cfg2.runner = "clear_wait";
    engine.upsertJob(cfg2);
    auto r2 = engine.triggerJob("j_clear", TriggerKind::Manual, "ops");
    while (!runner_started.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(engine.cancelRun(r2.run_id));
    REQUIRE(waitForStatus(engine, r2.run_id, JobRunStatus::Cancelled));
    REQUIRE_FALSE(clear_returned_while_in_interrupt.load());

    engine.stop();
}

TEST_CASE("JobEngine handles data events, debounce, chain depth limit, and schedule ticks", "[job_engine]") {
    JobEngine::Options opts;
    opts.workers = 2;
    opts.tick_interval = std::chrono::milliseconds(20);
    JobEngine engine(opts);

    std::atomic<int> written_runs{0};
    std::atomic<int> chained_runs{0};
    std::mutex chain_mu;
    std::string seen_chain_id;
    int seen_chain_depth = -1;

    engine.registerRunner("on_write", std::make_shared<LambdaRunner>([&](JobContext& ctx) {
        ++written_runs;
        ctx.notify_data_event("lake.marts.orders", "written");
        return JobOutcome{.ok = true, .rows_affected = 10, .summary_json = "{}", .error_message = ""};
    }));
    engine.registerRunner("on_mart", std::make_shared<LambdaRunner>([&](JobContext& ctx) {
        ++chained_runs;
        std::lock_guard<std::mutex> lock(chain_mu);
        seen_chain_id = ctx.chain_id;
        seen_chain_depth = ctx.chain_depth;
        return JobOutcome{.ok = true, .rows_affected = 10, .summary_json = "{}", .error_message = ""};
    }));

    std::atomic<int> sched_runs{0};
    engine.registerRunner("tick", std::make_shared<LambdaRunner>([&](JobContext&) {
        ++sched_runs;
        return JobOutcome{.ok = true, .rows_affected = 1, .summary_json = "{}", .error_message = ""};
    }));

    engine.start();

    JobConfig j1;
    j1.id = "j_write";
    j1.runner = "on_write";
    j1.triggers.push_back(
        JobTriggerConfig{.kind = TriggerKind::DataEvent, .table = "lake.sap_raw.sap_mara", .event = "written"});
    engine.upsertJob(j1);

    JobConfig j2;
    j2.id = "j_mart";
    j2.runner = "on_mart";
    j2.triggers.push_back(JobTriggerConfig{.kind = TriggerKind::DataEvent, .table = "LAKE.MARTS.ORDERS", .event = "*"});
    engine.upsertJob(j2);

    // Wrong event type is ignored.
    engine.notifyDataEvent("lake.sap_raw.sap_mara", "cache_refreshed", "chain-0", 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    REQUIRE(written_runs.load() == 0);

    // Matching event triggers j_write -> emits downstream -> triggers j_mart with depth+1.
    engine.notifyDataEvent("LAKE.sap_raw.sap_mara", "written", "chain-1", 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (chained_runs.load() < 1 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(written_runs.load() == 1);
    REQUIRE(chained_runs.load() == 1);
    {
        std::lock_guard<std::mutex> lock(chain_mu);
        REQUIRE(seen_chain_id == "chain-1");
        REQUIRE(seen_chain_depth == 1);
    }

    // At kMaxEventChainDepth, event is dropped.
    engine.notifyDataEvent("lake.sap_raw.sap_mara", "written", "chain-max", JobEngine::kMaxEventChainDepth);
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    REQUIRE(written_runs.load() == 1);

    // Interval schedule fires
    JobConfig js;
    js.id = "j_sched";
    js.runner = "tick";
    js.triggers.push_back(JobTriggerConfig{.kind = TriggerKind::Schedule, .interval = "@every 1s"});
    engine.upsertJob(js);
    REQUIRE(engine.nextScheduledRun("j_sched").has_value());
    const auto sdeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (sched_runs.load() < 1 && std::chrono::steady_clock::now() < sdeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    REQUIRE(sched_runs.load() >= 1);

    // Cron nextScheduledRun populated
    JobConfig jc;
    jc.id = "j_cron";
    jc.runner = "tick";
    jc.triggers.push_back(JobTriggerConfig{.kind = TriggerKind::Schedule, .cron = "@hourly"});
    engine.upsertJob(jc);
    REQUIRE(engine.nextScheduledRun("j_cron").has_value());

    engine.stop();
}

TEST_CASE("JobEngine persists runs/steps/idempotency, recovers crashes, truncates logs, and fails closed", "[job_engine][durability]") {
    TempDirectory temp("job_engine_db");
    const std::string db_path = (temp.fsPath() / "jobs.duckdb").string();

    {
        DuckDbJobStore store(db_path);
        // Simulate leftover crashed rows before constructing JobEngine.
        store.exec(
            "CREATE TABLE IF NOT EXISTS flapi_job_runs ("
            "run_id VARCHAR PRIMARY KEY, job_id VARCHAR NOT NULL, runner VARCHAR NOT NULL, "
            "definition_sha256 VARCHAR NOT NULL DEFAULT '', trigger_kind VARCHAR NOT NULL, "
            "triggered_by VARCHAR NOT NULL, idempotency_key VARCHAR NOT NULL DEFAULT '', "
            "request_fingerprint VARCHAR NOT NULL DEFAULT '', chain_id VARCHAR NOT NULL DEFAULT '', "
            "chain_depth INTEGER NOT NULL DEFAULT 0, status VARCHAR NOT NULL, attempt INTEGER NOT NULL DEFAULT 1, "
            "created_at_ms BIGINT NOT NULL, started_at_ms BIGINT NOT NULL DEFAULT 0, "
            "finished_at_ms BIGINT NOT NULL DEFAULT 0, next_attempt_at_ms BIGINT NOT NULL DEFAULT 0, "
            "duration_ms BIGINT NOT NULL DEFAULT 0, rows_affected BIGINT, "
            "summary_json VARCHAR NOT NULL DEFAULT '', error_message VARCHAR NOT NULL DEFAULT '')",
            {});
        store.exec(
            "CREATE TABLE IF NOT EXISTS flapi_job_steps ("
            "run_id VARCHAR NOT NULL, step_index INTEGER NOT NULL, step_name VARCHAR NOT NULL, "
            "status VARCHAR NOT NULL, started_at_ms BIGINT NOT NULL DEFAULT 0, finished_at_ms BIGINT NOT NULL DEFAULT 0, "
            "log_text VARCHAR NOT NULL DEFAULT '', PRIMARY KEY (run_id, step_index))",
            {});
        store.exec(
            "INSERT INTO flapi_job_runs VALUES ('jrun_old','j1','noop','abc','manual','ops','','','',0,'running',1,1000,1000,0,0,0,NULL,'','')",
            {});
        store.exec(
            "INSERT INTO flapi_job_steps VALUES ('jrun_old',0,'step0','running',1000,0,'partial')",
            {});

        JobEngine::Options opts;
        opts.workers = 1;
        opts.max_log_bytes_per_run = 64;
        opts.max_history_runs = 10;
        JobEngine engine(opts, store.callback());
        engine.registerRunner("noisy", std::make_shared<LambdaRunner>([](JobContext& ctx) {
            ctx.append_log("main", std::string(200, 'X'));
            return JobOutcome{.ok = true, .rows_affected = std::nullopt, .summary_json = "{}", .error_message = ""};
        }));
        engine.start();

        // Recovered interrupted run is marked failed with reason.
        auto recovered = engine.getRun("jrun_old");
        REQUIRE(recovered.has_value());
        REQUIRE(recovered->status == JobRunStatus::Failed);
        REQUIRE(recovered->error_message == "interrupted by restart");
        REQUIRE_FALSE(recovered->rows_affected.has_value());
        auto recovered_logs = engine.getRunLogs("jrun_old");
        REQUIRE(recovered_logs.size() == 1);
        REQUIRE(recovered_logs[0].status == "failed");

        // Persistence failure fails closed with PersistenceFailed.
        JobConfig jcfg;
        jcfg.id = "noisy_job";
        jcfg.runner = "noisy";
        engine.upsertJob(jcfg);
        store.failNext();
        REQUIRE(engine.triggerJob("noisy_job", TriggerKind::Manual, "ops", "k-fail").outcome ==
                JobTriggerOutcome::PersistenceFailed);

        // Retry with same key succeeds (no phantom reservation left behind).
        auto ok = engine.triggerJob("noisy_job", TriggerKind::Manual, "ops", "k-fail", "fp-ok");
        REQUIRE(ok.outcome == JobTriggerOutcome::Accepted);
        REQUIRE(waitForStatus(engine, ok.run_id, JobRunStatus::Succeeded));
        auto logs = engine.getRunLogs(ok.run_id);
        REQUIRE(logs.size() == 1);
        REQUIRE(logs[0].log_text.find("[truncated]") != std::string::npos);

        // Close admission immediately rejects new triggers.
        engine.closeAdmission();
        REQUIRE(engine.triggerJob("noisy_job", TriggerKind::Manual, "ops").outcome ==
                JobTriggerOutcome::RejectedStopping);
        engine.stop();
        engine.stop();  // idempotent
    }

    // Reopen persisted DB and verify idempotency key survived restart.
    {
        DuckDbJobStore store(db_path);
        JobEngine engine(JobEngine::Options{.workers = 1}, store.callback());
        JobConfig jcfg;
        jcfg.id = "noisy_job";
        jcfg.runner = "noisy";
        engine.upsertJob(jcfg);
        auto replay = engine.triggerJob("noisy_job", TriggerKind::Manual, "ops", "k-fail", "fp-ok");
        REQUIRE(replay.outcome == JobTriggerOutcome::IdempotencyReplay);
        auto conflict = engine.triggerJob("noisy_job", TriggerKind::Manual, "ops", "k-fail", "fp-diff");
        REQUIRE(conflict.outcome == JobTriggerOutcome::IdempotencyConflict);
        engine.stop();
    }
}

TEST_CASE("JobEngine built-in runners (cache_refresh, compaction, sql_transform) and config snapshots", "[job_engine][builtins]") {
    TempTestConfig temp(
        "project-name: je\n"
        "http-port: 8080\n"
        "template:\n  path: ./sqls\n"
        "cache:\n  backend: ducklake\n  ducklake:\n    alias: cache\n    metadata-path: ./m.dl\n    data-path: ./d\n"
        "connections:\n  src:\n    properties:\n      path: ./x.parquet\n",
        "job_engine_builtins");
    temp.writeEndpoint("orders.yaml",
                       "url-path: /orders\n"
                       "method: GET\n"
                       "template-source: orders.sql\n"
                       "connection: [src]\n"
                       "cache:\n  enabled: true\n  schema: main\n  table: orders\n");
    temp.writeSqlTemplate("orders.sql", "SELECT 1");
    auto cm = temp.createConfigManager();
    auto adapter = std::make_shared<StubCacheAdapter>();
    auto cache_mgr = std::make_shared<CacheManager>(adapter);

    std::atomic<int> sql_calls{0};
    std::string seen_sql;
    SqlTransformExecutor sql_exec = [&](JobContext&, const std::string& sql, const std::string&,
                                        const std::string& schema, const std::string& table) {
        ++sql_calls;
        seen_sql = sql;
        REQUIRE(schema == "marts");
        REQUIRE(table == "summary");
        return JobOutcome{.ok = true, .rows_affected = 12, .summary_json = "{}", .error_message = ""};
    };

    JobEngine engine(JobEngine::Options{.workers = 2, .tick_interval = std::chrono::milliseconds(20)},
                     nullptr, cm, nullptr, cache_mgr, sql_exec);
    REQUIRE(engine.hasRunner("cache_refresh"));
    REQUIRE(engine.hasRunner("compaction"));
    REQUIRE(engine.hasRunner("sql_transform"));

    // Wire completion callback with cycle propagation.
    std::atomic<int> refresh_events{0};
    std::string ev_chain;
    int ev_depth = -1;
    cache_mgr->setRefreshCompletedCallback(
        [&](const std::string&, const std::string&, const std::string&, bool, std::optional<int64_t>,
            const std::string& cid, int cdepth) {
            ++refresh_events;
            ev_chain = cid;
            ev_depth = cdepth;
        });

    engine.start();

    JobConfig cr;
    cr.id = "refresh_orders";
    cr.runner = "cache_refresh";
    cr.params = {{"schema", "main"}, {"table", "orders"}, {"full", "true"}};
    engine.upsertJob(cr);
    auto r1 = engine.triggerJob("refresh_orders", TriggerKind::Manual, "ops", "", "", "cid-42", 2);
    REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Succeeded));
    REQUIRE(refresh_events.load() == 1);
    REQUIRE(ev_chain == "cid-42");
    REQUIRE(ev_depth == 2);

    JobConfig comp;
    comp.id = "compact_all";
    comp.runner = "compaction";
    engine.upsertJob(comp);
    auto r2 = engine.triggerJob("compact_all", TriggerKind::Manual, "ops");
    REQUIRE(waitForStatus(engine, r2.run_id, JobRunStatus::Succeeded));

    JobConfig st;
    st.id = "mart_sql";
    st.runner = "sql_transform";
    st.params = {{"sql", "SELECT 1 AS x"}, {"target_schema", "marts"}, {"target_table", "summary"}};
    engine.upsertJob(st);
    auto r3 = engine.triggerJob("mart_sql", TriggerKind::Manual, "ops");
    REQUIRE(waitForStatus(engine, r3.run_id, JobRunStatus::Succeeded));
    REQUIRE(sql_calls.load() == 1);
    REQUIRE(seen_sql == "SELECT 1 AS x");

    // Multi-statement SQL refused by sql_transform runner.
    st.params["sql"] = "SELECT 1; DROP TABLE x";
    engine.upsertJob(st);
    auto r4 = engine.triggerJob("mart_sql", TriggerKind::Manual, "ops");
    REQUIRE(waitForStatus(engine, r4.run_id, JobRunStatus::Failed));

    // Mismatched catalog param refused by cache_refresh runner.
    JobConfig cr_bad;
    cr_bad.id = "refresh_bad_cat";
    cr_bad.runner = "cache_refresh";
    cr_bad.params = {{"catalog", "other_cat"}, {"schema", "main"}, {"table", "orders"}};
    engine.upsertJob(cr_bad);
    auto r5 = engine.triggerJob("refresh_bad_cat", TriggerKind::Manual, "ops");
    REQUIRE(waitForStatus(engine, r5.run_id, JobRunStatus::Failed));

    REQUIRE(engine.stop());
}

TEST_CASE("JobEngine Rev 3: PreAttemptGuard, sql_transform written event, cancelRun delayed retry, and stop overrun", "[job_engine][rev3]") {
    std::atomic<bool> block_audit{true};
    std::atomic<int> runner_calls{0};
    PreAttemptGuard guard = [&](const JobRunRecord&) -> std::optional<std::string> {
        if (block_audit.load()) return std::string("GW-U012: audit sink unavailable");
        return std::nullopt;
    };

    JobEngine::Options opts;
    opts.workers = 1;
    opts.tick_interval = std::chrono::milliseconds(20);
    opts.shutdown_timeout = std::chrono::seconds(2);
    JobEngine engine(opts, nullptr, nullptr, nullptr, nullptr,
                     [](JobContext&, const std::string&, const std::string&, const std::string&, const std::string&) {
                         return JobOutcome{.ok = true, .rows_affected = 3, .summary_json = "{}", .error_message = ""};
                     },
                     guard);

    std::atomic<int> downstream_seen{0};
    engine.registerRunner("downstream", std::make_shared<LambdaRunner>([&](JobContext&) {
        ++downstream_seen;
        return JobOutcome{.ok = true, .rows_affected = 1, .summary_json = "{}", .error_message = ""};
    }));
    engine.registerRunner("count_fail", std::make_shared<LambdaRunner>([&](JobContext&) {
        ++runner_calls;
        return JobOutcome{.ok = false, .rows_affected = std::nullopt, .summary_json = "", .error_message = "retry me"};
    }));
    engine.start();

    // 1. PreAttemptGuard blocks attempt before runner runs.
    JobConfig jg;
    jg.id = "guarded_job";
    jg.runner = "count_fail";
    jg.max_retries = 3;
    jg.retry_backoff_s = 10;
    engine.upsertJob(jg);
    auto rg = engine.triggerJob("guarded_job", TriggerKind::Manual, "ops");
    // Wait until attempt 1 failed and is queued in delayed retry (attempt becomes 2).
    const auto d1 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < d1) {
        if (auto r = engine.getRun(rg.run_id); r && r->attempt == 2 && r->next_attempt_at_ms > 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(runner_calls.load() == 0);
    // Cancel while sitting in delayed_retries_!
    REQUIRE(engine.cancelRun(rg.run_id));
    REQUIRE(waitForStatus(engine, rg.run_id, JobRunStatus::Cancelled));

    // 2. sql_transform emits "written" event chaining into downstream job.
    block_audit.store(false);
    JobConfig jtf;
    jtf.id = "tf_src";
    jtf.runner = "sql_transform";
    jtf.params = {{"sql", "SELECT 1"}, {"target_catalog", "lake"}, {"target_schema", "marts"}, {"target_table", "sales"}};
    engine.upsertJob(jtf);

    JobConfig jdown;
    jdown.id = "tf_down";
    jdown.runner = "downstream";
    jdown.triggers.push_back(JobTriggerConfig{.kind = TriggerKind::DataEvent, .table = "lake.marts.sales", .event = "written"});
    engine.upsertJob(jdown);

    auto rt = engine.triggerJob("tf_src", TriggerKind::Manual, "ops");
    REQUIRE(waitForStatus(engine, rt.run_id, JobRunStatus::Succeeded));
    const auto d2 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (downstream_seen.load() < 1 && std::chrono::steady_clock::now() < d2) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(downstream_seen.load() == 1);

    REQUIRE(engine.stop());
}

TEST_CASE("JobEngine Review Regressions: B1, B2, B3, M2, M3, M6, M9, M11", "[job_engine][regressions]") {
    SECTION("B1: sql_transform rejects unsafe target identifiers") {
        JobEngine engine(JobEngine::Options{.enabled = false});
        JobConfig bad;
        bad.id = "bad_tf";
        bad.runner = "sql_transform";
        bad.params = {{"sql", "SELECT 1"}, {"target_schema", "marts; DROP TABLE x"}, {"target_table", "t"}};
        REQUIRE_THROWS_AS(engine.upsertJob(bad), std::invalid_argument);
        bad.params = {{"sql", "SELECT 1"}, {"target_schema", "marts"}, {"target_table", "t\"evil"}};
        REQUIRE_THROWS_AS(engine.upsertJob(bad), std::invalid_argument);
    }

    SECTION("B2: coalesced follow-up is not runnable before Phase 2 SQL tx commits") {
        std::atomic<bool> block_persist{false};
        std::atomic<bool> persist_entered{false};
        std::atomic<bool> allow_persist{false};
        std::atomic<bool> throw_persist{false};
        std::atomic<int> run_count{0};
        std::atomic<bool> release_first{false};
        std::mutex id_mu;
        std::string r1_id;

        JobEngine::SqlExec sql = [&](const std::string& q, const std::vector<JobEngine::SqlParam>& params) {
            bool is_followup = false;
            if (block_persist.load() && q.find("INSERT OR REPLACE INTO flapi_job_runs") != std::string::npos) {
                std::lock_guard<std::mutex> lock(id_mu);
                if (!r1_id.empty() && !params.empty() && params[0].has_value() && *params[0] != r1_id) {
                    is_followup = true;
                }
            }
            if (is_followup) {
                persist_entered.store(true);
                while (!allow_persist.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                if (throw_persist.load()) {
                    throw std::runtime_error("disk full");
                }
            }
            return std::vector<JobEngine::SqlRow>{};
        };

        JobEngine engine(JobEngine::Options{.workers = 2, .tick_interval = std::chrono::milliseconds(20)}, sql);
        std::atomic<bool> r1_entered_runner{false};
        engine.registerRunner("gate", std::make_shared<LambdaRunner>([&](JobContext&) {
            const int n = ++run_count;
            if (n == 1) {
                r1_entered_runner.store(true);
                while (!release_first.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return JobOutcome{.ok = true, .rows_affected = n, .summary_json = std::string(70000, 'a'), .error_message = ""};
        }));
        engine.start();

        JobConfig cfg;
        cfg.id = "coal_tx";
        cfg.runner = "gate";
        cfg.concurrency_policy = ConcurrencyPolicy::Coalesce;
        engine.upsertJob(cfg);

        auto r1 = engine.triggerJob("coal_tx", TriggerKind::Manual, "u1");
        {
            std::lock_guard<std::mutex> lock(id_mu);
            r1_id = r1.run_id;
        }
        REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Running));
        // Ensure r1 has already finished persisting its Running row and entered runner->run().
        const auto runner_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!r1_entered_runner.load() && std::chrono::steady_clock::now() < runner_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(r1_entered_runner.load());

        // Block Phase 2 of follow-up trigger ONLY, finish r1 during Phase 2, then fail Phase 2.
        block_persist.store(true);
        throw_persist.store(true);
        std::atomic<bool> t2_ok{false};
        std::thread t2([&] {
            auto r2 = engine.triggerJob("coal_tx", TriggerKind::Manual, "u2");
            t2_ok.store(r2.outcome == JobTriggerOutcome::PersistenceFailed);
        });
        struct JoinGuard {
            std::atomic<bool>& allow_persist;
            std::atomic<bool>& release_first;
            std::thread& t2;
            ~JoinGuard() {
                allow_persist.store(true);
                release_first.store(true);
                if (t2.joinable()) t2.join();
            }
        } guard{allow_persist, release_first, t2};

        const auto persist_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!persist_entered.load() && std::chrono::steady_clock::now() < persist_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(persist_entered.load());
        release_first.store(true);
        // r1 sets status = Succeeded in memory BEFORE releasing persist_mu wait (which t2 holds).
        REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Succeeded));
        // Oversized summary_json replaced with valid bounded JSON (M11).
        REQUIRE(engine.getRun(r1.run_id)->summary_json == "{\"truncated\":true}");
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        REQUIRE(run_count.load() == 1);  // unpersisted follow-up never ran!
        allow_persist.store(true);
        t2.join();
        REQUIRE(t2_ok.load());
        REQUIRE_FALSE(engine.hasActiveRuns("coal_tx"));
        REQUIRE(engine.stop());
    }

    SECTION("B3 + M3: cancelling a backing-off retry promotes its coalesced follow-up; removeJob cancels delayed") {
        JobEngine engine(JobEngine::Options{.workers = 1, .tick_interval = std::chrono::milliseconds(20)});
        std::atomic<int> calls{0};
        engine.registerRunner("fail_once_then_ok", std::make_shared<LambdaRunner>([&](JobContext&) {
            const int n = ++calls;
            if (n == 1) {
                return JobOutcome{.ok = false, .rows_affected = std::nullopt, .summary_json = "", .error_message = "fail"};
            }
            return JobOutcome{.ok = true, .rows_affected = n, .summary_json = "{}", .error_message = ""};
        }));
        engine.start();

        JobConfig cfg;
        cfg.id = "b3_job";
        cfg.runner = "fail_once_then_ok";
        cfg.concurrency_policy = ConcurrencyPolicy::Coalesce;
        cfg.max_retries = 2;
        cfg.retry_backoff_s = 30;
        engine.upsertJob(cfg);

        auto r1 = engine.triggerJob("b3_job", TriggerKind::Manual, "ops");
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < dl) {
            if (auto r = engine.getRun(r1.run_id); r && r->attempt == 2 && r->next_attempt_at_ms > 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        auto r2 = engine.triggerJob("b3_job", TriggerKind::Manual, "ops2");
        REQUIRE(r2.outcome == JobTriggerOutcome::Coalesced);
        REQUIRE(r2.run_id != r1.run_id);
        REQUIRE(engine.cancelRun(r1.run_id));
        REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Cancelled));
        REQUIRE(waitForStatus(engine, r2.run_id, JobRunStatus::Succeeded));

        // M3: removeJob(id, true) marks delayed retry Cancelled.
        calls.store(0);
        auto r3 = engine.triggerJob("b3_job", TriggerKind::Manual, "ops3");
        const auto dl2 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < dl2) {
            if (auto r = engine.getRun(r3.run_id); r && r->attempt == 2 && r->next_attempt_at_ms > 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(engine.removeJob("b3_job", true));
        REQUIRE(waitForStatus(engine, r3.run_id, JobRunStatus::Cancelled));
        REQUIRE_FALSE(engine.hasActiveRuns("b3_job"));
        REQUIRE(engine.stop());
    }

    SECTION("M2: ConcurrencyPolicy::Queue never runs same job concurrently across multiple workers") {
        JobEngine engine(JobEngine::Options{.workers = 4, .queue_depth = 8, .tick_interval = std::chrono::milliseconds(20)});
        std::atomic<int> concurrent{0};
        std::atomic<int> max_concurrent{0};
        engine.registerRunner("serial", std::make_shared<LambdaRunner>([&](JobContext&) {
            const int cur = ++concurrent;
            int prev = max_concurrent.load();
            while (cur > prev && !max_concurrent.compare_exchange_weak(prev, cur)) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            --concurrent;
            return JobOutcome{.ok = true, .rows_affected = 1, .summary_json = "{}", .error_message = ""};
        }));
        engine.start();

        JobConfig cfg;
        cfg.id = "q_serial";
        cfg.runner = "serial";
        cfg.concurrency_policy = ConcurrencyPolicy::Queue;
        engine.upsertJob(cfg);

        auto r1 = engine.triggerJob("q_serial", TriggerKind::Manual, "u1");
        auto r2 = engine.triggerJob("q_serial", TriggerKind::Manual, "u2");
        auto r3 = engine.triggerJob("q_serial", TriggerKind::Manual, "u3");
        REQUIRE(waitForStatus(engine, r1.run_id, JobRunStatus::Succeeded));
        REQUIRE(waitForStatus(engine, r2.run_id, JobRunStatus::Succeeded));
        REQUIRE(waitForStatus(engine, r3.run_id, JobRunStatus::Succeeded));
        REQUIRE(max_concurrent.load() == 1);
        REQUIRE(engine.stop());
    }

    SECTION("M6: recovery loads newest runs AND unexpired idempotency-pinned runs") {
        TempDirectory temp("job_m6");
        const std::string db_path = (temp.fsPath() / "m6.duckdb").string();
        DuckDbJobStore store(db_path);
        // Initialize schema via temporary engine.
        {
            JobEngine init(JobEngine::Options{.max_history_runs = 10}, store.callback());
            init.stop();
        }
        const std::int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::system_clock::now().time_since_epoch())
                                        .count();
        for (int i = 0; i < 15; ++i) {
            store.exec(
                "INSERT INTO flapi_job_runs VALUES (?,?, 'noop','', 'manual','ops','','','',0,'succeeded',1,?,0,?,0,0,NULL,'','')",
                {"jrun_" + std::to_string(i), "j1", std::to_string(1000 + i), std::to_string(1000 + i)});
        }
        store.exec(
            "INSERT INTO flapi_job_idempotency VALUES ('j1','ops','pinned','fp','jrun_0',?,?)",
            {std::to_string(now_ms), std::to_string(now_ms + 60000)});

        JobEngine recovered(JobEngine::Options{.max_history_runs = 10}, store.callback());
        REQUIRE(recovered.getRun("jrun_14").has_value());  // newest kept!
        REQUIRE(recovered.getRun("jrun_0").has_value());   // pinned kept!
        REQUIRE(recovered.stop());
    }
}
