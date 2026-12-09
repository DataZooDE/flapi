#include <catch2/catch_test_macros.hpp>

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
