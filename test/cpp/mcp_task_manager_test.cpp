#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <thread>
#include <vector>

#include "mcp_task_manager.hpp"
#include "request_context.hpp"

namespace flapi {
namespace test {

using Status = MCPTaskManager::Status;

namespace {
bool waitFor(MCPTaskManager& m, const std::string& id, const std::string& principal,
             Status want, int timeout_ms = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        MCPTaskManager::Task t;
        bool found = false;
        if (m.get(id, principal, t, found) && t.status == want) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}
}

TEST_CASE("MCPTaskManager: a submitted task runs and completes", "[mcp][tasks]") {
    MCPTaskManager m(2, 16);
    auto id = m.submit("tool", "alice", 60000, 100,
                       [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) {
                           return std::string("{\"ok\":true}");
                       });
    REQUIRE_FALSE(id.empty());
    REQUIRE(waitFor(m, id, "alice", Status::Completed));

    MCPTaskManager::Task t;
    bool found = false;
    REQUIRE(m.get(id, "alice", t, found));
    REQUIRE(t.result_json == "{\"ok\":true}");
}

TEST_CASE("MCPTaskManager: a throwing work marks the task failed", "[mcp][tasks]") {
    MCPTaskManager m(1, 16);
    auto id = m.submit("tool", "alice", 60000, 100,
                       [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) -> std::string {
                           throw std::runtime_error("boom");
                       });
    REQUIRE(waitFor(m, id, "alice", Status::Failed));
    MCPTaskManager::Task t;
    bool found = false;
    REQUIRE(m.get(id, "alice", t, found));
    REQUIRE(t.error_message == "boom");
}

TEST_CASE("MCPTaskManager: get re-checks principal ownership", "[mcp][tasks]") {
    MCPTaskManager m(1, 16);
    auto id = m.submit("tool", "alice", 60000, 100,
                       [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) {
                           return std::string("{}");
                       });
    REQUIRE(waitFor(m, id, "alice", Status::Completed));

    MCPTaskManager::Task t;
    bool found = false;
    // Wrong principal: not returned, but the task does exist.
    REQUIRE_FALSE(m.get(id, "mallory", t, found));
    REQUIRE(found);
    // Unknown id: not found at all.
    REQUIRE_FALSE(m.get("task_missing", "alice", t, found));
    REQUIRE_FALSE(found);
}

TEST_CASE("MCPTaskManager: cancel is honoured and cross-principal cancel is refused", "[mcp][tasks]") {
    MCPTaskManager m(1, 16);
    std::atomic<bool> release{false};
    // Work blocks until cancelled or released so we can cancel it mid-flight.
    auto id = m.submit("tool", "alice", 60000, 100,
                       [&release](const std::atomic<bool>& cancelled, const MCPTaskManager::SetInterrupt&) {
                           for (int i = 0; i < 200; ++i) {
                               if (cancelled.load() || release.load()) break;
                               std::this_thread::sleep_for(std::chrono::milliseconds(5));
                           }
                           return std::string("{}");
                       });

    REQUIRE_FALSE(m.cancel(id, "mallory"));   // wrong principal
    REQUIRE(m.cancel(id, "alice"));           // owner
    REQUIRE(waitFor(m, id, "alice", Status::Cancelled, 3000));
}

TEST_CASE("MCPTaskManager: cancel fires the preemptive interrupt hook", "[mcp][tasks]") {
    MCPTaskManager m(1, 16);
    std::atomic<bool> interrupted{false};
    // The work publishes an interrupt hook, then blocks on it — proving cancel()
    // reaches a running task preemptively rather than waiting for cooperative
    // polling. (In production the hook interrupts the DuckDB query.)
    auto id = m.submit("tool", "alice", 60000, 100,
                       [&interrupted](const std::atomic<bool>&,
                                      const MCPTaskManager::SetInterrupt& set_interrupt) {
                           set_interrupt([&interrupted]() { interrupted.store(true); });
                           for (int i = 0; i < 400; ++i) {
                               if (interrupted.load()) { break; }
                               std::this_thread::sleep_for(std::chrono::milliseconds(5));
                           }
                           return std::string("{}");
                       });
    // Give the worker time to start and register the hook.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    REQUIRE(m.cancel(id, "alice"));
    REQUIRE(waitFor(m, id, "alice", Status::Cancelled, 3000));
    REQUIRE(interrupted.load());
}

TEST_CASE("MCPTaskManager: queue backpressure returns an empty id", "[mcp][tasks]") {
    // One worker, queue depth 1. Fill the worker with a blocking task, then the
    // queue with one, so a third submit is rejected.
    MCPTaskManager m(1, 1);
    std::atomic<bool> release{false};
    auto blocker = [&release](const std::atomic<bool>& cancelled, const MCPTaskManager::SetInterrupt&) {
        while (!release.load() && !cancelled.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return std::string("{}");
    };
    auto id1 = m.submit("t", "a", 60000, 100, blocker);  // taken by the worker
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto id2 = m.submit("t", "a", 60000, 100, blocker);  // queued
    auto id3 = m.submit("t", "a", 60000, 100, blocker);  // rejected
    REQUIRE_FALSE(id1.empty());
    REQUIRE_FALSE(id2.empty());
    REQUIRE(id3.empty());
    release.store(true);
}

TEST_CASE("MCPTaskManager: on_cancel's answer becomes the status message of a running task", "[mcp][tasks]") {
    MCPTaskManager m(1, 16);
    std::atomic<bool> interrupted{false};
    std::atomic<bool> release{false};
    std::atomic<int> asked{0};
    // The work cannot stop at once: it ignores the interrupt until released, the
    // way a call that is waiting for a remote system does.
    auto id = m.submit(
        "tool", "alice", 60000, 100,
        [&](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt& set_interrupt) {
            set_interrupt([&interrupted]() { interrupted.store(true); });
            while (!release.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            return std::string("{}");
        },
        [&]() {
            asked++;
            // asked before the interrupt fires
            return interrupted.load() ? std::string("too late") : std::string("waits for the remote system");
        },
        "task_00000000000000000000000000000042");
    REQUIRE(id == "task_00000000000000000000000000000042");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    REQUIRE(m.cancel(id, "alice"));
    REQUIRE(asked.load() == 1);
    REQUIRE(interrupted.load());
    MCPTaskManager::Task t;
    bool found = false;
    REQUIRE(m.get(id, "alice", t, found));
    REQUIRE(t.status == Status::Working);
    REQUIRE(t.status_message == "waits for the remote system");
    release.store(true);
    REQUIRE(waitFor(m, id, "alice", Status::Cancelled, 3000));
    REQUIRE(m.get(id, "alice", t, found));
    REQUIRE(t.status_message == "waits for the remote system");
    // once the task has ended, a cancel asks nothing more
    REQUIRE(m.cancel(id, "alice"));
    REQUIRE(asked.load() == 1);
}

TEST_CASE("MCPTaskManager: on_cancel is not asked for a queued task, nor by another principal", "[mcp][tasks]") {
    MCPTaskManager m(1, 16);
    std::atomic<bool> release{false};
    std::atomic<int> asked{0};
    auto blocker = [&release](const std::atomic<bool>& cancelled, const MCPTaskManager::SetInterrupt&) {
        while (!release.load() && !cancelled.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return std::string("{}");
    };
    const auto ask = [&asked]() -> std::string {
        asked++;
        throw std::runtime_error("the host failed");   // counts as no answer
    };
    auto running = m.submit("t", "alice", 60000, 100, blocker, ask);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto queued = m.submit("t", "alice", 60000, 100, blocker, ask);
    REQUIRE_FALSE(m.cancel(queued, "mallory"));
    REQUIRE(m.cancel(queued, "alice"));
    REQUIRE(asked.load() == 0);   // the queued task's work never ran: nothing to explain
    release.store(true);
    REQUIRE(waitFor(m, queued, "alice", Status::Cancelled, 3000));
    REQUIRE(waitFor(m, running, "alice", Status::Completed, 3000));
    MCPTaskManager::Task t;
    bool found = false;
    REQUIRE(m.get(queued, "alice", t, found));
    REQUIRE(t.status_message.empty());
}

TEST_CASE("MCPTaskManager: propagates RequestContext onto worker thread (#275)", "[mcp][tasks]") {
    MCPTaskManager m(1, 16);

    RequestContext origin;
    const std::string expected_req_id = "req-0123456789abcdef";
    std::copy(expected_req_id.begin(), expected_req_id.end(), origin.request_id.begin());
    origin.setTraceId("4bf92f3577b34da6a3ce929d0e0e4736");
    origin.setSpanId("00f067aa0ba902b7");
    origin.sampled = true;
    origin.t0 = std::chrono::steady_clock::now() - std::chrono::seconds(5);

    std::string observed_req_id;
    std::string observed_trace_id;
    std::int64_t observed_elapsed_ms = -1;
    std::string id;
    {
        RequestContextScope scope(&origin);
        id = m.submit("tool", "alice", 60000, 100,
                      [&](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) {
                          if (const auto* rc = RequestContextScope::current()) {
                              observed_req_id = std::string(rc->requestIdView());
                              observed_trace_id = std::string(rc->traceIdView());
                              observed_elapsed_ms = rc->elapsedMs();
                          }
                          return std::string("{}");
                      });
    }
    REQUIRE(waitFor(m, id, "alice", Status::Completed));
    CHECK(observed_req_id == expected_req_id);
    CHECK(observed_trace_id == "4bf92f3577b34da6a3ce929d0e0e4736");
    // Worker resets t0 at execution start so queue wait is not counted as execution time.
    CHECK(observed_elapsed_ms >= 0);
    CHECK(observed_elapsed_ms < 2000);
}

TEST_CASE("MCPTaskManager: concurrent submit enforces queue_depth across persistTask (V-06)", "[mcp][tasks]") {
    std::atomic<int> persist_calls{0};
    auto sql_exec = [&persist_calls](const std::string& sql) -> std::vector<std::map<std::string, std::string>> {
        if (sql.rfind("INSERT", 0) == 0) {
            ++persist_calls;
            // Widen the race window between queue_depth check and push_back.
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        }
        return {};
    };
    MCPTaskManager m(1, /*queue_depth=*/1, sql_exec);

    std::atomic<bool> release{false};
    std::atomic<bool> worker_started{false};
    auto blocker = [&](const std::atomic<bool>& cancelled, const MCPTaskManager::SetInterrupt&) {
        worker_started.store(true);
        while (!release.load() && !cancelled.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return std::string("{}");
    };
    auto first = m.submit("t", "alice", 60000, 100, blocker);
    REQUIRE_FALSE(first.empty());
    // Wait until worker dequeues `first`, leaving queue_ empty.
    for (int i = 0; i < 200 && !worker_started.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(worker_started.load());

    // Now queue_depth is 1: launch 6 concurrent submits. At most ONE may succeed.
    constexpr int kThreads = 6;
    std::vector<std::thread> threads;
    std::atomic<int> accepted{0};
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&]() {
            auto id = m.submit("t", "alice", 60000, 100, blocker);
            if (!id.empty()) {
                ++accepted;
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    release.store(true);
    CHECK(accepted.load() == 1);
}

TEST_CASE("MCPTaskManager: submit racing with shutdown does not enqueue after stop (V-06)", "[mcp][tasks]") {
    std::atomic<bool> entered_insert{false};
    std::atomic<bool> allow_insert_finish{false};
    auto sql_exec = [&](const std::string& sql) -> std::vector<std::map<std::string, std::string>> {
        if (sql.rfind("INSERT", 0) == 0 && !entered_insert.exchange(true)) {
            while (!allow_insert_finish.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        return {};
    };
    MCPTaskManager m(1, 4, sql_exec);
    std::string submitted_id;
    std::thread submitter([&]() {
        submitted_id = m.submit("t", "alice", 60000, 100,
                                [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) {
                                    return std::string("{}");
                                });
    });
    for (int i = 0; i < 200 && !entered_insert.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(entered_insert.load());

    std::thread stopper([&]() { m.shutdown(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    allow_insert_finish.store(true);
    stopper.join();
    submitter.join();

    // Either rejected ("") or immediately cancelled; never stuck Working after shutdown.
    if (!submitted_id.empty()) {
        MCPTaskManager::Task t;
        bool found = false;
        if (m.get(submitted_id, "alice", t, found)) {
            CHECK(t.status != Status::Working);
        }
    }
}

TEST_CASE("MCPTaskManager: terminal TTL is measured from finished_at, not created_at (V-12)", "[mcp][tasks]") {
    MCPTaskManager m(1, 16);
    // Task takes 300ms to run, with ttl_ms = 250ms.
    // Previously created_at was > 250ms old on completion, so it expired immediately!
    auto id = m.submit("slow_short_ttl", "alice", /*ttl_ms=*/250, 100,
                       [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) {
                           std::this_thread::sleep_for(std::chrono::milliseconds(300));
                           return std::string("{\"done\":true}");
                       });
    REQUIRE_FALSE(id.empty());
    REQUIRE(waitFor(m, id, "alice", Status::Completed, 2000));

    MCPTaskManager::Task t;
    bool found = false;
    REQUIRE(m.get(id, "alice", t, found));
    CHECK(t.result_json == "{\"done\":true}");

    // Now wait > 250ms after completion and confirm it DOES expire.
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    REQUIRE_FALSE(m.get(id, "alice", t, found));
}

TEST_CASE("MCPTaskManager: non-std::exception in work does not terminate process (V-12)", "[mcp][tasks]") {
#ifndef _WIN32
    // Run in a forked child so an unhandled non-std exception (std::terminate in RED)
    // fails cleanly instead of aborting the whole Catch2 runner.
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        MCPTaskManager m(1, 16);
        auto id = m.submit("bad_host_hook", "alice", 60000, 100,
                           [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) -> std::string {
                               throw 42;
                           });
        MCPTaskManager::Task t;
        bool found = false;
        for (int i = 0; i < 200; ++i) {
            if (m.get(id, "alice", t, found) && t.status != Status::Working) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        _exit((t.status == Status::Failed) ? 0 : 1);
    }
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
#else
    MCPTaskManager m(1, 16);
    auto id = m.submit("bad_host_hook", "alice", 60000, 100,
                       [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) -> std::string {
                           throw 42;
                       });
    REQUIRE(waitFor(m, id, "alice", Status::Failed, 2000));
#endif
}

TEST_CASE("MCPTaskManager: workers=0 clamps to 1 and shutdown is idempotent", "[mcp][tasks]") {
    MCPTaskManager m(0, 4);
    auto id = m.submit("t", "alice", 60000, 100,
                       [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) {
                           return std::string("{\"ok\":1}");
                       });
    REQUIRE_FALSE(id.empty());
    REQUIRE(waitFor(m, id, "alice", Status::Completed));
    m.shutdown();
    m.shutdown();  // second call is a safe no-op
    auto after_stop = m.submit("t", "alice", 60000, 100,
                               [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) {
                                   return std::string("{}");
                               });
    REQUIRE(after_stop.empty());
}

TEST_CASE("MCPTaskManager: persistence recovery, quote escaping, and error resilience", "[mcp][tasks]") {
    SECTION("recoverTasks handles all statuses, skips empty id, and ages TTL from updated_at_ms") {
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::vector<std::string> statements;
        auto sql_exec = [&](const std::string& sql) -> std::vector<std::map<std::string, std::string>> {
            statements.push_back(sql);
            if (sql.rfind("SELECT", 0) == 0) {
                return {
                    {{"task_id", "t_done"}, {"tool_name", "tool'a"}, {"principal", "al'ice"},
                     {"status", "completed"}, {"ttl_ms", "60000"}, {"poll_interval_ms", "50"},
                     {"result_json", R"({"v":"o'k"})"}, {"error_message", ""},
                     {"updated_at_ms", std::to_string(now_ms)}},
                    {{"task_id", "t_fail"}, {"tool_name", "tb"}, {"principal", "alice"},
                     {"status", "failed"}, {"ttl_ms", "60000"}, {"poll_interval_ms", "50"},
                     {"result_json", ""}, {"error_message", "server restarted"},
                     {"updated_at_ms", std::to_string(now_ms)}},
                    {{"task_id", "t_cancel"}, {"tool_name", "tc"}, {"principal", "alice"},
                     {"status", "cancelled"}, {"ttl_ms", "60000"}, {"poll_interval_ms", "50"},
                     {"result_json", ""}, {"error_message", ""},
                     {"updated_at_ms", std::to_string(now_ms)}},
                    {{"task_id", "t_unknown_status"}, {"tool_name", "td"}, {"principal", "alice"},
                     {"status", "working"}, {"ttl_ms", "0"}, {"poll_interval_ms", "10"},
                     {"result_json", ""}, {"error_message", ""},
                     {"updated_at_ms", "0"}},
                    {{"task_id", "t_expired"}, {"tool_name", "te"}, {"principal", "alice"},
                     {"status", "completed"}, {"ttl_ms", "50"}, {"poll_interval_ms", "10"},
                     {"result_json", "{}"}, {"error_message", ""},
                     {"updated_at_ms", std::to_string(now_ms - 5000)}},
                    {{"task_id", ""}, {"tool_name", "skip"}, {"principal", "alice"},
                     {"status", "completed"}, {"ttl_ms", "60000"}},
                };
            }
            return {};
        };

        MCPTaskManager m(1, 4, sql_exec);
        MCPTaskManager::Task t;
        bool found = false;
        REQUIRE(m.get("t_done", "al'ice", t, found));
        CHECK(t.status == Status::Completed);
        CHECK(t.result_json == R"({"v":"o'k"})");

        REQUIRE(m.get("t_fail", "alice", t, found));
        CHECK(t.status == Status::Failed);
        CHECK(t.error_message == "server restarted");

        REQUIRE(m.get("t_cancel", "alice", t, found));
        CHECK(t.status == Status::Cancelled);

        REQUIRE(m.get("t_unknown_status", "alice", t, found));
        CHECK(t.status == Status::Working);

        // Aged by updated_at_ms: expired on read immediately.
        REQUIRE_FALSE(m.get("t_expired", "alice", t, found));
        REQUIRE_FALSE(found);

        // Single quotes in submitted task fields are SQL-escaped in INSERT.
        auto id = m.submit("it's", "bob's", 60000, 100,
                           [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) {
                               return std::string(R"({"x":"a'b"})");
                           });
        REQUIRE(waitFor(m, id, "bob's", Status::Completed));
        bool saw_escaped = false;
        for (const auto& s : statements) {
            if (s.find("it''s") != std::string::npos && s.find("bob''s") != std::string::npos) {
                saw_escaped = true;
            }
        }
        CHECK(saw_escaped);
    }

    SECTION("exceptions in recoverTasks and persistTask do not break task execution") {
        auto failing_sql = [](const std::string&) -> std::vector<std::map<std::string, std::string>> {
            throw std::runtime_error("db unavailable");
        };
        MCPTaskManager m(1, 4, failing_sql);
        auto id = m.submit("tool", "alice", 60000, 100,
                           [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) {
                               return std::string("{\"ok\":true}");
                           });
        REQUIRE_FALSE(id.empty());
        REQUIRE(waitFor(m, id, "alice", Status::Completed));
    }
}

TEST_CASE("MCPTaskManager: on_cancel exceptions on a running task are swallowed", "[mcp][tasks]") {
    for (bool throw_std : {true, false}) {
        INFO("throw_std=" << throw_std);
        MCPTaskManager m(1, 4);
        std::atomic<bool> interrupted{false};
        std::atomic<bool> hook_ready{false};
        auto id = m.submit(
            "tool", "alice", 60000, 100,
            [&](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt& set_interrupt) {
                set_interrupt([&interrupted]() { interrupted.store(true); });
                hook_ready.store(true);
                while (!interrupted.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                return std::string("{}");
            },
            [throw_std]() -> std::string {
                if (throw_std) {
                    throw std::runtime_error("on_cancel std error");
                }
                throw 99;
            });
        for (int i = 0; i < 200 && !hook_ready.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        REQUIRE(hook_ready.load());
        REQUIRE(m.cancel(id, "alice"));
        REQUIRE(waitFor(m, id, "alice", Status::Cancelled));
        CHECK(interrupted.load());
    }
}

TEST_CASE("MCPTaskManager: cancel unknown id returns false and submit sweeps expired tasks", "[mcp][tasks]") {
    MCPTaskManager m(1, 1);
    REQUIRE_FALSE(m.cancel("task_does_not_exist", "alice"));

    auto id1 = m.submit("t", "alice", /*ttl_ms=*/250, 10,
                        [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) {
                            return std::string("{\"n\":1}");
                        });
    REQUIRE(waitFor(m, id1, "alice", Status::Completed));
    std::this_thread::sleep_for(std::chrono::milliseconds(350));

    // Submitting a new task sweeps the expired terminal entry.
    auto id2 = m.submit("t", "alice", 60000, 10,
                        [](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt&) {
                            return std::string("{\"n\":2}");
                        });
    REQUIRE(waitFor(m, id2, "alice", Status::Completed));
    MCPTaskManager::Task t;
    bool found = false;
    REQUIRE_FALSE(m.get(id1, "alice", t, found));
    REQUIRE_FALSE(found);
}

TEST_CASE("MCPTaskManager: shutdown fires preemptive interrupt on a running task", "[mcp][tasks]") {
    std::atomic<bool> interrupted{false};
    std::atomic<bool> hook_ready{false};
    {
        MCPTaskManager m(1, 4);
        auto id = m.submit(
            "slow", "alice", 60000, 100,
            [&](const std::atomic<bool>&, const MCPTaskManager::SetInterrupt& set_interrupt) {
                set_interrupt([&interrupted]() { interrupted.store(true); });
                hook_ready.store(true);
                while (!interrupted.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                return std::string("{}");
            });
        REQUIRE_FALSE(id.empty());
        for (int i = 0; i < 200 && !hook_ready.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        REQUIRE(hook_ready.load());
        m.shutdown();
    }
    CHECK(interrupted.load());
}

} // namespace test
} // namespace flapi
