#include "rate_limit_middleware.hpp"

#include <algorithm>

#include "rate_limit_key_builder.hpp"
#include "request_context.hpp"

namespace flapi {

namespace {
// Per-IP ceiling for `key: user|user-or-ip` endpoints, as a multiple of the per-user limit.
constexpr int kIpBackstopFactor = 10;
}  // namespace

void RateLimitMiddleware::setConfig(std::shared_ptr<ConfigManager> config_manager) {
    this->config_manager = config_manager;
}

void RateLimitMiddleware::before_handle(crow::request& req, crow::response& res, context& ctx) {
    if (!config_manager) return;

    // AuthMiddleware runs before RateLimitMiddleware in FlapiApp; skip if already rejected/completed.
    if (res.is_completed()) return;

    // By path AND method, as auth and request handling do: looking up by path alone made
    // `GET /items` (no limit) decide for `POST /items` (limited) - a bypass (#198).
    const auto endpoint = config_manager->getEndpointForRequest(
        req.url, crow::method_name(req.method));
    if (!endpoint) {
        return;
    }

    // Per-endpoint `rate-limit:` wins; the global `rate_limit:` block applies
    // to endpoints that declare none.
    //
    // The global block used to apply to NOTHING. It was parsed into
    // ConfigManager::rate_limit_config and read by no one, while
    // docs/CONFIG_REFERENCE documented four keys under it and described them
    // as enabling rate limiting "globally". An operator who configured
    // deployment-wide limiting got none, with no warning - measured: a global
    // limit of 2 let requests 3 and 4 straight through with no 429 at all
    // (#127).
    // An endpoint that DECLARED a rate-limit block owns the decision, including
    // `enabled: false` - that is an opt-out, and inheriting the global limit
    // there would do the opposite of what the config says. The global block
    // applies only to endpoints that never mentioned it.
    // `enabled` implies ownership even without `declared`, so a RateLimitConfig
    // built in code - as the unit tests and any future caller do - behaves
    // correctly without having to know about the flag. Relying on `declared`
    // alone would make this a two-field invariant that is silently wrong when
    // only one is set.
    const bool endpoint_owns_the_decision =
        endpoint->rate_limit.declared || endpoint->rate_limit.enabled;
    const RateLimitConfig& limit = endpoint_owns_the_decision
                                       ? endpoint->rate_limit
                                       : config_manager->getRateLimitConfig();
    if (!limit.enabled) {
        return;
    }

    // Key `user` and `user-or-ip` ONLY by verified authenticated principal (#281),
    // never by raw unverified Authorization headers.
    std::string client_ip = req.remote_ip_address;
    std::string verified_principal;
    if (const auto* rc = RequestContextScope::current(); rc != nullptr && rc->authenticated) {
        verified_principal = rc->principal;
    }
    const auto strategy = RateLimitKeyStrategyUtils::parse(limit.key_strategy);
    RateLimitKeyBuilder key_builder;
    // The ROUTE, not the literal request path: `/items/:id` is one bucket, not one per id.
    const std::string route = endpoint->urlPath.empty() ? req.url : endpoint->urlPath;
    std::string rate_key = key_builder.buildKey(strategy, client_ip, verified_principal, route + "|" + endpoint->method);

    bool backstop_exceeded = false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        updateRateLimit(rate_key, limit.max, limit.interval, ctx);
        if (strategy != RateLimitKeyStrategy::Ip) {
            // The per-user bucket is keyed on the Authorization header BEFORE it is verified,
            // so a caller rotating invalid tokens got a fresh bucket every request. Backstop:
            // every request also counts against its client IP, with a ceiling well above a
            // legitimate user's limit (many users can share one NAT address).
            context backstop;
            updateRateLimit("ip-backstop|" + client_ip + "|" + route + "|" + endpoint->method,
                            limit.max * kIpBackstopFactor, limit.interval, backstop);
            backstop_exceeded = backstop.remaining < 0;
            if (backstop_exceeded && ctx.remaining >= 0) {
                // Report the backstop's window, not the (fresh) bucket that was rotated into.
                ctx = backstop;
                ctx.remaining = -1;
            }
        }
    }

    // Convert steady_clock to system_clock for proper Unix timestamp
    auto now_steady = std::chrono::steady_clock::now();
    auto now_system = std::chrono::system_clock::now();
    auto duration_until_reset = ctx.reset_time - now_steady;
    auto reset_system = now_system + duration_until_reset;
    int64_t reset_seconds = std::chrono::duration_cast<std::chrono::seconds>(
        reset_system.time_since_epoch()).count();

    // Always add rate limit headers (even on 429 - per RFC 6585)
    res.add_header("X-RateLimit-Limit", std::to_string(limit.max));
    res.add_header("X-RateLimit-Remaining", std::to_string(std::max(0, ctx.remaining)));
    res.add_header("X-RateLimit-Reset", std::to_string(reset_seconds));

    // FIX #1: Check if exceeded (remaining went negative after decrement)
    if (ctx.remaining < 0) {
        int64_t retry_after = std::chrono::duration_cast<std::chrono::seconds>(
            duration_until_reset).count();

        res.code = 429;
        res.set_header("Content-Type", "text/plain");
        res.set_header("Retry-After", std::to_string(std::max(int64_t(1), retry_after)));
        res.set_header("Connection", "close");
        res.body = "Rate limit exceeded. Try again later.";

        // end() is what stops the request, and it is not optional. Crow's
        // middleware chain short-circuits on res.is_completed()
        // (crow/middleware.h:151), and only end() sets that flag. Without it
        // the previous code set a 429 and then let the request continue: auth
        // ran, the SQL executed, and the result set was APPENDED to the 429
        // body. Measured on a 2-request limit:
        //
        //   request 3: 429
        //   Rate limit exceeded. Try again later.{"data":[{"marker":"leaked-row"}]}
        //
        // So the limiter relabelled the response while doing all the work it
        // was meant to prevent - no protection against load, and it handed
        // back the very data it had just refused.
        res.end();
        return;
    }
}

void RateLimitMiddleware::after_handle(crow::request& req, crow::response& res, context& ctx) {
    // No action needed after handling the request
}

void RateLimitMiddleware::updateRateLimit(const std::string& rate_key, int max, int interval, context& ctx) {
    auto now = std::chrono::steady_clock::now();
    auto& client_ctx = client_contexts[rate_key];

    // Reset window if expired
    if (now >= client_ctx.reset_time) {
        client_ctx.remaining = max;
        client_ctx.reset_time = now + std::chrono::seconds(interval);
    }

    // Decrement (can go negative to indicate exceeded)
    client_ctx.remaining--;
    ctx = client_ctx;

    // FIX #6: Periodic cleanup of expired entries
    cleanupExpiredEntries(now);
}

void RateLimitMiddleware::cleanupExpiredEntries(std::chrono::steady_clock::time_point now) {
    // Only cleanup every ~100 requests to avoid overhead
    static int counter = 0;
    if (++counter < 100) return;
    counter = 0;

    for (auto it = client_contexts.begin(); it != client_contexts.end(); ) {
        if (now >= it->second.reset_time) {
            it = client_contexts.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace flapi
