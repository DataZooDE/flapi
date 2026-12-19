#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <set>
#include <thread>

#include <crow/http_request.h>
#include <crow/utility.h>
#include <jwt-cpp/jwt.h>

#include "mcp_auth_handler.hpp"
#include "mcp_client_capabilities.hpp"
#include "mcp_session_manager.hpp"
#include "test_utils.hpp"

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

TEST_CASE("MCPClientCapabilitiesDetector: detects capabilities, protocols, and MCP Apps extension",
          "[mcp][capabilities]") {
    SECTION("non-object or empty initialize params yield defaults") {
        auto from_null = MCPClientCapabilitiesDetector::detectFromInitialize(crow::json::wvalue());
        CHECK_FALSE(MCPClientCapabilitiesDetector::supportsSampling(from_null));
        CHECK_FALSE(MCPClientCapabilitiesDetector::supportsRoots(from_null));
        CHECK_FALSE(MCPClientCapabilitiesDetector::supportsLogging(from_null));
        CHECK_FALSE(MCPClientCapabilitiesDetector::supportsMcpApp(from_null));
        CHECK(MCPClientCapabilitiesDetector::getSupportedProtocols(from_null).empty());

        crow::json::wvalue non_obj_caps;
        non_obj_caps["capabilities"] = "invalid";
        auto from_bad = MCPClientCapabilitiesDetector::detectFromInitialize(non_obj_caps);
        CHECK_FALSE(MCPClientCapabilitiesDetector::supportsSampling(from_bad));
    }

    SECTION("extracts sampling, roots, supportedProtocols, and MCP Apps UI extension") {
        crow::json::wvalue params;
        params["capabilities"]["sampling"] = true;
        params["capabilities"]["roots"] = false;
        params["capabilities"]["custom"]["supportedProtocols"] = crow::json::wvalue::list();
        params["capabilities"]["custom"]["supportedProtocols"][0] = "2025-11-25";
        params["capabilities"]["custom"]["supportedProtocols"][1] = "2026-07-28";
        params["capabilities"]["custom"]["supportedProtocols"][2] = 123;  // non-string skipped
        params["capabilities"]["other"] = "not-an-object";
        params["capabilities"]["extensions"]["io.modelcontextprotocol/ui"]["mimeTypes"] =
            crow::json::wvalue::list();
        params["capabilities"]["extensions"]["io.modelcontextprotocol/ui"]["mimeTypes"][0] = "text/plain";
        params["capabilities"]["extensions"]["io.modelcontextprotocol/ui"]["mimeTypes"][1] =
            "text/html;profile=mcp-app";

        auto caps = MCPClientCapabilitiesDetector::detectFromInitialize(params);
        CHECK(MCPClientCapabilitiesDetector::supportsSampling(caps));
        CHECK_FALSE(MCPClientCapabilitiesDetector::supportsRoots(caps));
        CHECK(MCPClientCapabilitiesDetector::supportsMcpApp(caps));
        auto protocols = MCPClientCapabilitiesDetector::getSupportedProtocols(caps);
        REQUIRE(protocols.size() == 2);
        CHECK(protocols[0].find("2025-11-25") != std::string::npos);
        CHECK(protocols[1].find("2026-07-28") != std::string::npos);
    }

    SECTION("hasMcpAppExtension rejects malformed or missing structures") {
        CHECK_FALSE(MCPClientCapabilitiesDetector::hasMcpAppExtension(crow::json::load("null")));
        CHECK_FALSE(MCPClientCapabilitiesDetector::hasMcpAppExtension(crow::json::load("[]")));
        CHECK_FALSE(MCPClientCapabilitiesDetector::hasMcpAppExtension(crow::json::load("{}")));
        CHECK_FALSE(MCPClientCapabilitiesDetector::hasMcpAppExtension(crow::json::load(R"({"extensions":"bad"})")));
        CHECK_FALSE(MCPClientCapabilitiesDetector::hasMcpAppExtension(crow::json::load(R"({"extensions":{}})")));
        CHECK_FALSE(MCPClientCapabilitiesDetector::hasMcpAppExtension(
            crow::json::load(R"({"extensions":{"io.modelcontextprotocol/ui":"bad"}})")));
        CHECK_FALSE(MCPClientCapabilitiesDetector::hasMcpAppExtension(
            crow::json::load(R"({"extensions":{"io.modelcontextprotocol/ui":{}}})")));
        CHECK_FALSE(MCPClientCapabilitiesDetector::hasMcpAppExtension(
            crow::json::load(R"({"extensions":{"io.modelcontextprotocol/ui":{"mimeTypes":"bad"}}})")));
        CHECK_FALSE(MCPClientCapabilitiesDetector::hasMcpAppExtension(
            crow::json::load(R"({"extensions":{"io.modelcontextprotocol/ui":{"mimeTypes":[42,"text/html"]}}})")));
        CHECK(MCPClientCapabilitiesDetector::hasMcpAppExtension(
            crow::json::load(R"({"extensions":{"io.modelcontextprotocol/ui":{"mimeTypes":["text/html;profile=mcp-app"]}}})")));
    }
}

TEST_CASE("MCPAuthHandler: disabled, unknown type, method overrides, and error branches",
          "[mcp][auth]") {
    SECTION("auth disabled returns nullopt and never requires auth") {
        const std::string yaml = R"(
project-name: mcp-auth-disabled
template:
  path: ./sqls
connections:
  inmem:
    properties: {}
mcp:
  enabled: true
  auth:
    enabled: false
)";
        TempTestConfig temp(yaml, "flapi_mcp_auth_disabled");
        MCPAuthHandler handler(temp.createConfigManager());
        crow::request req;
        CHECK_FALSE(handler.authenticate(req).has_value());
        CHECK_FALSE(handler.methodRequiresAuth("tools/call"));
        CHECK(handler.authorizeMethod("tools/call", std::nullopt));
    }

    SECTION("unknown auth type is rejected at config load; method-level overrides work") {
        const std::string bad_yaml = R"(
project-name: mcp-auth-unknown
template:
  path: ./sqls
connections:
  inmem:
    properties: {}
mcp:
  enabled: true
  auth:
    enabled: true
    type: kerberos
)";
        TempTestConfig bad_temp(bad_yaml, "flapi_mcp_auth_unknown");
        REQUIRE_THROWS_AS(bad_temp.createConfigManager(), ConfigurationError);

        const std::string yaml = R"(
project-name: mcp-auth-overrides
template:
  path: ./sqls
connections:
  inmem:
    properties: {}
mcp:
  enabled: true
  auth:
    enabled: true
    type: basic
    users:
      - username: alice
        password: pw
        roles: [admin]
    methods:
      ping:
        required: false
      tools/call:
        required: true
)";
        TempTestConfig temp(yaml, "flapi_mcp_auth_overrides");
        MCPAuthHandler handler(temp.createConfigManager());

        CHECK_FALSE(handler.methodRequiresAuth("ping"));
        CHECK(handler.methodRequiresAuth("tools/call"));
        CHECK(handler.methodRequiresAuth("resources/read"));
        CHECK(handler.authorizeMethod("ping", std::nullopt));
        CHECK_FALSE(handler.authorizeMethod("tools/call", std::nullopt));
        MCPSession::AuthContext unauth;
        CHECK_FALSE(handler.authorizeMethod("tools/call", unauth));
        MCPSession::AuthContext authed;
        authed.authenticated = true;
        CHECK(handler.authorizeMethod("tools/call", authed));

        crow::request no_hdr;
        CHECK_FALSE(handler.authenticate(no_hdr).has_value());
    }

    SECTION("basic auth rejects malformed header and control characters in identity") {
        const std::string yaml = R"(
project-name: mcp-auth-basic-edge
template:
  path: ./sqls
connections:
  inmem:
    properties: {}
mcp:
  enabled: true
  auth:
    enabled: true
    type: basic
    users:
      - username: alice
        password: pw
        roles: [admin]
      - username: "bad\nuser"
        password: pw
        roles: [admin]
      - username: comma_role
        password: pw
        roles: ["a,b"]
)";
        TempTestConfig temp(yaml, "flapi_mcp_auth_basic_edge");
        MCPAuthHandler handler(temp.createConfigManager());

        auto make_req = [](const std::string& header) {
            crow::request req;
            req.add_header("Authorization", header);
            return req;
        };
        auto b64 = [](const std::string& s) {
            return "Basic " + crow::utility::base64encode(s, s.size());
        };

        CHECK_FALSE(handler.authenticate(make_req("NotBasic abc")).has_value());
        CHECK_FALSE(handler.authenticate(make_req(b64("no-colon"))).has_value());
        CHECK_FALSE(handler.authenticate(make_req(b64("alice:wrong"))).has_value());
        CHECK_FALSE(handler.authenticate(make_req(b64("bad\nuser:pw"))).has_value());
        CHECK_FALSE(handler.authenticate(make_req(b64("comma_role:pw"))).has_value());

        auto ok = handler.authenticate(make_req(b64("alice:pw")));
        REQUIRE(ok.has_value());
        CHECK(ok->authenticated);
        CHECK(ok->username == "alice");
        CHECK(ok->auth_type == "basic");
        CHECK(ok->roles == std::vector<std::string>{"admin"});
    }

    SECTION("bearer auth populates email and roles, rejects malformed header and bad identity") {
        const std::string yaml = R"(
project-name: mcp-auth-bearer-edge
template:
  path: ./sqls
connections:
  inmem:
    properties: {}
mcp:
  enabled: true
  auth:
    enabled: true
    type: bearer
    jwt-secret: test-secret-123456
    jwt-issuer: flapi
)";
        TempTestConfig temp(yaml, "flapi_mcp_auth_bearer_edge");
        MCPAuthHandler handler(temp.createConfigManager());

        crow::request bad_hdr;
        bad_hdr.add_header("Authorization", "Basic abc");
        CHECK_FALSE(handler.authenticate(bad_hdr).has_value());

        auto bad_sub = jwt::create()
            .set_issuer("flapi")
            .set_payload_claim("sub", jwt::claim(std::string("bad\nname")))
            .sign(jwt::algorithm::hs256{"test-secret-123456"});
        crow::request req_bad_sub;
        req_bad_sub.add_header("Authorization", "Bearer " + bad_sub);
        CHECK_FALSE(handler.authenticate(req_bad_sub).has_value());

        auto good = jwt::create()
            .set_issuer("flapi")
            .set_payload_claim("sub", jwt::claim(std::string("bob")))
            .set_payload_claim("email", jwt::claim(std::string("bob@example.com")))
            .set_payload_claim("roles", jwt::claim(std::set<std::string>{"analyst"}))
            .sign(jwt::algorithm::hs256{"test-secret-123456"});
        crow::request req_good;
        req_good.add_header("Authorization", "Bearer " + good);
        auto ok = handler.authenticate(req_good);
        REQUIRE(ok.has_value());
        CHECK(ok->authenticated);
        CHECK(ok->username == "bob");
        CHECK(ok->email == "bob@example.com");
        CHECK(ok->roles == std::vector<std::string>{"analyst"});
        CHECK(ok->auth_type == "bearer");
    }

    SECTION("oidc auth rejects non-Bearer header and missing OIDC config") {
        const std::string yaml = R"(
project-name: mcp-auth-oidc-edge
template:
  path: ./sqls
connections:
  inmem:
    properties: {}
mcp:
  enabled: true
  auth:
    enabled: true
    type: oidc
)";
        TempTestConfig temp(yaml, "flapi_mcp_auth_oidc_edge");
        MCPAuthHandler handler(temp.createConfigManager());

        crow::request non_bearer;
        non_bearer.add_header("Authorization", "Basic abc");
        CHECK_FALSE(handler.authenticate(non_bearer).has_value());

        crow::request bearer_no_cfg;
        bearer_no_cfg.add_header("Authorization", "Bearer a.b.c");
        CHECK_FALSE(handler.authenticate(bearer_no_cfg).has_value());
    }
}

}  // namespace test
}  // namespace flapi
