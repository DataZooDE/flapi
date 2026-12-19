#pragma once

#include <string>

namespace flapi {

// How the rate-limit middleware groups requests into buckets.
// `Ip` is the historic default (per-client-ip + per-path).
// `User` keys on the verified authenticated principal (empty -> shared
// anonymous bucket) regardless of IP.
// `UserOrIp` uses the verified principal when authenticated and falls back
// to the client IP otherwise.
enum class RateLimitKeyStrategy {
    Ip,
    User,
    UserOrIp,
};

class RateLimitKeyStrategyUtils {
public:
    // Parse a config string into the enum. Unknown / empty values fall
    // back to `Ip` so existing configs keep working unchanged.
    static RateLimitKeyStrategy parse(const std::string& value);
    static std::string toString(RateLimitKeyStrategy strategy);
};

// Pure helper: build the bucket key used by RateLimitMiddleware.
// Always includes the route so two endpoints stay in separate buckets for the same caller.
class RateLimitKeyBuilder {
public:
    std::string buildKey(RateLimitKeyStrategy strategy,
                         const std::string& client_ip,
                         const std::string& verified_principal,
                         const std::string& path) const;
};

} // namespace flapi
