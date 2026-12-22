#pragma once

#include <string>
#include <vector>
#include <optional>
#include <memory>
#include <chrono>
#include <mutex>
#include <crow.h>
#include "oidc_discovery_client.hpp"
#include "oidc_jwks_manager.hpp"

namespace flapi {

/**
 * OIDC token claims extracted from validated JWT
 */
struct OIDCTokenClaims {
    std::string subject;              // 'sub' claim - user ID
    std::string issuer;               // 'iss' claim
    std::vector<std::string> audience; // 'aud' claim(s)
    std::string username;             // Mapped from configurable claim (default: sub)
    std::string email;                // 'email' claim if available
    bool email_verified = false;      // 'email_verified' claim
    std::string name;                 // 'name' claim if available
    std::vector<std::string> roles;   // Extracted from roles/groups claims
    std::vector<std::string> groups;  // Group memberships
    // system_clock, NOT steady_clock. `iat` and `exp` are Unix epoch seconds -
    // absolute instants on the wall clock. steady_clock's epoch is arbitrary
    // (time since boot on Linux), so storing an epoch value in one produced a
    // time_point roughly 57 years after boot, and every comparison against
    // steady_clock::now() was false. Expiry silently never fired.
    std::chrono::system_clock::time_point issued_at;  // 'iat' claim
    std::optional<std::chrono::system_clock::time_point> not_before; // 'nbf' claim
    std::chrono::system_clock::time_point expires_at; // 'exp' claim
    std::string jti;                  // JWT ID - unique token identifier
};

/**
 * A JWT's header and payload, parsed but NOT verified.
 *
 * Why this is a move-only type and not a pair of crow rvalues (#273):
 * crow::json::load() returns a root rvalue that owns its text buffer, but a
 * COPY of an rvalue does not own anything - it points into the original's
 * buffer. decodeJWT used to `return std::make_pair(header, payload)`, i.e.
 * copies; the originals freed the buffer on return, and every later
 * `header.has("alg")` read freed memory. Every valid token got 401.
 *
 * Here the roots live in the object, copying is deleted and a move hands the
 * buffer over, so the parsed values cannot outlive their text. Values read
 * through header()/payload() are valid while this object is.
 */
class DecodedJWT {
public:
    /// nullopt unless the token has three dot-separated parts whose first two
    /// are base64url-encoded JSON objects.
    static std::optional<DecodedJWT> Decode(const std::string& token);

    DecodedJWT(DecodedJWT&&) noexcept = default;
    DecodedJWT& operator=(DecodedJWT&&) = delete;
    DecodedJWT(const DecodedJWT&) = delete;
    DecodedJWT& operator=(const DecodedJWT&) = delete;

    const crow::json::rvalue& header() const { return header_; }
    const crow::json::rvalue& payload() const { return payload_; }

private:
    DecodedJWT(crow::json::rvalue&& header, crow::json::rvalue&& payload)
        : header_(std::move(header)), payload_(std::move(payload)) {}

    crow::json::rvalue header_;
    crow::json::rvalue payload_;
};

/**
 * What a handler caches about its issuer: the discovery document and the JWKS.
 *
 * Neither depends on an endpoint's audiences or claim mapping, so every
 * handler for one issuer (and JWKS cache lifetime) shares one: the issuer is
 * discovered once however many endpoint configurations use it (#289, #293).
 * Thread-safe: discovery runs once, under `metadata_mutex`; the JWKS manager
 * locks its own cache.
 */
struct OIDCIssuerCache {
    explicit OIDCIssuerCache(int jwks_cache_hours, int jwks_cooldown_seconds = 30);

    OIDCDiscoveryClient discovery;
    OIDCJWKSManager jwks;
    std::mutex metadata_mutex;
    std::optional<OIDCProviderMetadata> metadata;  // guarded by metadata_mutex
    std::chrono::milliseconds discovery_cooldown{std::chrono::seconds(30)};  // guarded by metadata_mutex
    std::chrono::steady_clock::time_point discovery_cooldown_until{};  // guarded by metadata_mutex
};

/**
 * OIDCAuthHandler validates OIDC/OAuth 2.0 tokens
 * Verifies RS256/384/512 and ES256/384 signatures against the issuer's JWKS
 * (nothing else: see JwsAlgorithm) and validates the claims
 */
class OIDCAuthHandler {
public:
    struct Config {
        std::string issuer_url;
        std::string client_id;
        std::string client_secret;
        std::vector<std::string> allowed_audiences;
        bool verify_expiration = true;
        int clock_skew_seconds = 300;  // 5 minute tolerance
        std::string username_claim = "sub";
        std::string email_claim = "email";
        std::string roles_claim = "roles";
        std::string groups_claim = "groups";
        std::string role_claim_path;  // For nested claims like "realm_access.roles"
        bool enable_client_credentials = false;
        bool enable_refresh_tokens = false;
        std::vector<std::string> scopes;
        int jwks_cache_hours = 24;
        int jwks_cooldown_seconds = 30;
        // A field added here must also go into OIDCHandlerRegistry::KeyFor,
        // or endpoints differing only in it share one handler (#293).
    };

    /// `issuer_cache` is shared with other handlers for the same issuer; null
    /// gives the handler a cache of its own.
    explicit OIDCAuthHandler(const Config& config,
                             std::shared_ptr<OIDCIssuerCache> issuer_cache = nullptr);
    ~OIDCAuthHandler();

    /// The settings this handler validates with.
    const Config& config() const { return config_; }

    /**
     * Validate an OIDC token (JWT)
     * @param token Authorization header value or raw token
     * @return Token claims or std::nullopt if validation failed
     */
    std::optional<OIDCTokenClaims> validateToken(const std::string& token);

    /**
     * Get provider metadata (triggers discovery if needed)
     * @return Provider metadata or std::nullopt if discovery failed
     */
    std::optional<OIDCProviderMetadata> getProviderMetadata();

    /**
     * Check if a token is expired (considering clock skew)
     * @param claims Token claims
     * @return true if token is expired
     */
    bool isTokenExpired(const OIDCTokenClaims& claims) const;

    /**
     * Check if a token is not yet valid per 'nbf' (considering clock skew)
     * @param claims Token claims
     * @return true if token 'nbf' is in the future beyond clock skew
     */
    bool isTokenNotYetValid(const OIDCTokenClaims& claims) const;

    /**
     * Check if a token's audience matches allowed audiences
     * @param claims Token claims
     * @return true if audience is valid
     */
    bool validateAudience(const OIDCTokenClaims& claims) const;

    /**
     * Refresh JWKS from provider (for key rotation handling)
     * @return true if successful
     */
    bool refreshJWKS();

    /**
     * Set custom error handler for logging/debugging
     */
    using ErrorCallback = std::function<void(const std::string&)>;
    void setErrorCallback(ErrorCallback callback) {
        error_callback_ = callback;
    }

    /**
     * OAuth 2.0 Client Credentials Flow
     * Get an access token for service-to-service authentication
     * @param scopes Optional scopes to request (uses config.scopes if empty)
     * @return Token response with access_token and metadata, or nullopt if failed
     */
    struct TokenResponse {
        std::string access_token;
        std::string token_type = "Bearer";  // Usually "Bearer"
        int expires_in = 3600;              // Seconds until expiration
        std::string scope;                  // Granted scopes
        std::string refresh_token;          // Optional, if server supports refresh
    };

    std::optional<TokenResponse> getClientCredentialsToken(
        const std::vector<std::string>& scopes = {}
    );

    /**
     * Refresh an access token using a refresh token
     * @param refresh_token Refresh token from previous token response
     * @param scopes Optional scopes to request
     * @return New token response or nullopt if failed
     */
    std::optional<TokenResponse> refreshAccessToken(
        const std::string& refresh_token,
        const std::vector<std::string>& scopes = {}
    );

private:
    Config config_;
    std::shared_ptr<OIDCIssuerCache> issuer_;  // discovery + JWKS, shared per issuer

    /// The issuer's jwks_uri, discovering it on first use (thread-safe).
    std::optional<std::string> cachedJwksUri();
    ErrorCallback error_callback_;

    /**
     * Extract "Bearer " prefix from Authorization header
     */
    std::string extractTokenFromHeader(const std::string& auth_header);

    /**
     * Decode JWT without verification (to extract kid and claims)
     */
    std::optional<DecodedJWT> decodeJWT(const std::string& token);

    /**
     * Extract claim value from token payload (supports nested paths)
     */
    std::optional<std::string> getClaimValue(
        const crow::json::rvalue& payload,
        const std::string& claim_path
    );

    /**
     * Extract array claim from payload
     */
    std::optional<std::vector<std::string>> getClaimArray(
        const crow::json::rvalue& payload,
        const std::string& claim_path
    );

    /**
     * Validate JWT signature using public key from JWKS
     */
    bool verifySignature(
        const std::string& token_to_verify,
        JwsAlgorithm algorithm,
        const JWKSKey& key
    );

    /**
     * Log error if callback is set
     */
    void logError(const std::string& error) const;

    /**
     * Exchange client credentials for access token at token endpoint
     * Phase 2: Will implement HTTP request to token_endpoint
     */
    std::optional<TokenResponse> exchangeClientCredentials(
        const std::string& token_endpoint,
        const std::vector<std::string>& scopes
    );

    /**
     * Parse token endpoint response
     */
    std::optional<TokenResponse> parseTokenResponse(const std::string& json_content);
};

} // namespace flapi
