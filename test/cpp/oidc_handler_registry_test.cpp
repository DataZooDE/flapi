#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <barrier>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "oidc_handler_registry.hpp"

using namespace flapi;

// The first requests for an issuer arrive on several Crow worker threads at
// once. AuthMiddleware (REST) and MCPAuthHandler (MCP) got-or-created the
// issuer's OIDCAuthHandler in an unordered_map without a lock, so concurrent
// first requests built several handlers - each running its own discovery -
// and inserted into the map concurrently (undefined behaviour). Main CI run
// 48234188128 saw it as two discovery fetches for 16 concurrent first
// requests (test_oidc_jwks_shared_kid.py).
//
// These tests release N threads through a barrier straight into
// getOrCreate() and require one handler instance per issuer key. Nothing here
// does network I/O: creating a handler does none, discovery happens later in
// the handler under its own lock.
namespace {

constexpr int kThreads = 32;
constexpr int kRounds = 200;

OIDCConfig configFor(const std::string& issuer, const std::string& client_id = "flapi") {
    OIDCConfig cfg;
    cfg.issuer_url = issuer;
    cfg.client_id = client_id;
    cfg.allowed_audiences = {"flapi"};
    return cfg;
}

// Runs `kThreads` threads that wait on one barrier, then call getOrCreate for
// configs[i % configs.size()]. Returns the handler each thread got.
std::vector<std::shared_ptr<OIDCAuthHandler>> raceGetOrCreate(
        OIDCHandlerRegistry& registry, const std::vector<OIDCConfig>& configs) {
    std::vector<std::shared_ptr<OIDCAuthHandler>> got(kThreads);
    std::barrier start(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            start.arrive_and_wait();
            got[i] = registry.getOrCreate(configs[i % configs.size()]);
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    return got;
}

}  // namespace

TEST_CASE("concurrent first requests for one issuer share one OIDC handler",
          "[oidc][concurrency]") {
    const std::vector<OIDCConfig> configs = {configFor("https://issuer.example.com")};
    int rounds_with_duplicates = 0;
    for (int round = 0; round < kRounds; ++round) {
        OIDCHandlerRegistry registry;  // fresh: every round is a first request
        const auto got = raceGetOrCreate(registry, configs);
        const std::set<OIDCAuthHandler*> distinct = [&] {
            std::set<OIDCAuthHandler*> s;
            for (const auto& h : got) s.insert(h.get());
            return s;
        }();
        if (distinct.size() != 1 || registry.size() != 1) {
            ++rounds_with_duplicates;
        }
    }
    INFO(rounds_with_duplicates << " of " << kRounds
         << " rounds created more than one handler for one issuer");
    REQUIRE(rounds_with_duplicates == 0);
}

TEST_CASE("concurrent first requests for several issuers get one handler each",
          "[oidc][concurrency]") {
    const std::vector<OIDCConfig> configs = {
        configFor("https://a.example.com"),
        configFor("https://b.example.com"),
        configFor("https://a.example.com", "other-client"),  // same issuer, other client
        configFor("https://c.example.com"),
    };
    int bad_rounds = 0;
    for (int round = 0; round < kRounds; ++round) {
        OIDCHandlerRegistry registry;
        const auto got = raceGetOrCreate(registry, configs);
        bool ok = registry.size() == configs.size();
        for (std::size_t i = 0; i < got.size(); ++i) {
            // Every thread for the same config got the same instance...
            ok = ok && got[i] && got[i] == got[i % configs.size()];
            // ...and different configs got different instances.
            for (std::size_t j = 0; j < configs.size(); ++j) {
                if (j != i % configs.size()) {
                    ok = ok && got[i] != got[j];
                }
            }
        }
        if (!ok) {
            ++bad_rounds;
        }
    }
    INFO(bad_rounds << " of " << kRounds << " rounds did not get exactly one handler per issuer");
    REQUIRE(bad_rounds == 0);
}

TEST_CASE("a later request for an issuer gets the handler the first one created",
          "[oidc]") {
    OIDCHandlerRegistry registry;
    const auto first = registry.getOrCreate(configFor("https://issuer.example.com"));
    const auto again = registry.getOrCreate(configFor("https://issuer.example.com"));
    const auto other = registry.getOrCreate(configFor("https://other.example.com"));
    REQUIRE(first);
    REQUIRE(first == again);
    REQUIRE(first != other);
    REQUIRE(registry.size() == 2);
}

// #293: the registry was keyed by issuer_url:client_id only. Two endpoints
// with the same issuer and client but different validation settings shared
// whichever handler was created first, so endpoint B validated with endpoint
// A's allowed audiences (a token minted for A was accepted by B) and A's role
// claim path, depending on which endpoint saw the first request.
namespace {

OIDCConfig endpointA() {
    OIDCConfig cfg = configFor("https://issuer.example.com");
    cfg.allowed_audiences = {"aud-a"};
    cfg.role_claim_path = "realm_access.roles";
    return cfg;
}

OIDCConfig endpointB() {
    OIDCConfig cfg = configFor("https://issuer.example.com");
    cfg.allowed_audiences = {"aud-b"};
    cfg.role_claim_path = "resource_access.flapi.roles";
    return cfg;
}

OIDCTokenClaims claimsFor(const std::string& audience) {
    OIDCTokenClaims claims;
    claims.audience = {audience};
    return claims;
}

}  // namespace

TEST_CASE("endpoints sharing issuer and client each validate with their own settings",
          "[oidc][293]") {
    const bool a_first = GENERATE(true, false);
    INFO((a_first ? "endpoint A first" : "endpoint B first"));
    OIDCHandlerRegistry registry;
    std::shared_ptr<OIDCAuthHandler> a;
    std::shared_ptr<OIDCAuthHandler> b;
    if (a_first) {
        a = registry.getOrCreate(endpointA());
        b = registry.getOrCreate(endpointB());
    } else {
        b = registry.getOrCreate(endpointB());
        a = registry.getOrCreate(endpointA());
    }
    REQUIRE(a);
    REQUIRE(b);
    CHECK(a != b);

    // Audience: a token for A is accepted by A only, a token for B by B only.
    CHECK(a->validateAudience(claimsFor("aud-a")));
    CHECK_FALSE(a->validateAudience(claimsFor("aud-b")));
    CHECK(b->validateAudience(claimsFor("aud-b")));
    CHECK_FALSE(b->validateAudience(claimsFor("aud-a")));

    // Role claim path.
    CHECK(a->config().role_claim_path == "realm_access.roles");
    CHECK(b->config().role_claim_path == "resource_access.flapi.roles");

    // The same settings again get the same handler.
    CHECK(registry.getOrCreate(endpointA()) == a);
    CHECK(registry.getOrCreate(endpointB()) == b);
    CHECK(registry.size() == 2);
}

TEST_CASE("the registry key covers every validation setting", "[oidc][293]") {
    const OIDCConfig base = configFor("https://issuer.example.com");
    const std::string base_key = OIDCHandlerRegistry::KeyFor(base);

    struct Variant {
        const char* field;
        void (*change)(OIDCConfig&);
    };
    const Variant variants[] = {
        {"issuer_url", [](OIDCConfig& c) { c.issuer_url = "https://other.example.com"; }},
        {"client_id", [](OIDCConfig& c) { c.client_id = "other"; }},
        {"client_secret", [](OIDCConfig& c) { c.client_secret = "s3cret"; }},
        {"allowed_audiences", [](OIDCConfig& c) { c.allowed_audiences = {"other"}; }},
        {"allowed_audiences (added)", [](OIDCConfig& c) { c.allowed_audiences.push_back("more"); }},
        {"allowed_audiences (none)", [](OIDCConfig& c) { c.allowed_audiences.clear(); }},
        {"verify_expiration", [](OIDCConfig& c) { c.verify_expiration = false; }},
        {"clock_skew_seconds", [](OIDCConfig& c) { c.clock_skew_seconds = 0; }},
        {"username_claim", [](OIDCConfig& c) { c.username_claim = "preferred_username"; }},
        {"email_claim", [](OIDCConfig& c) { c.email_claim = "mail"; }},
        {"roles_claim", [](OIDCConfig& c) { c.roles_claim = "permissions"; }},
        {"groups_claim", [](OIDCConfig& c) { c.groups_claim = "teams"; }},
        {"role_claim_path", [](OIDCConfig& c) { c.role_claim_path = "realm_access.roles"; }},
        {"enable_client_credentials", [](OIDCConfig& c) { c.enable_client_credentials = true; }},
        {"enable_refresh_tokens", [](OIDCConfig& c) { c.enable_refresh_tokens = true; }},
        {"scopes", [](OIDCConfig& c) { c.scopes = {"openid"}; }},
        {"jwks_cache_hours", [](OIDCConfig& c) { c.jwks_cache_hours = 1; }},
    };
    for (const auto& v : variants) {
        OIDCConfig changed = base;
        v.change(changed);
        INFO("changing " << v.field);
        CHECK(OIDCHandlerRegistry::KeyFor(changed) != base_key);
    }

    // Equal settings, equal key.
    CHECK(OIDCHandlerRegistry::KeyFor(configFor("https://issuer.example.com")) == base_key);
}

TEST_CASE("the registry key cannot be forged by moving a separator between fields",
          "[oidc][293]") {
    // issuer + ":" + client made "https://a.example.com:x" with client "y" and
    // "https://a.example.com" with client "x:y" the same key.
    CHECK(OIDCHandlerRegistry::KeyFor(configFor("https://a.example.com:x", "y")) !=
          OIDCHandlerRegistry::KeyFor(configFor("https://a.example.com", "x:y")));

    OIDCConfig one = configFor("https://a.example.com");
    one.allowed_audiences = {"a,b"};
    OIDCConfig two = configFor("https://a.example.com");
    two.allowed_audiences = {"a", "b"};
    CHECK(OIDCHandlerRegistry::KeyFor(one) != OIDCHandlerRegistry::KeyFor(two));

    OIDCConfig three = configFor("https://a.example.com");
    three.username_claim = "x";
    three.email_claim = "";
    OIDCConfig four = configFor("https://a.example.com");
    four.username_claim = "";
    four.email_claim = "x";
    CHECK(OIDCHandlerRegistry::KeyFor(three) != OIDCHandlerRegistry::KeyFor(four));
}

TEST_CASE("handlers for one issuer share its discovery and JWKS cache", "[oidc][293]") {
    OIDCHandlerRegistry registry;
    registry.getOrCreate(endpointA());
    registry.getOrCreate(endpointB());
    CHECK(registry.size() == 2);
    CHECK(registry.issuerCount() == 1);  // the issuer is discovered once

    registry.getOrCreate(configFor("https://other.example.com"));
    CHECK(registry.issuerCount() == 2);

    // The JWKS lifetime is a property of the cache, so it gets its own.
    OIDCConfig short_lived = endpointA();
    short_lived.jwks_cache_hours = 1;
    registry.getOrCreate(short_lived);
    CHECK(registry.size() == 4);
    CHECK(registry.issuerCount() == 3);
}

TEST_CASE("concurrent first requests for several settings of one issuer",
          "[oidc][293][concurrency]") {
    std::vector<OIDCConfig> configs = {endpointA(), endpointB()};
    OIDCConfig c = endpointA();
    c.clock_skew_seconds = 0;
    configs.push_back(c);
    int bad_rounds = 0;
    for (int round = 0; round < kRounds; ++round) {
        OIDCHandlerRegistry registry;
        const auto got = raceGetOrCreate(registry, configs);
        bool ok = registry.size() == configs.size() && registry.issuerCount() == 1;
        for (std::size_t i = 0; i < got.size(); ++i) {
            ok = ok && got[i] == got[i % configs.size()];
            ok = ok && got[i]->config().clock_skew_seconds ==
                           configs[i % configs.size()].clock_skew_seconds;
            ok = ok && got[i]->config().allowed_audiences ==
                           configs[i % configs.size()].allowed_audiences;
        }
        if (!ok) {
            ++bad_rounds;
        }
    }
    INFO(bad_rounds << " of " << kRounds << " rounds");
    REQUIRE(bad_rounds == 0);
}
