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

}  // namespace test
}  // namespace flapi
