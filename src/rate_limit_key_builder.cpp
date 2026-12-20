#include "rate_limit_key_builder.hpp"

namespace flapi {

namespace {

constexpr const char* kAnonymousBucket = "user:anonymous";

std::string principalForUserStrategy(const std::string& verified_principal) {
    if (verified_principal.empty()) {
        return std::string(kAnonymousBucket);
    }
    // Length-prefixed so arbitrary principal characters (such as '|') cannot collide across buckets.
    return "user:" + std::to_string(verified_principal.size()) + ":" + verified_principal;
}

std::string ipBucket(const std::string& client_ip) {
    return "ip:" + client_ip;
}

} // namespace

RateLimitKeyStrategy RateLimitKeyStrategyUtils::parse(const std::string& value) {
    if (value == "user") {
        return RateLimitKeyStrategy::User;
    }
    if (value == "user-or-ip") {
        return RateLimitKeyStrategy::UserOrIp;
    }
    // `ip`, empty, or unknown — preserve historical behaviour.
    return RateLimitKeyStrategy::Ip;
}

std::string RateLimitKeyStrategyUtils::toString(RateLimitKeyStrategy strategy) {
    switch (strategy) {
        case RateLimitKeyStrategy::Ip:        return "ip";
        case RateLimitKeyStrategy::User:      return "user";
        case RateLimitKeyStrategy::UserOrIp:  return "user-or-ip";
    }
    return "ip";
}

std::string RateLimitKeyBuilder::buildKey(RateLimitKeyStrategy strategy,
                                          const std::string& client_ip,
                                          const std::string& verified_principal,
                                          const std::string& path) const {
    std::string bucket;
    switch (strategy) {
        case RateLimitKeyStrategy::Ip:
            bucket = ipBucket(client_ip);
            break;
        case RateLimitKeyStrategy::User:
            bucket = principalForUserStrategy(verified_principal);
            break;
        case RateLimitKeyStrategy::UserOrIp:
            bucket = verified_principal.empty()
                         ? ipBucket(client_ip)
                         : principalForUserStrategy(verified_principal);
            break;
    }
    return bucket + "|" + path;
}

} // namespace flapi
