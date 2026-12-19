#include <catch2/catch_test_macros.hpp>

#include "rate_limit_key_builder.hpp"

namespace flapi {
namespace test {

TEST_CASE("RateLimitKeyBuilder: ip strategy ignores verified principal",
          "[rate_limit][rate_limit_key]") {
    RateLimitKeyBuilder builder;
    const auto a = builder.buildKey(RateLimitKeyStrategy::Ip, "10.0.0.1", "alice", "/items");
    const auto b = builder.buildKey(RateLimitKeyStrategy::Ip, "10.0.0.1", "bob", "/items");
    const auto c = builder.buildKey(RateLimitKeyStrategy::Ip, "10.0.0.2", "alice", "/items");
    REQUIRE(a == b);
    REQUIRE(a != c);
}

TEST_CASE("RateLimitKeyBuilder: user strategy yields distinct keys for different verified principals",
          "[rate_limit][rate_limit_key]") {
    RateLimitKeyBuilder builder;
    const auto alice = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.1", "alice", "/items");
    const auto bob = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.1", "bob", "/items");
    REQUIRE(alice != bob);
}

TEST_CASE("RateLimitKeyBuilder: user strategy ignores the client IP",
          "[rate_limit][rate_limit_key]") {
    RateLimitKeyBuilder builder;
    const auto ip1 = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.1", "alice", "/items");
    const auto ip2 = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.2", "alice", "/items");
    REQUIRE(ip1 == ip2);
}

TEST_CASE("RateLimitKeyBuilder: user strategy with empty principal maps to anonymous bucket",
          "[rate_limit][rate_limit_key]") {
    RateLimitKeyBuilder builder;
    const auto anon1 = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.1", "", "/items");
    const auto anon2 = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.2", "", "/items");
    const auto alice = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.1", "alice", "/items");
    REQUIRE(anon1 == anon2);
    REQUIRE(anon1 != alice);
}

TEST_CASE("RateLimitKeyBuilder: user-or-ip falls back to ip when principal absent",
          "[rate_limit][rate_limit_key]") {
    RateLimitKeyBuilder builder;
    const auto k1 = builder.buildKey(RateLimitKeyStrategy::UserOrIp, "10.0.0.1", "", "/items");
    const auto k2 = builder.buildKey(RateLimitKeyStrategy::UserOrIp, "10.0.0.2", "", "/items");
    REQUIRE(k1 != k2);
}

TEST_CASE("RateLimitKeyBuilder: user-or-ip uses verified principal when present",
          "[rate_limit][rate_limit_key]") {
    RateLimitKeyBuilder builder;
    const auto k1 = builder.buildKey(RateLimitKeyStrategy::UserOrIp, "10.0.0.1", "alice", "/items");
    const auto k2 = builder.buildKey(RateLimitKeyStrategy::UserOrIp, "10.0.0.2", "alice", "/items");
    REQUIRE(k1 == k2);
}

TEST_CASE("RateLimitKeyBuilder: path is part of every key for per-endpoint isolation",
          "[rate_limit][rate_limit_key]") {
    RateLimitKeyBuilder builder;
    const auto p1 = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.1", "alice", "/a");
    const auto p2 = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.1", "alice", "/b");
    REQUIRE(p1 != p2);
}

TEST_CASE("RateLimitKeyBuilder: length prefix avoids separator and literal anonymous collisions",
          "[rate_limit][rate_limit_key]") {
    RateLimitKeyBuilder builder;
    const auto literal_anon = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.1", "anonymous", "/items");
    const auto empty_anon = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.1", "", "/items");
    REQUIRE(literal_anon != empty_anon);

    const auto pipe_split = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.1", "a|b", "/c");
    const auto simple_split = builder.buildKey(RateLimitKeyStrategy::User, "10.0.0.1", "a", "/b|/c");
    REQUIRE(pipe_split != simple_split);
}

} // namespace test
} // namespace flapi
