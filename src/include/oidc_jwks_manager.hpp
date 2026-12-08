#pragma once

#include <string>
#include <vector>
#include <optional>
#include <memory>
#include <mutex>
#include <chrono>
#include <unordered_map>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/pem.h>
#include <crow.h>

namespace flapi {

/**
 * The JWS algorithms a JWKS-verified token may use, and nothing else.
 *
 * An explicit allowlist, checked before any key is looked up: `none` and the
 * HMAC family (HS256/384/512) are never accepted for a token verified against
 * a JWKS. HMAC there would mean using public key material as a shared secret
 * (the classic algorithm-confusion attack). PS* and ES512 are not offered.
 */
enum class JwsAlgorithm { RS256, RS384, RS512, ES256, ES384 };

/// The algorithm for a JWT header `alg` value, or nullopt if it is not on
/// the allowlist. Case-sensitive, as RFC 7515 requires.
std::optional<JwsAlgorithm> ParseAcceptedJwsAlgorithm(const std::string& alg);

/// "RS256, RS384, RS512, ES256, ES384" - for error messages.
const std::string& AcceptedJwsAlgorithmsList();

/**
 * Represents a single signing key from a JWKS: RSA, or EC on P-256 / P-384.
 */
struct JWKSKey {
    std::string kid;              // Key ID
    std::string kty;              // Key type: "RSA" or "EC"
    std::string use;              // "sig" (keys with another `use` are not loaded)
    std::string alg;              // Declared `alg`, empty when the JWK has none
    std::string crv;              // EC only: "P-256" or "P-384"
    EVP_PKEY* evp_key = nullptr;  // OpenSSL public key for verification

    JWKSKey() = default;

    ~JWKSKey() {
        if (evp_key) {
            EVP_PKEY_free(evp_key);
        }
    }

    JWKSKey(const JWKSKey&) = delete;
    JWKSKey& operator=(const JWKSKey&) = delete;

    JWKSKey(JWKSKey&& other) noexcept
        : kid(std::move(other.kid)), kty(std::move(other.kty)),
          use(std::move(other.use)), alg(std::move(other.alg)),
          crv(std::move(other.crv)), evp_key(other.evp_key) {
        other.evp_key = nullptr;
    }

    JWKSKey& operator=(JWKSKey&& other) noexcept {
        if (this != &other) {
            if (evp_key) {
                EVP_PKEY_free(evp_key);
            }
            kid = std::move(other.kid);
            kty = std::move(other.kty);
            use = std::move(other.use);
            alg = std::move(other.alg);
            crv = std::move(other.crv);
            evp_key = other.evp_key;
            other.evp_key = nullptr;
        }
        return *this;
    }

    /// Empty when a token signed with `alg` may be verified with this key;
    /// otherwise why not. RS* needs an RSA key, ES256 an EC P-256 key, ES384
    /// an EC P-384 key, and a key that declares its own `alg` takes only that.
    std::string algorithmMismatch(JwsAlgorithm alg) const;

    /// "kty EC, crv P-256, alg ES256" - for error messages.
    std::string describe() const;
};

/**
 * Verify a JWS signature over `signing_input` (the `header.payload` text).
 * `signature` is the base64url-DECODED third segment. ECDSA signatures must be
 * the fixed-width r||s form JWS uses (RFC 7518 section 3.4); DER is refused,
 * so a signature has exactly one accepted encoding. The caller has already
 * checked algorithm and key with JWKSKey::algorithmMismatch.
 */
bool VerifyJwsSignature(JwsAlgorithm alg, const JWKSKey& key,
                        const std::string& signing_input, const std::string& signature);

/**
 * OIDCJWKSManager manages JWKS (JSON Web Key Set) fetching and caching
 * Handles key rotation and automatic refresh
 */
class OIDCJWKSManager {
public:
    OIDCJWKSManager();
    ~OIDCJWKSManager();

    /**
     * Fetch and cache JWKS from the provided URL
     * @param jwks_url URL to fetch JWKS from (e.g., from discovery endpoint)
     * @return true if successful, false otherwise
     */
    bool refreshJWKS(const std::string& jwks_url);

    /**
     * Get a specific key by kid (key ID)
     * Will attempt to refresh if key not found (for key rotation)
     *
     * Shared ownership: a refresh on another request thread replaces the
     * cached key list, and a raw pointer into the old list would dangle.
     *
     * @param kid Key ID to lookup
     * @param jwks_url URL to refresh from if needed
     * @return The key or nullptr if not found
     */
    std::shared_ptr<const JWKSKey> getKey(const std::string& kid, const std::string& jwks_url);

    /**
     * Check if JWKS cache needs refresh
     * @param jwks_url URL to check
     * @return true if needs refresh
     */
    bool needsRefresh(const std::string& jwks_url) const;

    /**
     * Clear cache for a specific URL
     */
    void clearCache(const std::string& jwks_url);

    /**
     * Clear all caches
     */
    void clearAllCaches();

    /**
     * Set cache TTL in hours (default: 24)
     */
    void setCacheTTL(int hours) { cache_ttl_hours_ = hours; }

    /**
     * Parse a JWKS document. Loads the RSA and EC (P-256, P-384) signing keys;
     * skips, with a debug log line, keys without a `kid`, keys whose `use` is
     * not `sig`, other key types and curves, and keys whose material does not
     * form a valid public key (an EC point not on its curve, for instance).
     * nullopt only when the document itself is not a JWKS.
     */
    static std::optional<std::vector<std::shared_ptr<const JWKSKey>>> ParseJWKS(
        const std::string& json_content);

private:
    struct JWKSCache {
        std::vector<std::shared_ptr<const JWKSKey>> keys;
        std::chrono::steady_clock::time_point refreshed_at;
    };

    /**
     * Fetch JWKS from remote endpoint
     */
    std::optional<std::vector<std::shared_ptr<const JWKSKey>>> fetchJWKS(const std::string& jwks_url);

    mutable std::mutex cache_mutex_;
    std::unordered_map<std::string, JWKSCache> jwks_cache_;
    int cache_ttl_hours_ = 24;
};

} // namespace flapi
