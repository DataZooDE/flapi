#include "include/oidc_handler_registry.hpp"

#include <crow/logging.h>

#include "include/oidc_provider_presets.hpp"

namespace flapi {

namespace {

OIDCConfig WithPreset(const OIDCConfig& oidc_config) {
    OIDCConfig config = oidc_config;
    if (!config.provider_type.empty() && config.provider_type != "generic") {
        if (OIDCProviderPresets::applyPreset(config)) {
            CROW_LOG_DEBUG << "Applied OIDC preset for provider: " << config.provider_type;
        }
    }
    return config;
}

OIDCAuthHandler::Config HandlerConfig(const OIDCConfig& config) {
    OIDCAuthHandler::Config handler_config;
    handler_config.issuer_url = config.issuer_url;
    handler_config.client_id = config.client_id;
    handler_config.client_secret = config.client_secret;
    handler_config.allowed_audiences = config.allowed_audiences;
    handler_config.verify_expiration = config.verify_expiration;
    handler_config.clock_skew_seconds = config.clock_skew_seconds;
    handler_config.username_claim = config.username_claim;
    handler_config.email_claim = config.email_claim;
    handler_config.roles_claim = config.roles_claim;
    handler_config.groups_claim = config.groups_claim;
    handler_config.role_claim_path = config.role_claim_path;
    handler_config.enable_client_credentials = config.enable_client_credentials;
    handler_config.enable_refresh_tokens = config.enable_refresh_tokens;
    handler_config.scopes = config.scopes;
    handler_config.jwks_cache_hours = config.jwks_cache_hours;
    return handler_config;
}

}  // namespace

std::shared_ptr<OIDCAuthHandler> OIDCHandlerRegistry::getOrCreate(const OIDCConfig& oidc_config) {
    const OIDCConfig config = WithPreset(oidc_config);

    const std::string validation_error = OIDCProviderPresets::validateProviderConfig(config);
    if (!validation_error.empty()) {
        // The handler fails during token validation with a clearer error.
        CROW_LOG_ERROR << "OIDC configuration error: " << validation_error;
    }

    const std::string key = KeyFor(config);

    // Find-or-create under one lock: unlocked, concurrent first requests each
    // built a handler (each running its own discovery) and inserted into the
    // map at once (#289 follow-up). Construction is cheap and does no I/O.
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = handlers_.find(key);
    if (it != handlers_.end()) {
        return it->second;
    }
    auto handler = std::make_shared<OIDCAuthHandler>(HandlerConfig(config));
    handlers_[key] = handler;
    return handler;
}

std::string OIDCHandlerRegistry::KeyFor(const OIDCConfig& config) {
    return config.issuer_url + ":" + config.client_id;
}

std::size_t OIDCHandlerRegistry::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return handlers_.size();
}

}  // namespace flapi
