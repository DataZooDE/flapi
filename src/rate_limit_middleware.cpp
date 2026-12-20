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

const RateLimitConfig& RateLimitMiddleware::resolveLimitConfig(const EndpointConfig& endpoint) const {
    // Per-endpoint `rate-limit:` wins; the global `rate_limit:` block applies
    // to endpoints that declare none.
    const bool endpoint_owns_the_decision =
        endpoint.rate_limit.declared || endpoint.rate_limit.enabled;
    return endpoint_owns_the_decision
               ? endpoint.rate_limit
               : config_manager->getRateLimitConfig();
}

void RateLimitMiddleware::finishRateLimitResponse(crow::response& res,
                                                  const RateLimitConfig& limit,
                                                  const context& ctx) {
    auto now_steady = std::chrono::steady_clock::now();
    auto now_system = std::chrono::system_clock::now();
    auto duration_until_reset = ctx.reset_time - now_steady;
    auto reset_system = now_system + duration_until_reset;
    int64_t reset_seconds = std::chrono::duration_cast<std::chrono::seconds>(
        reset_system.time_since_epoch()).count();

    res.add_header("X-RateLimit-Limit", std::to_string(limit.max));
    res.add_header("X-RateLimit-Remaining", std::to_string(std::max(0, ctx.remaining)));
    res.add_header("X-RateLimit-Reset", std::to_string(reset_seconds));

    if (ctx.remaining < 0) {
        int64_t retry_after = std::chrono::duration_cast<std::chrono::seconds>(
            duration_until_reset).count();

        res.code = 429;
        res.set_header("Content-Type", "text/plain");
        res.set_header("Retry-After", std::to_string(std::max(int64_t(1), retry_after)));
        res.set_header("Connection", "close");
        res.body = "Rate limit exceeded. Try again later.";

        // end() is what stops the request: Crow's middleware chain short-circuits
        // on res.is_completed() (crow/middleware.h:151).
        res.end();
    }
}

bool RateLimitMiddleware::checkPreAuth(const crow::request& req,
                                       crow::response& res,
                                       const EndpointConfig& endpoint) {
    if (!config_manager) {
        return true;
    }
    const RateLimitConfig& limit = resolveLimitConfig(endpoint);
    if (!limit.enabled) {
        return true;
    }

    auto* rc_pre = RequestContextScope::current();
    const std::string client_ip =
        (rc_pre != nullptr && !rc_pre->client_ip.empty())
            ? rc_pre->client_ip
            : config_manager->resolveClientIp(req);
    const std::string route = endpoint.urlPath.empty() ? req.url : endpoint.urlPath;
    const auto strategy = RateLimitKeyStrategyUtils::parse(limit.key_strategy);

    context pre_ctx;
    if (strategy == RateLimitKeyStrategy::Ip) {
        RateLimitKeyBuilder key_builder;
        const std::string rate_key =
            key_builder.buildKey(strategy, client_ip, "", route + "|" + endpoint.method);
        {
            std::lock_guard<std::mutex> lock(mutex);
            updateRateLimit(rate_key, limit.max, limit.interval, pre_ctx);
        }
        if (auto* rc = RequestContextScope::current()) {
            rc->rate_limit_ip_applied = true;
        }
        finishRateLimitResponse(res, limit, pre_ctx);
        return pre_ctx.remaining >= 0;
    }

    // For `user` / `user-or-ip`, count the IP backstop BEFORE AuthMiddleware checks
    // credentials so rotating invalid credentials gets 429 once the ceiling trips
    // rather than bypassing the limiter via early 401 short-circuit.
    {
        std::lock_guard<std::mutex> lock(mutex);
        updateRateLimit("ip-backstop|" + client_ip + "|" + route + "|" + endpoint.method,
                        limit.max * kIpBackstopFactor, limit.interval, pre_ctx);
    }
    if (auto* rc = RequestContextScope::current()) {
        rc->rate_limit_prechecked = true;
    }
    if (pre_ctx.remaining < 0) {
        pre_ctx.remaining = -1;
        finishRateLimitResponse(res, limit, pre_ctx);
        return false;
    }
    return true;
}

void RateLimitMiddleware::before_handle(crow::request& req, crow::response& res, context& ctx) {
    if (!config_manager) return;

    // AuthMiddleware runs before RateLimitMiddleware in FlapiApp; skip if already rejected/completed.
    if (res.is_completed()) return;

    auto* rc = RequestContextScope::current();
    if (rc != nullptr && rc->rate_limit_ip_applied) {
        return;
    }

    // By path AND method, as auth and request handling do: looking up by path alone made
    // `GET /items` (no limit) decide for `POST /items` (limited) - a bypass (#198).
    const auto endpoint = config_manager->getEndpointForRequest(
        req.url, crow::method_name(req.method));
    if (!endpoint) {
        return;
    }

    const RateLimitConfig& limit = resolveLimitConfig(*endpoint);
    if (!limit.enabled) {
        return;
    }

    // Key `user` and `user-or-ip` ONLY by verified authenticated principal (#281),
    // never by raw unverified Authorization headers.
    std::string client_ip =
        (rc != nullptr && !rc->client_ip.empty())
            ? rc->client_ip
            : config_manager->resolveClientIp(req);
    std::string verified_principal;
    if (rc != nullptr && rc->authenticated) {
        verified_principal = rc->principal;
    }
    const auto strategy = RateLimitKeyStrategyUtils::parse(limit.key_strategy);
    RateLimitKeyBuilder key_builder;
    // The ROUTE, not the literal request path: `/items/:id` is one bucket, not one per id.
    const std::string route = endpoint->urlPath.empty() ? req.url : endpoint->urlPath;
    std::string rate_key = key_builder.buildKey(strategy, client_ip, verified_principal, route + "|" + endpoint->method);

    {
        std::lock_guard<std::mutex> lock(mutex);
        updateRateLimit(rate_key, limit.max, limit.interval, ctx);
        if (strategy != RateLimitKeyStrategy::Ip &&
            (rc == nullptr || !rc->rate_limit_prechecked)) {
            // IP backstop fallback for endpoints without auth (where AuthMiddleware did not run
            // checkPreAuth) and standalone RateLimitMiddleware unit tests.
            context backstop;
            updateRateLimit("ip-backstop|" + client_ip + "|" + route + "|" + endpoint->method,
                            limit.max * kIpBackstopFactor, limit.interval, backstop);
            if (backstop.remaining < 0 && ctx.remaining >= 0) {
                ctx = backstop;
                ctx.remaining = -1;
            }
        }
    }

    finishRateLimitResponse(res, limit, ctx);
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
