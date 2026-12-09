#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "config_manager.hpp"
#include "oidc_auth_handler.hpp"

namespace flapi {

/**
 * One OIDCAuthHandler per issuer and client id, shared by every request.
 *
 * AuthMiddleware (REST) and MCPAuthHandler (MCP) each own one. Request
 * threads call getOrCreate() concurrently, so the first requests for an
 * issuer race to create its handler: the map is guarded by one mutex and the
 * handler is created under it, so every thread gets the same instance and
 * the issuer is discovered once. Creating a handler does no network I/O;
 * discovery runs later in the handler under its own lock, so a slow issuer
 * never blocks requests for another one here.
 */
class OIDCHandlerRegistry {
public:
    /// The handler for `config` (provider presets applied), created on first use.
    std::shared_ptr<OIDCAuthHandler> getOrCreate(const OIDCConfig& config);

    /// The map key `config` is stored under (call with provider presets applied).
    static std::string KeyFor(const OIDCConfig& config);

    /// Number of handlers created so far.
    std::size_t size() const;

private:
    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<OIDCAuthHandler>> handlers_;
};

}  // namespace flapi
