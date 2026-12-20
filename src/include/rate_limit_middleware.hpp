#pragma once

#include <crow.h>
#include "config_manager.hpp"

namespace flapi {

class RateLimitMiddleware {
public:
    struct context {
        int remaining = 0;  // Default to 0
        std::chrono::steady_clock::time_point reset_time;
    };

    void setConfig(std::shared_ptr<ConfigManager> config_manager);

    // Pre-authentication IP check invoked by AuthMiddleware so rotating bad
    // credentials on `key: user` / `user-or-ip` endpoints still trips the per-IP
    // backstop and returns 429 instead of bypassing via 401. Returns false when
    // the request was answered with 429.
    bool checkPreAuth(const crow::request& req,
                      crow::response& res,
                      const EndpointConfig& endpoint);

    void before_handle(crow::request& req, crow::response& res, context& ctx);
    void after_handle(crow::request& req, crow::response& res, context& ctx);

private:
    std::shared_ptr<ConfigManager> config_manager;
    std::unordered_map<std::string, context> client_contexts;
    std::mutex mutex;

    const RateLimitConfig& resolveLimitConfig(const EndpointConfig& endpoint) const;
    void finishRateLimitResponse(crow::response& res, const RateLimitConfig& limit, const context& ctx);
    void updateRateLimit(const std::string& rate_key, int max, int interval, context& ctx);
    void cleanupExpiredEntries(std::chrono::steady_clock::time_point now);
};

} // namespace flapi