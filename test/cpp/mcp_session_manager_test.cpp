#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <set>
#include <thread>

#include "mcp_session_manager.hpp"

using namespace std::chrono_literals;

namespace flapi {
namespace test {

namespace {

// Polls `done` until it holds or `budget` passes; the expiry timer runs on its own thread.
template <typename Predicate>
bool eventually(Predicate done, std::chrono::milliseconds budget = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return done();
}

}  // namespace

TEST_CASE("MCPSessionManager: the session count never exceeds the cap", "[mcp][session]") {
    MCPSessionManager manager;
    manager.setMaxSessions(3);
    std::set<std::string> ids;
    for (int i = 0; i < 50; ++i) {
        ids.insert(manager.createSession());
        REQUIRE(manager.getActiveSessionCount() <= 3);
    }
    REQUIRE(ids.size() == 50);
    REQUIRE(manager.getActiveSessionCount() == 3);
}

TEST_CASE("MCPSessionManager: at the cap the least recently active session goes", "[mcp][session]") {
    MCPSessionManager manager;
    manager.setMaxSessions(2);
    const auto first = manager.createSession();
    std::this_thread::sleep_for(2ms);
    const auto second = manager.createSession();
    std::this_thread::sleep_for(2ms);
    manager.updateSessionActivity(first);   // `second` is now the idlest
    const auto third = manager.createSession();

    REQUIRE(manager.isSessionValid(first));
    REQUIRE_FALSE(manager.isSessionValid(second));
    REQUIRE(manager.isSessionValid(third));
}

TEST_CASE("MCPSessionManager: a cap of zero is refused", "[mcp][session]") {
    MCPSessionManager manager;
    REQUIRE_THROWS_AS(manager.setMaxSessions(0), std::invalid_argument);
}

TEST_CASE("MCPSessionManager: the expiry timer removes idle sessions without any call", "[mcp][session]") {
    MCPSessionManager manager;
    manager.setSessionTimeout(200ms);
    manager.startExpiryTimer(50ms);
    manager.createSession();
    manager.createSession();
    REQUIRE(manager.getActiveSessionCount() == 2);
    // getActiveSessionCount() only counts; nothing else touches the sessions.
    REQUIRE(eventually([&] { return manager.getActiveSessionCount() == 0; }));
}

TEST_CASE("MCPSessionManager: an active session survives the timer", "[mcp][session]") {
    MCPSessionManager manager;
    manager.setSessionTimeout(300ms);
    manager.startExpiryTimer(30ms);
    const auto id = manager.createSession();
    for (int i = 0; i < 20; ++i) {
        std::this_thread::sleep_for(30ms);
        manager.updateSessionActivity(id);
    }
    REQUIRE(manager.isSessionValid(id));
}

TEST_CASE("MCPSessionManager: destroying it stops the timer promptly", "[mcp][session]") {
    const auto started = std::chrono::steady_clock::now();
    {
        MCPSessionManager manager;
        manager.startExpiryTimer(std::chrono::minutes(10));
        manager.createSession();
    }
    REQUIRE(std::chrono::steady_clock::now() - started < 2s);
}

TEST_CASE("MCPSessionManager: the defaults are a 30 minute idle timeout and 1000 sessions", "[mcp][session]") {
    MCPSessionManager manager;
    REQUIRE(manager.getSessionTimeout() == std::chrono::minutes(30));
    REQUIRE(manager.getMaxSessions() == 1000);
}

TEST_CASE("MCPSessionManager: SSE subscribe, broadcast, and dead-client cleanup (#232)", "[mcp][session][sse]") {
    MCPSessionManager manager;
    std::atomic<int> wakes{0};
    auto sub1 = manager.subscribeSSE("sess-1", [&] { ++wakes; });
    auto sub2 = manager.subscribeSSE("sess-2", [&] { ++wakes; });
    REQUIRE(sub1 > 0);
    REQUIRE(sub2 > 0);
    REQUIRE(manager.getSSESubscriberCount() == 2);

    const auto sent = manager.broadcastSSENotification("notifications/tools/list_changed");
    REQUIRE(sent == 2);
    REQUIRE(wakes.load() >= 2);

    std::string frame1;
    std::string frame2;
    REQUIRE(manager.popSSEEvent(sub1, frame1, 200ms));
    REQUIRE(manager.popSSEEvent(sub2, frame2, 200ms));
    REQUIRE(frame1.find("\"jsonrpc\":\"2.0\"") != std::string::npos);
    REQUIRE(frame1.find("\"method\":\"notifications/tools/list_changed\"") != std::string::npos);
    REQUIRE(frame1.find("data: ") != std::string::npos);
    REQUIRE(frame1.find("\n\n") != std::string::npos);
    REQUIRE(frame1 == frame2);

    // Session-targeted notification only reaches matching subscriber
    REQUIRE(manager.sendSSENotificationToSession("sess-1", "notifications/resources/list_changed") == 1);
    REQUIRE(manager.popSSEEvent(sub1, frame1, 200ms));
    REQUIRE(frame1.find("notifications/resources/list_changed") != std::string::npos);
    REQUIRE_FALSE(manager.tryPopSSEEvent(sub2).has_value());

    // Unsubscribing cleans up the subscriber immediately
    manager.unsubscribeSSE(sub1);
    REQUIRE(manager.getSSESubscriberCount() == 1);

    // Removing a session closes and removes its SSE subscribers
    manager.removeSession("sess-2");
    REQUIRE(manager.getSSESubscriberCount() == 0);
}

TEST_CASE("MCPSessionManager: SSE bounded queue enforces backpressure (#232)", "[mcp][session][sse]") {
    MCPSessionManager manager;
    auto sub = manager.subscribeSSE("", {}, /*max_queue_size=*/3);
    REQUIRE(sub > 0);

    for (int i = 0; i < 6; ++i) {
        manager.broadcastSSENotification("notifications/tools/list_changed",
                                           "{\"seq\":" + std::to_string(i) + "}");
    }

    std::vector<std::string> frames;
    while (auto f = manager.tryPopSSEEvent(sub)) {
        frames.push_back(*f);
    }
    REQUIRE(frames.size() == 3);
    // Oldest frames dropped; newest retained
    REQUIRE(frames.front().find("\"seq\":3") != std::string::npos);
    REQUIRE(frames.back().find("\"seq\":5") != std::string::npos);
}

TEST_CASE("MCPSessionManager: SSE keepalive and shutdown wakeup (#232)", "[mcp][session][sse]") {
    MCPSessionManager manager;
    auto sub = manager.subscribeSSE("sess-keepalive");
    REQUIRE(sub > 0);

    REQUIRE(manager.broadcastSSEKeepAlive() == 1);
    std::string ka;
    REQUIRE(manager.popSSEEvent(sub, ka, 200ms));
    REQUIRE(ka == ": keepalive\n\n");

    // Blocking waiter must wake immediately on shutdownSSE()
    std::atomic<bool> waiter_returned{false};
    std::atomic<bool> popped{true};
    std::thread waiter([&] {
        std::string unused;
        popped = manager.popSSEEvent(sub, unused, 5000ms);
        waiter_returned = true;
    });

    std::this_thread::sleep_for(30ms);
    const auto t0 = std::chrono::steady_clock::now();
    manager.shutdownSSE();
    waiter.join();
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    REQUIRE(waiter_returned.load());
    REQUIRE_FALSE(popped.load());
    REQUIRE(elapsed < 1000ms);
    REQUIRE(manager.getSSESubscriberCount() == 0);
    // Subscriptions after shutdown are refused
    REQUIRE(manager.subscribeSSE("after-stop") == 0);
}

TEST_CASE("MCPSessionManager: evicting and lazily expiring sessions close SSE subscribers (V-08)", "[mcp][session][sse]") {
    SECTION("makeRoomLocked eviction closes SSE subscribers of evicted session") {
        MCPSessionManager manager;
        manager.setMaxSessions(2);

        const auto s1 = manager.createSession();
        std::this_thread::sleep_for(2ms);
        const auto s2 = manager.createSession();
        std::this_thread::sleep_for(2ms);
        manager.updateSessionActivity(s2);  // s1 is idlest and will be evicted

        std::atomic<int> s1_wakes{0};
        auto sub1 = manager.subscribeSSE(s1, [&] { ++s1_wakes; });
        auto sub2 = manager.subscribeSSE(s2);
        REQUIRE(sub1 > 0);
        REQUIRE(sub2 > 0);
        REQUIRE(manager.getSSESubscriberCount() == 2);

        // Creating a third session evicts s1.
        const auto s3 = manager.createSession();
        REQUIRE_FALSE(manager.isSessionValid(s1));
        REQUIRE(manager.isSessionValid(s2));
        REQUIRE(manager.isSessionValid(s3));

        REQUIRE(manager.isSSESubscriberClosed(sub1));
        REQUIRE_FALSE(manager.isSSESubscriberClosed(sub2));
        REQUIRE(manager.getSSESubscriberCount() == 1);
        REQUIRE(s1_wakes.load() >= 1);
    }

    SECTION("getSession lazy expiry closes SSE subscribers of expired session") {
        MCPSessionManager manager;
        manager.setSessionTimeout(30ms);

        const auto s1 = manager.createSession();
        auto sub1 = manager.subscribeSSE(s1);
        REQUIRE(sub1 > 0);
        REQUIRE(manager.getSSESubscriberCount() == 1);

        std::this_thread::sleep_for(50ms);
        REQUIRE_FALSE(manager.getSession(s1).has_value());

        REQUIRE(manager.isSSESubscriberClosed(sub1));
        REQUIRE(manager.getSSESubscriberCount() == 0);
    }
}

TEST_CASE("MCPSessionManager: SSE framing escapes control chars and prevents newline splitting (V-11)", "[mcp][session][sse]") {
    MCPSessionManager manager;
    auto sub = manager.subscribeSSE("sess-framing");
    REQUIRE(sub > 0);

    // Control char in method + multi-line params_json must stay a single valid JSON-RPC SSE data line.
    const std::string bad_method = std::string("notifications/test") + '\x01' + '\x1f';
    const std::string multiline_params = "{\n  \"msg\": \"hello\"\n}";
    REQUIRE(manager.broadcastSSENotification(bad_method, multiline_params) == 1);

    std::string frame;
    REQUIRE(manager.popSSEEvent(sub, frame, 200ms));
    REQUIRE(frame.rfind("data: ", 0) == 0);
    REQUIRE(frame.size() > 8);
    REQUIRE(frame.substr(frame.size() - 2) == "\n\n");
    const std::string data_payload = frame.substr(6, frame.size() - 8);
    // No raw CR/LF inside the single SSE data line.
    REQUIRE(data_payload.find('\n') == std::string::npos);
    REQUIRE(data_payload.find('\r') == std::string::npos);
    // Control chars in method must be JSON-escaped (\u0001), not dropped.
    REQUIRE(data_payload.find("\\u0001") != std::string::npos);
    REQUIRE(data_payload.find("\\u001f") != std::string::npos);
}

}  // namespace test
}  // namespace flapi
