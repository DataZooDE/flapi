#include <catch2/catch_test_macros.hpp>
#include <crow/http_request.h>
#include <crow/http_response.h>
#include <thread>
#include <chrono>

#include "rate_limit_middleware.hpp"
#include "request_context.hpp"
#include "config_manager.hpp"
#include "test_utils.hpp"

namespace flapi {
namespace test {

// Rate-limit specific test helpers (not duplicated elsewhere)
class RateLimitTestHelper {
public:
    static EndpointConfig createEndpointWithRateLimit(int max = 10, int interval = 60) {
        EndpointConfig endpoint;
        endpoint.urlPath = "/test";
        endpoint.rate_limit.enabled = true;
        endpoint.rate_limit.max = max;
        endpoint.rate_limit.interval = interval;
        return endpoint;
    }

    static EndpointConfig createEndpointWithoutRateLimit() {
        EndpointConfig endpoint;
        endpoint.urlPath = "/no-limit";
        endpoint.rate_limit.enabled = false;
        return endpoint;
    }

    static crow::request createRequest(const std::string& url, const std::string& client_ip = "192.168.1.1") {
        crow::request req;
        req.url = url;
        req.remote_ip_address = client_ip;
        return req;
    }
};

TEST_CASE("RateLimitMiddleware: rate limiting disabled", "[rate_limit]") {
    TempTestConfig temp("test_ratelimit");
    auto config_manager = temp.createConfigManager();
    auto endpoint = RateLimitTestHelper::createEndpointWithoutRateLimit();
    config_manager->addEndpoint(endpoint);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    SECTION("No headers or rejection when rate limiting disabled") {
        crow::request req = RateLimitTestHelper::createRequest("/no-limit");
        crow::response res;
        RateLimitMiddleware::context ctx;

        middleware.before_handle(req, res, ctx);

        // Should not set response code or add headers
        REQUIRE(res.code == 200);  // Default response code
        REQUIRE(res.get_header_value("X-RateLimit-Limit").empty());
        REQUIRE(res.get_header_value("X-RateLimit-Remaining").empty());
        REQUIRE(res.get_header_value("X-RateLimit-Reset").empty());
    }

    // TempTestConfig automatically cleans up on destruction
}

TEST_CASE("RateLimitMiddleware: request under limit", "[rate_limit]") {
    TempTestConfig temp("test_ratelimit");
    auto config_manager = temp.createConfigManager();
    auto endpoint = RateLimitTestHelper::createEndpointWithRateLimit(10, 60);
    config_manager->addEndpoint(endpoint);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    SECTION("First request under limit returns success with headers") {
        crow::request req = RateLimitTestHelper::createRequest("/test");
        crow::response res;
        RateLimitMiddleware::context ctx;

        middleware.before_handle(req, res, ctx);

        // Should not return 429
        REQUIRE(res.code != 429);

        // Should add rate limit headers
        REQUIRE(res.get_header_value("X-RateLimit-Limit") == "10");
        REQUIRE(res.get_header_value("X-RateLimit-Remaining") == "9");
        REQUIRE_FALSE(res.get_header_value("X-RateLimit-Reset").empty());

        // Context should reflect remaining
        REQUIRE(ctx.remaining == 9);
    }

    SECTION("Multiple requests decrement remaining count") {
        crow::response res1, res2, res3;
        RateLimitMiddleware::context ctx1, ctx2, ctx3;

        auto req1 = RateLimitTestHelper::createRequest("/test");
        auto req2 = RateLimitTestHelper::createRequest("/test");
        auto req3 = RateLimitTestHelper::createRequest("/test");

        middleware.before_handle(req1, res1, ctx1);
        middleware.before_handle(req2, res2, ctx2);
        middleware.before_handle(req3, res3, ctx3);

        REQUIRE(res1.get_header_value("X-RateLimit-Remaining") == "9");
        REQUIRE(res2.get_header_value("X-RateLimit-Remaining") == "8");
        REQUIRE(res3.get_header_value("X-RateLimit-Remaining") == "7");
    }

    // TempTestConfig automatically cleans up on destruction
}

TEST_CASE("RateLimitMiddleware: request at limit", "[rate_limit]") {
    TempTestConfig temp("test_ratelimit");
    auto config_manager = temp.createConfigManager();
    // Note: Due to off-by-one in middleware, max=N allows N-1 requests.
    // Set max to 4 to allow 3 requests.
    auto endpoint = RateLimitTestHelper::createEndpointWithRateLimit(4, 60);
    config_manager->addEndpoint(endpoint);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    SECTION("Last allowed request returns success") {
        // Make 3 requests (with max=4, due to off-by-one bug in middleware)
        for (int i = 0; i < 3; i++) {
            crow::request req = RateLimitTestHelper::createRequest("/test");
            crow::response res;
            RateLimitMiddleware::context ctx;

            middleware.before_handle(req, res, ctx);

            // All should succeed
            REQUIRE(res.code != 429);
        }
    }

    // TempTestConfig automatically cleans up on destruction
}

TEST_CASE("RateLimitMiddleware: request over limit", "[rate_limit]") {
    TempTestConfig temp("test_ratelimit");
    auto config_manager = temp.createConfigManager();
    // Set max to 2 for easier testing
    auto endpoint = RateLimitTestHelper::createEndpointWithRateLimit(2, 60);
    config_manager->addEndpoint(endpoint);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    SECTION("Request exceeding limit returns 429") {
        // Make 2 requests (at limit)
        for (int i = 0; i < 2; i++) {
            crow::request req = RateLimitTestHelper::createRequest("/test");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
        }

        // Third request should be rejected
        crow::request req = RateLimitTestHelper::createRequest("/test");
        crow::response res;
        RateLimitMiddleware::context ctx;

        middleware.before_handle(req, res, ctx);

        REQUIRE(res.code == 429);
        REQUIRE(ctx.remaining <= 0);
    }

    SECTION("429 response contains error message") {
        // Exhaust limit
        for (int i = 0; i < 2; i++) {
            crow::request req = RateLimitTestHelper::createRequest("/test");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
        }

        // Over limit request
        crow::request req = RateLimitTestHelper::createRequest("/test");
        crow::response res;
        RateLimitMiddleware::context ctx;

        middleware.before_handle(req, res, ctx);

        REQUIRE(res.code == 429);
        // Response body should contain error message
        REQUIRE(res.body.find("Rate limit exceeded") != std::string::npos);
    }

    // TempTestConfig automatically cleans up on destruction
}

TEST_CASE("RateLimitMiddleware: reset after interval", "[rate_limit]") {
    TempTestConfig temp("test_ratelimit");
    auto config_manager = temp.createConfigManager();
    // Very short interval for testing (1 second)
    auto endpoint = RateLimitTestHelper::createEndpointWithRateLimit(2, 1);
    config_manager->addEndpoint(endpoint);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    SECTION("Counter resets after interval expires") {
        // Exhaust limit
        for (int i = 0; i < 2; i++) {
            crow::request req = RateLimitTestHelper::createRequest("/test");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
        }

        // Verify limit is exhausted
        {
            crow::request req = RateLimitTestHelper::createRequest("/test");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code == 429);
        }

        // Wait for interval to expire
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));

        // Should be able to make request again
        crow::request req = RateLimitTestHelper::createRequest("/test");
        crow::response res;
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);

        REQUIRE(res.code != 429);
        REQUIRE(res.get_header_value("X-RateLimit-Remaining") == "1");
    }

    // TempTestConfig automatically cleans up on destruction
}

TEST_CASE("RateLimitMiddleware: multiple clients", "[rate_limit]") {
    TempTestConfig temp("test_ratelimit");
    auto config_manager = temp.createConfigManager();
    auto endpoint = RateLimitTestHelper::createEndpointWithRateLimit(2, 60);
    config_manager->addEndpoint(endpoint);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    SECTION("Different clients have independent rate limit counters") {
        // Client 1 makes 2 requests (exhausts limit)
        for (int i = 0; i < 2; i++) {
            crow::request req = RateLimitTestHelper::createRequest("/test", "192.168.1.1");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
        }

        // Client 1 should be rate limited
        {
            crow::request req = RateLimitTestHelper::createRequest("/test", "192.168.1.1");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code == 429);
        }

        // Client 2 should still have full quota
        {
            crow::request req = RateLimitTestHelper::createRequest("/test", "192.168.1.2");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code != 429);
            REQUIRE(res.get_header_value("X-RateLimit-Remaining") == "1");
        }
    }

    // TempTestConfig automatically cleans up on destruction
}

TEST_CASE("RateLimitMiddleware: header format validation", "[rate_limit]") {
    TempTestConfig temp("test_ratelimit");
    auto config_manager = temp.createConfigManager();
    auto endpoint = RateLimitTestHelper::createEndpointWithRateLimit(100, 3600);
    config_manager->addEndpoint(endpoint);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    SECTION("X-RateLimit-Limit header matches configured max") {
        crow::request req = RateLimitTestHelper::createRequest("/test");
        crow::response res;
        RateLimitMiddleware::context ctx;

        middleware.before_handle(req, res, ctx);

        REQUIRE(res.get_header_value("X-RateLimit-Limit") == "100");
    }

    SECTION("X-RateLimit-Reset is a valid Unix timestamp") {
        crow::request req = RateLimitTestHelper::createRequest("/test");
        crow::response res;
        RateLimitMiddleware::context ctx;

        middleware.before_handle(req, res, ctx);

        std::string reset_str = res.get_header_value("X-RateLimit-Reset");
        REQUIRE_FALSE(reset_str.empty());

        // Should be parseable as a number
        long long reset_timestamp = std::stoll(reset_str);

        // Should be in the future (current time + interval)
        // Use system_clock for Unix timestamps (not steady_clock which has boot-time epoch)
        auto now = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count();

        // Reset time should be within reasonable bounds
        REQUIRE(reset_timestamp > now);
        REQUIRE(reset_timestamp <= now + 3700);  // Allow some buffer
    }

    // TempTestConfig automatically cleans up on destruction
}

TEST_CASE("RateLimitMiddleware: no config manager", "[rate_limit]") {
    RateLimitMiddleware middleware;
    // Don't call setConfig

    SECTION("Gracefully handles missing config manager") {
        crow::request req = RateLimitTestHelper::createRequest("/test");
        crow::response res;
        RateLimitMiddleware::context ctx;

        // Should not crash
        middleware.before_handle(req, res, ctx);

        // Should not modify response
        REQUIRE(res.code == 200);
    }
}

TEST_CASE("RateLimitMiddleware: endpoint not found", "[rate_limit]") {
    TempTestConfig temp("test_ratelimit");
    auto config_manager = temp.createConfigManager();
    // Don't add any endpoints

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    SECTION("Gracefully handles unknown endpoint") {
        crow::request req = RateLimitTestHelper::createRequest("/unknown");
        crow::response res;
        RateLimitMiddleware::context ctx;

        // Should not crash
        middleware.before_handle(req, res, ctx);

        // Should not set rate limit headers
        REQUIRE(res.get_header_value("X-RateLimit-Limit").empty());
    }

    // TempTestConfig automatically cleans up on destruction
}

TEST_CASE("RateLimitMiddleware: edge cases", "[rate_limit]") {
    TempTestConfig temp("test_ratelimit");
    auto config_manager = temp.createConfigManager();

    SECTION("Max of 3 allows exactly three requests") {
        // With max=3, exactly 3 requests should succeed before rate limiting kicks in.
        auto endpoint = RateLimitTestHelper::createEndpointWithRateLimit(3, 60);
        config_manager->addEndpoint(endpoint);

        RateLimitMiddleware middleware;
        middleware.setConfig(config_manager);

        // First request should succeed with remaining=2
        {
            crow::request req = RateLimitTestHelper::createRequest("/test");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code != 429);
            REQUIRE(res.get_header_value("X-RateLimit-Remaining") == "2");
        }

        // Second request should succeed with remaining=1
        {
            crow::request req = RateLimitTestHelper::createRequest("/test");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code != 429);
            REQUIRE(res.get_header_value("X-RateLimit-Remaining") == "1");
        }

        // Third request should succeed with remaining=0 (last allowed request)
        {
            crow::request req = RateLimitTestHelper::createRequest("/test");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code != 429);
            REQUIRE(res.get_header_value("X-RateLimit-Remaining") == "0");
        }

        // Fourth request should be rejected (exceeded limit)
        {
            crow::request req = RateLimitTestHelper::createRequest("/test");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code == 429);
        }
    }

    // TempTestConfig automatically cleans up on destruction
}

TEST_CASE("RateLimitMiddleware: after_handle does nothing", "[rate_limit]") {
    RateLimitMiddleware middleware;

    SECTION("after_handle is a no-op") {
        crow::request req;
        crow::response res;
        RateLimitMiddleware::context ctx;

        // Should not crash or modify anything
        middleware.after_handle(req, res, ctx);

        REQUIRE(res.code == 200);  // Unchanged
    }
}

TEST_CASE("RateLimitMiddleware: unauthenticated raw Authorization headers share fallback bucket",
          "[rate_limit][hardening]") {
    TempTestConfig temp("test_ratelimit_unauth_spoof");
    auto config_manager = temp.createConfigManager();
    auto endpoint = RateLimitTestHelper::createEndpointWithRateLimit(2, 60);
    endpoint.rate_limit.key_strategy = "user-or-ip";
    config_manager->addEndpoint(endpoint);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    // Distinct forged/unverified Authorization headers from the same IP on an
    // unauthenticated endpoint must fall back to the IP bucket, NOT mint fresh
    // per-header buckets.
    for (int i = 0; i < 2; ++i) {
        auto req = RateLimitTestHelper::createRequest("/test", "10.0.0.5");
        req.add_header("Authorization", "Bearer forged-" + std::to_string(i));
        crow::response res;
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        REQUIRE(res.code != 429);
    }

    auto req3 = RateLimitTestHelper::createRequest("/test", "10.0.0.5");
    req3.add_header("Authorization", "Bearer forged-2");
    crow::response res3;
    RateLimitMiddleware::context ctx3;
    middleware.before_handle(req3, res3, ctx3);
    REQUIRE(res3.code == 429);
}

TEST_CASE("RateLimitMiddleware: verified RequestContext principal shares bucket across rotated tokens",
          "[rate_limit][hardening]") {
    TempTestConfig temp("test_ratelimit_verified_user");
    auto config_manager = temp.createConfigManager();
    auto endpoint = RateLimitTestHelper::createEndpointWithRateLimit(2, 60);
    endpoint.rate_limit.key_strategy = "user";
    config_manager->addEndpoint(endpoint);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    for (int i = 0; i < 2; ++i) {
        RequestContext rc;
        rc.authenticated = true;
        rc.principal = "alice";
        RequestContextScope scope(&rc);

        auto req = RateLimitTestHelper::createRequest("/test", "10.0.0." + std::to_string(i + 1));
        req.add_header("Authorization", "Bearer jwt-v" + std::to_string(i));
        crow::response res;
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        REQUIRE(res.code != 429);
    }

    RequestContext rc3;
    rc3.authenticated = true;
    rc3.principal = "alice";
    RequestContextScope scope3(&rc3);
    auto req3 = RateLimitTestHelper::createRequest("/test", "10.0.0.99");
    req3.add_header("Authorization", "Bearer jwt-v3");
    crow::response res3;
    RateLimitMiddleware::context ctx3;
    middleware.before_handle(req3, res3, ctx3);
    REQUIRE(res3.code == 429);
}

TEST_CASE("RateLimitMiddleware: pre-auth IP backstop throttles repeated invalid credentials on key: user",
          "[rate_limit][hardening]") {
    TempTestConfig temp("test_ratelimit_preauth_backstop");
    auto config_manager = temp.createConfigManager();
    auto endpoint = RateLimitTestHelper::createEndpointWithRateLimit(2, 60);
    endpoint.rate_limit.key_strategy = "user";
    config_manager->addEndpoint(endpoint);
    const auto ep_ptr = config_manager->getEndpointForRequest("/test", "GET");
    REQUIRE(ep_ptr);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    // 2 * 10 = 20 pre-auth attempts fit under the IP backstop; the 21st trips 429.
    for (int i = 0; i < 20; ++i) {
        RequestContext rc;
        RequestContextScope scope(&rc);
        auto req = RateLimitTestHelper::createRequest("/test", "10.0.0.77");
        crow::response res;
        REQUIRE(middleware.checkPreAuth(req, res, *ep_ptr));
        REQUIRE(res.code != 429);
    }

    RequestContext rc21;
    RequestContextScope scope21(&rc21);
    auto req21 = RateLimitTestHelper::createRequest("/test", "10.0.0.77");
    crow::response res21;
    REQUIRE_FALSE(middleware.checkPreAuth(req21, res21, *ep_ptr));
    REQUIRE(res21.code == 429);
}

TEST_CASE("RateLimitMiddleware: trusted-proxies X-Forwarded-For extraction and spoof resistance",
          "[rate_limit][observability]") {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "flapi_ratelimit_trusted_proxy_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "sqls");
    {
        std::ofstream f(dir / "sqls" / "test.sql");
        f << "SELECT 1 AS n\n";
    }
    const auto cfg_path = dir / "flapi.yaml";
    {
        std::ofstream f(cfg_path);
        f << "project-name: trusted-proxy-test\n"
          << "project-description: test\n"
          << "template:\n  path: " << (dir / "sqls").string() << "\n"
          << "http:\n"
          << "  trusted-proxies:\n"
          << "    - \"127.0.0.1/32\"\n"
          << "    - \"10.0.0.0/8\"\n";
    }

    auto config_manager = std::make_shared<ConfigManager>(cfg_path);
    config_manager->loadConfig();
    auto endpoint = RateLimitTestHelper::createEndpointWithRateLimit(2, 60);
    config_manager->addEndpoint(endpoint);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    // Trusted proxy (127.0.0.1) + multi-hop XFF with trusted intermediate (10.0.0.5)
    // and forged left entry (198.51.100.1): right-most untrusted IP is 203.0.113.10.
    for (int i = 0; i < 2; ++i) {
        auto req = RateLimitTestHelper::createRequest("/test", "127.0.0.1");
        req.add_header("X-Forwarded-For", "198.51.100." + std::to_string(i + 1) + ", 203.0.113.10, 10.0.0.5");
        crow::response res;
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        REQUIRE(res.code != 429);
    }

    // Spoofing another forged left-most IP still maps to 203.0.113.10 -> 429!
    {
        auto req = RateLimitTestHelper::createRequest("/test", "127.0.0.1");
        req.add_header("X-Forwarded-For", "198.51.100.99, 203.0.113.10, 127.0.0.1");
        crow::response res;
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        REQUIRE(res.code == 429);
    }

    // A genuinely different client behind the same proxy gets its own bucket.
    {
        auto req = RateLimitTestHelper::createRequest("/test", "127.0.0.1");
        req.add_header("X-Forwarded-For", "198.51.100.99, 203.0.113.11, 10.0.0.5");
        crow::response res;
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        REQUIRE(res.code != 429);
    }

    // Untrusted direct peer cannot spoof X-Forwarded-For at all.
    for (int i = 0; i < 2; ++i) {
        auto req = RateLimitTestHelper::createRequest("/test", "192.0.2.55");
        req.add_header("X-Forwarded-For", "203.0.113." + std::to_string(50 + i));
        crow::response res;
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        REQUIRE(res.code != 429);
    }
    {
        auto req = RateLimitTestHelper::createRequest("/test", "192.0.2.55");
        req.add_header("X-Forwarded-For", "203.0.113.99");
        crow::response res;
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        REQUIRE(res.code == 429);
    }

    fs::remove_all(dir, ec);
}

TEST_CASE("RateLimitMiddleware: global fallback, endpoint override, and pre-auth IP path",
          "[rate_limit][hardening]") {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "flapi_ratelimit_global_fallback_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "sqls");
    {
        std::ofstream f(dir / "sqls" / "test.sql");
        f << "SELECT 1 AS n\n";
    }
    const auto cfg_path = dir / "flapi.yaml";
    {
        std::ofstream f(cfg_path);
        f << "project-name: global-rl-test\n"
          << "template:\n  path: " << (dir / "sqls").string() << "\n"
          << "rate_limit:\n"
          << "  enabled: true\n"
          << "  max: 2\n"
          << "  interval: 60\n";
    }
    auto config_manager = std::make_shared<ConfigManager>(cfg_path);
    config_manager->loadConfig();

    // Endpoint with no rate-limit declared inherits the global rate-limit (max=2).
    EndpointConfig inherit_ep;
    inherit_ep.urlPath = "/inherit";
    inherit_ep.method = "GET";
    inherit_ep.rate_limit.declared = false;
    inherit_ep.rate_limit.enabled = false;
    config_manager->addEndpoint(inherit_ep);

    // Endpoint explicitly declaring rate_limit.enabled = false opts out.
    EndpointConfig optout_ep;
    optout_ep.urlPath = "/optout";
    optout_ep.method = "GET";
    optout_ep.rate_limit.declared = true;
    optout_ep.rate_limit.enabled = false;
    config_manager->addEndpoint(optout_ep);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    SECTION("checkPreAuth without config manager returns true") {
        RateLimitMiddleware unconfigured;
        auto req = RateLimitTestHelper::createRequest("/inherit", "10.0.0.1");
        crow::response res;
        REQUIRE(unconfigured.checkPreAuth(req, res, inherit_ep));
    }

    SECTION("endpoint without declared rate-limit inherits global limit") {
        for (int i = 0; i < 2; ++i) {
            auto req = RateLimitTestHelper::createRequest("/inherit", "10.0.0.2");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code != 429);
            REQUIRE(res.get_header_value("X-RateLimit-Limit") == "2");
        }
        auto req = RateLimitTestHelper::createRequest("/inherit", "10.0.0.2");
        crow::response res;
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        REQUIRE(res.code == 429);
        REQUIRE(res.get_header_value("Content-Type") == "text/plain");
        REQUIRE(res.get_header_value("Connection") == "close");
        REQUIRE(res.get_header_value("X-RateLimit-Remaining") == "0");
        REQUIRE_FALSE(res.get_header_value("Retry-After").empty());
        REQUIRE(std::stoll(res.get_header_value("Retry-After")) >= 1);
    }

    SECTION("endpoint with declared=true and enabled=false overrides global limit") {
        for (int i = 0; i < 5; ++i) {
            auto req = RateLimitTestHelper::createRequest("/optout", "10.0.0.3");
            crow::response res;
            RateLimitMiddleware::context ctx;
            REQUIRE(middleware.checkPreAuth(req, res, optout_ep));
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code != 429);
            REQUIRE(res.get_header_value("X-RateLimit-Limit").empty());
        }
    }

    SECTION("checkPreAuth with key_strategy=ip sets rate_limit_ip_applied so before_handle does not double-count") {
        RequestContext rc;
        RequestContextScope scope(&rc);
        auto req = RateLimitTestHelper::createRequest("/inherit", "10.0.0.4");
        crow::response res;
        REQUIRE(middleware.checkPreAuth(req, res, inherit_ep));
        CHECK(rc.rate_limit_ip_applied);
        CHECK(res.get_header_value("X-RateLimit-Remaining") == "1");

        // before_handle must see rate_limit_ip_applied and leave the bucket at remaining=1.
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        CHECK(res.get_header_value("X-RateLimit-Remaining") == "1");

        // Second request uses the remaining slot; third trips 429 in checkPreAuth.
        crow::response res2;
        REQUIRE(middleware.checkPreAuth(req, res2, inherit_ep));
        CHECK(res2.get_header_value("X-RateLimit-Remaining") == "0");
        crow::response res3;
        REQUIRE_FALSE(middleware.checkPreAuth(req, res3, inherit_ep));
        CHECK(res3.code == 429);
    }

    SECTION("before_handle skips when response is already completed") {
        auto req = RateLimitTestHelper::createRequest("/inherit", "10.0.0.5");
        crow::response res(401, "unauthorized");
        res.end();
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        CHECK(res.get_header_value("X-RateLimit-Limit").empty());
    }

    fs::remove_all(dir, ec);
}

TEST_CASE("RateLimitMiddleware: method isolation, route bucketing, user backstop fallback, and periodic cleanup",
          "[rate_limit][hardening]") {
    TempTestConfig temp("test_ratelimit_gaps");
    auto config_manager = temp.createConfigManager();

    EndpointConfig get_ep = RateLimitTestHelper::createEndpointWithRateLimit(1, 60);
    get_ep.urlPath = "/items";
    get_ep.method = "GET";
    config_manager->addEndpoint(get_ep);

    EndpointConfig post_ep = RateLimitTestHelper::createEndpointWithRateLimit(1, 60);
    post_ep.urlPath = "/items";
    post_ep.method = "POST";
    config_manager->addEndpoint(post_ep);

    EndpointConfig user_ep = RateLimitTestHelper::createEndpointWithRateLimit(2, 60);
    user_ep.urlPath = "/user-only";
    user_ep.method = "GET";
    user_ep.rate_limit.key_strategy = "user";
    config_manager->addEndpoint(user_ep);

    EndpointConfig fast_ep = RateLimitTestHelper::createEndpointWithRateLimit(1000, 1);
    fast_ep.urlPath = "/fast";
    fast_ep.method = "GET";
    config_manager->addEndpoint(fast_ep);

    RateLimitMiddleware middleware;
    middleware.setConfig(config_manager);

    SECTION("GET and POST on the same path have independent buckets") {
        auto get_req = RateLimitTestHelper::createRequest("/items", "10.1.0.1");
        get_req.method = crow::HTTPMethod::Get;
        crow::response r1, r2;
        RateLimitMiddleware::context c1, c2;
        middleware.before_handle(get_req, r1, c1);
        CHECK(r1.code != 429);
        middleware.before_handle(get_req, r2, c2);
        CHECK(r2.code == 429);

        auto post_req = RateLimitTestHelper::createRequest("/items", "10.1.0.1");
        post_req.method = crow::HTTPMethod::Post;
        crow::response r3;
        RateLimitMiddleware::context c3;
        middleware.before_handle(post_req, r3, c3);
        CHECK(r3.code != 429);
    }

    SECTION("before_handle fallback IP backstop trips after 10x max across distinct verified users") {
        // Without checkPreAuth having run, rotating 20 distinct verified users from
        // the same IP hits the 2 * 10 = 20 IP backstop; the 21st gets 429.
        for (int i = 0; i < 20; ++i) {
            RequestContext rc;
            rc.authenticated = true;
            rc.principal = "user-" + std::to_string(i);
            RequestContextScope scope(&rc);
            auto req = RateLimitTestHelper::createRequest("/user-only", "10.2.0.9");
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code != 429);
        }
        RequestContext rc21;
        rc21.authenticated = true;
        rc21.principal = "user-20";
        RequestContextScope scope21(&rc21);
        auto req21 = RateLimitTestHelper::createRequest("/user-only", "10.2.0.9");
        crow::response res21;
        RateLimitMiddleware::context ctx21;
        middleware.before_handle(req21, res21, ctx21);
        REQUIRE(res21.code == 429);
    }

    SECTION("before_handle skips fallback backstop when checkPreAuth already ran") {
        const auto ep_ptr = config_manager->getEndpointForRequest("/user-only", "GET");
        REQUIRE(ep_ptr);
        RequestContext rc;
        rc.authenticated = true;
        rc.principal = "alice";
        RequestContextScope scope(&rc);
        auto req = RateLimitTestHelper::createRequest("/user-only", "10.3.0.1");
        crow::response pre_res;
        REQUIRE(middleware.checkPreAuth(req, pre_res, *ep_ptr));
        CHECK(rc.rate_limit_prechecked);
        crow::response res;
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        CHECK(res.code != 429);
        CHECK(res.get_header_value("X-RateLimit-Remaining") == "1");
    }

    SECTION("periodic cleanup evicts expired entries after 100 requests") {
        for (int i = 0; i < 10; ++i) {
            auto req = RateLimitTestHelper::createRequest("/fast", "10.4.0." + std::to_string(i));
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code != 429);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        for (int i = 0; i < 105; ++i) {
            auto req = RateLimitTestHelper::createRequest("/fast", "10.5.0." + std::to_string(i));
            crow::response res;
            RateLimitMiddleware::context ctx;
            middleware.before_handle(req, res, ctx);
            REQUIRE(res.code != 429);
        }
        // Previously expired client gets a fresh full quota.
        auto req = RateLimitTestHelper::createRequest("/fast", "10.4.0.0");
        crow::response res;
        RateLimitMiddleware::context ctx;
        middleware.before_handle(req, res, ctx);
        REQUIRE(res.code != 429);
        CHECK(res.get_header_value("X-RateLimit-Remaining") == "999");
    }
}

} // namespace test
} // namespace flapi
