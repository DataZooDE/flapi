#include "include/oidc_handler_registry.hpp"

#include <algorithm>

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
    handler_config.jwks_cooldown_seconds = config.jwks_cooldown_seconds;
    return handler_config;
}

// Length-prefixed, so no value can move a field boundary: with
// issuer + ":" + client, issuer "https://a:x" and client "y" was the key of
// issuer "https://a" and client "x:y".
void Put(std::string& key, const std::string& value) {
    key += std::to_string(value.size());
    key += ':';
    key += value;
}

void Put(std::string& key, const std::vector<std::string>& values) {
    Put(key, std::to_string(values.size()));
    for (const auto& value : values) {
        Put(key, value);
    }
}

void Put(std::string& key, long long value) { Put(key, std::to_string(value)); }

// The issuer's discovery document and JWKS are the same whatever the
// endpoint's audiences or claim mapping; only the JWKS lifetime is a setting.
std::string IssuerKey(const OIDCAuthHandler::Config& config) {
    std::string key;
    Put(key, config.issuer_url);
    Put(key, static_cast<long long>(config.jwks_cache_hours));
    Put(key, static_cast<long long>(config.jwks_cooldown_seconds));
    return key;
}

}  // namespace

std::string OIDCHandlerRegistry::KeyFor(const OIDCConfig& oidc_config) {
    // Every field of the handler's Config, which is everything the handler
    // validates and maps with (#293). A field added to Config goes here too.
    const OIDCAuthHandler::Config config = HandlerConfig(oidc_config);
    std::vector<std::string> audiences = config.allowed_audiences;
    std::sort(audiences.begin(), audiences.end());  // a set: order does not matter
    audiences.erase(std::unique(audiences.begin(), audiences.end()), audiences.end());

    std::string key;
    Put(key, config.issuer_url);
    Put(key, config.client_id);
    Put(key, config.client_secret);
    Put(key, audiences);
    Put(key, static_cast<long long>(config.verify_expiration));
    Put(key, static_cast<long long>(config.clock_skew_seconds));
    Put(key, config.username_claim);
    Put(key, config.email_claim);
    Put(key, config.roles_claim);
    Put(key, config.groups_claim);
    Put(key, config.role_claim_path);
    Put(key, static_cast<long long>(config.enable_client_credentials));
    Put(key, static_cast<long long>(config.enable_refresh_tokens));
    Put(key, config.scopes);
    Put(key, static_cast<long long>(config.jwks_cache_hours));
    Put(key, static_cast<long long>(config.jwks_cooldown_seconds));
    return key;
}

std::shared_ptr<OIDCAuthHandler> OIDCHandlerRegistry::getOrCreate(const OIDCConfig& oidc_config) {
    const OIDCConfig config = WithPreset(oidc_config);

    const std::string validation_error = OIDCProviderPresets::validateProviderConfig(config);
    if (!validation_error.empty()) {
        // The handler fails during token validation with a clearer error.
        CROW_LOG_ERROR << "OIDC configuration error: " << validation_error;
    }

    const std::string key = KeyFor(config);
    const OIDCAuthHandler::Config handler_config = HandlerConfig(config);
    const std::string issuer_key = IssuerKey(handler_config);

    // Find-or-create under one lock: unlocked, concurrent first requests each
    // built a handler (each running its own discovery) and inserted into the
    // map at once (#289 follow-up). Construction is cheap and does no I/O;
    // discovery runs later, in the issuer cache, under that cache's lock.
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = handlers_.find(key);
    if (it != handlers_.end()) {
        return it->second;
    }
    auto& issuer = issuers_[issuer_key];
    if (!issuer) {
        issuer = std::make_shared<OIDCIssuerCache>(handler_config.jwks_cache_hours,
                                                   handler_config.jwks_cooldown_seconds);
    }
    auto handler = std::make_shared<OIDCAuthHandler>(handler_config, issuer);
    handlers_[key] = handler;
    return handler;
}

std::size_t OIDCHandlerRegistry::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return handlers_.size();
}

std::size_t OIDCHandlerRegistry::issuerCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return issuers_.size();
}

}  // namespace flapi
