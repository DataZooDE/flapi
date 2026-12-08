#include "include/oidc_jwks_manager.hpp"
#include "include/http_client.hpp"
#include <crow/logging.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/param_build.h>
#include <sstream>
#include <algorithm>

namespace flapi {

namespace {

struct AlgorithmInfo {
    JwsAlgorithm alg;
    const char* name;
    const char* kty;
    const char* crv;          // EC only
    std::size_t coord_bytes;  // EC only: size of r, s, x and y
};

// The allowlist. A name not in this table is refused before any key lookup.
constexpr AlgorithmInfo kAlgorithms[] = {
    {JwsAlgorithm::RS256, "RS256", "RSA", "", 0},
    {JwsAlgorithm::RS384, "RS384", "RSA", "", 0},
    {JwsAlgorithm::RS512, "RS512", "RSA", "", 0},
    {JwsAlgorithm::ES256, "ES256", "EC", "P-256", 32},
    {JwsAlgorithm::ES384, "ES384", "EC", "P-384", 48},
};

const AlgorithmInfo& infoFor(JwsAlgorithm alg) {
    for (const auto& info : kAlgorithms) {
        if (info.alg == alg) {
            return info;
        }
    }
    return kAlgorithms[0];  // unreachable: every enumerator is in the table
}

const EVP_MD* digestFor(JwsAlgorithm alg) {
    switch (alg) {
        case JwsAlgorithm::RS256:
        case JwsAlgorithm::ES256:
            return EVP_sha256();
        case JwsAlgorithm::RS384:
        case JwsAlgorithm::ES384:
            return EVP_sha384();
        case JwsAlgorithm::RS512:
            return EVP_sha512();
    }
    return nullptr;
}

// JWK curve name -> OpenSSL group name and coordinate size.
struct CurveInfo {
    const char* jwk_name;
    const char* openssl_group;
    std::size_t coord_bytes;
};
constexpr CurveInfo kCurves[] = {
    {"P-256", "prime256v1", 32},
    {"P-384", "secp384r1", 48},
};

std::string base64urlDecode(const std::string& input) {
    std::string output = input;
    for (auto& c : output) {
        if (c == '-') c = '+';
        else if (c == '_') c = '/';
    }
    switch (output.size() % 4) {
        case 1: output += "==="; break;
        case 2: output += "=="; break;
        case 3: output += "="; break;
    }
    try {
        return crow::utility::base64decode(output);
    } catch (const std::exception& e) {
        CROW_LOG_DEBUG << "Base64 decode error: " << e.what();
        return "";
    }
}

std::string stringMember(const crow::json::rvalue& jwk, const char* name) {
    if (!jwk.has(name) || jwk[name].t() != crow::json::type::String) {
        return "";
    }
    return jwk[name].s();
}

EVP_PKEY* rsaJwkToEVPKey(const crow::json::rvalue& jwk) {
    const std::string n_bytes = base64urlDecode(stringMember(jwk, "n"));
    const std::string e_bytes = base64urlDecode(stringMember(jwk, "e"));
    if (n_bytes.empty() || e_bytes.empty()) {
        CROW_LOG_WARNING << "Failed to decode RSA components";
        return nullptr;
    }

    BIGNUM* bn_n = BN_bin2bn(reinterpret_cast<const unsigned char*>(n_bytes.data()),
                             static_cast<int>(n_bytes.size()), nullptr);
    BIGNUM* bn_e = BN_bin2bn(reinterpret_cast<const unsigned char*>(e_bytes.data()),
                             static_cast<int>(e_bytes.size()), nullptr);
    OSSL_PARAM_BLD* bld = OSSL_PARAM_BLD_new();
    OSSL_PARAM* params = nullptr;
    EVP_PKEY_CTX* ctx = nullptr;
    EVP_PKEY* pkey = nullptr;
    if (bn_n && bn_e && bld &&
        OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_N, bn_n) == 1 &&
        OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_RSA_E, bn_e) == 1 &&
        (params = OSSL_PARAM_BLD_to_param(bld)) != nullptr &&
        (ctx = EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr)) != nullptr &&
        EVP_PKEY_fromdata_init(ctx) == 1) {
        if (EVP_PKEY_fromdata(ctx, &pkey, EVP_PKEY_PUBLIC_KEY, params) != 1) {
            pkey = nullptr;
        }
    }
    EVP_PKEY_CTX_free(ctx);
    OSSL_PARAM_free(params);
    OSSL_PARAM_BLD_free(bld);
    BN_free(bn_n);
    BN_free(bn_e);
    if (!pkey) {
        CROW_LOG_WARNING << "Failed to build an RSA public key from the JWK";
    }
    return pkey;
}

EVP_PKEY* ecJwkToEVPKey(const crow::json::rvalue& jwk, const CurveInfo& curve) {
    const std::string x = base64urlDecode(stringMember(jwk, "x"));
    const std::string y = base64urlDecode(stringMember(jwk, "y"));
    // RFC 7518 6.2.1.2/3: x and y are the full coordinate width, never shortened.
    if (x.size() != curve.coord_bytes || y.size() != curve.coord_bytes) {
        CROW_LOG_WARNING << "EC JWK coordinates have the wrong length for " << curve.jwk_name;
        return nullptr;
    }
    std::string point;
    point.reserve(1 + 2 * curve.coord_bytes);
    point.push_back('\x04');  // uncompressed SEC1 point
    point += x;
    point += y;

    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME,
                                         const_cast<char*>(curve.openssl_group), 0),
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY, point.data(), point.size()),
        OSSL_PARAM_construct_end(),
    };
    EVP_PKEY* pkey = nullptr;
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr);
    if (ctx && EVP_PKEY_fromdata_init(ctx) == 1 &&
        EVP_PKEY_fromdata(ctx, &pkey, EVP_PKEY_PUBLIC_KEY, params) == 1) {
        // A point that is not on the curve must never be used (invalid-curve
        // attacks). fromdata decodes the point; check it explicitly anyway.
        EVP_PKEY_CTX* check = EVP_PKEY_CTX_new_from_pkey(nullptr, pkey, nullptr);
        const bool valid = check && EVP_PKEY_public_check(check) == 1;
        EVP_PKEY_CTX_free(check);
        if (!valid) {
            EVP_PKEY_free(pkey);
            pkey = nullptr;
        }
    } else {
        pkey = nullptr;
    }
    EVP_PKEY_CTX_free(ctx);
    ERR_clear_error();
    if (!pkey) {
        CROW_LOG_WARNING << "EC JWK is not a valid " << curve.jwk_name << " public key";
    }
    return pkey;
}

// JWS r||s (each exactly coord_bytes) -> DER ECDSA-Sig-Value for OpenSSL.
std::optional<std::string> rawEcdsaToDer(const std::string& raw, std::size_t coord_bytes) {
    if (raw.size() != 2 * coord_bytes) {
        return std::nullopt;
    }
    const auto* bytes = reinterpret_cast<const unsigned char*>(raw.data());
    BIGNUM* r = BN_bin2bn(bytes, static_cast<int>(coord_bytes), nullptr);
    BIGNUM* s = BN_bin2bn(bytes + coord_bytes, static_cast<int>(coord_bytes), nullptr);
    ECDSA_SIG* sig = ECDSA_SIG_new();
    if (!r || !s || !sig || ECDSA_SIG_set0(sig, r, s) != 1) {
        BN_free(r);
        BN_free(s);
        ECDSA_SIG_free(sig);
        return std::nullopt;
    }
    // sig owns r and s now.
    unsigned char* der = nullptr;
    const int len = i2d_ECDSA_SIG(sig, &der);
    ECDSA_SIG_free(sig);
    if (len <= 0) {
        return std::nullopt;
    }
    std::string out(reinterpret_cast<char*>(der), static_cast<std::size_t>(len));
    OPENSSL_free(der);
    return out;
}

}  // namespace

std::optional<JwsAlgorithm> ParseAcceptedJwsAlgorithm(const std::string& alg) {
    for (const auto& info : kAlgorithms) {
        if (alg == info.name) {
            return info.alg;
        }
    }
    return std::nullopt;
}

const std::string& AcceptedJwsAlgorithmsList() {
    static const std::string list = [] {
        std::string out;
        for (const auto& info : kAlgorithms) {
            out += (out.empty() ? "" : ", ") + std::string(info.name);
        }
        return out;
    }();
    return list;
}

std::string JWKSKey::algorithmMismatch(JwsAlgorithm alg) const {
    const auto& info = infoFor(alg);
    if (kty != info.kty) {
        return std::string(info.name) + " needs an " + info.kty + " key";
    }
    if (kty == "EC" && crv != info.crv) {
        return std::string(info.name) + " needs curve " + info.crv;
    }
    if (!this->alg.empty() && this->alg != info.name) {
        return "the key is for " + this->alg + " only";
    }
    return "";
}

std::string JWKSKey::describe() const {
    std::string out = "kty " + kty;
    if (!crv.empty()) {
        out += ", crv " + crv;
    }
    if (!alg.empty()) {
        out += ", alg " + alg;
    }
    return out;
}

bool VerifyJwsSignature(JwsAlgorithm alg, const JWKSKey& key,
                        const std::string& signing_input, const std::string& signature) {
    if (!key.evp_key || !key.algorithmMismatch(alg).empty()) {
        return false;
    }
    const auto& info = infoFor(alg);
    std::string sig = signature;
    if (info.coord_bytes != 0) {
        auto der = rawEcdsaToDer(signature, info.coord_bytes);
        if (!der) {
            return false;
        }
        sig = std::move(*der);
    }

    EVP_MD_CTX* mdctx = EVP_MD_CTX_new();
    if (!mdctx) {
        return false;
    }
    // For an RSA key the default padding is PKCS#1 v1.5, which RS* is.
    bool ok = EVP_DigestVerifyInit(mdctx, nullptr, digestFor(alg), nullptr, key.evp_key) == 1 &&
              EVP_DigestVerify(mdctx,
                               reinterpret_cast<const unsigned char*>(sig.data()), sig.size(),
                               reinterpret_cast<const unsigned char*>(signing_input.data()),
                               signing_input.size()) == 1;
    EVP_MD_CTX_free(mdctx);
    ERR_clear_error();
    return ok;
}

OIDCJWKSManager::OIDCJWKSManager() {}

OIDCJWKSManager::~OIDCJWKSManager() {}

bool OIDCJWKSManager::refreshJWKS(const std::string& jwks_url) {
    auto keys = fetchJWKS(jwks_url);
    if (!keys) {
        CROW_LOG_WARNING << "Failed to fetch JWKS from: " << jwks_url;
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(cache_mutex_);
        jwks_cache_[jwks_url] = {
            std::move(*keys),
            std::chrono::steady_clock::now()
        };
    }

    CROW_LOG_DEBUG << "Successfully refreshed JWKS from: " << jwks_url;
    return true;
}

std::shared_ptr<const JWKSKey> OIDCJWKSManager::getKey(
    const std::string& kid,
    const std::string& jwks_url) {

    {
        std::lock_guard<std::mutex> lock(cache_mutex_);
        auto it = jwks_cache_.find(jwks_url);
        if (it != jwks_cache_.end()) {
            // Check if cache is still valid
            auto age = std::chrono::steady_clock::now() - it->second.refreshed_at;
            if (age < std::chrono::hours(cache_ttl_hours_)) {
                for (const auto& key : it->second.keys) {
                    if (key->kid == kid) {
                        CROW_LOG_DEBUG << "Found key in JWKS cache: " << kid;
                        return key;
                    }
                }
            }
        }
    }

    // Key not found in cache, try to refresh (for key rotation)
    CROW_LOG_DEBUG << "Key not found in cache, attempting refresh: " << kid;
    if (!refreshJWKS(jwks_url)) {
        CROW_LOG_WARNING << "Failed to refresh JWKS, key not found: " << kid;
        return nullptr;
    }

    // Try again after refresh
    {
        std::lock_guard<std::mutex> lock(cache_mutex_);
        auto it = jwks_cache_.find(jwks_url);
        if (it != jwks_cache_.end()) {
            for (const auto& key : it->second.keys) {
                if (key->kid == kid) {
                    CROW_LOG_DEBUG << "Found key after JWKS refresh: " << kid;
                    return key;
                }
            }
        }
    }

    CROW_LOG_WARNING << "Key not found in JWKS even after refresh: " << kid;
    return nullptr;
}

bool OIDCJWKSManager::needsRefresh(const std::string& jwks_url) const {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    auto it = jwks_cache_.find(jwks_url);
    if (it == jwks_cache_.end()) {
        return true;  // No cache entry, needs refresh
    }

    auto age = std::chrono::steady_clock::now() - it->second.refreshed_at;
    return age >= std::chrono::hours(cache_ttl_hours_);
}

void OIDCJWKSManager::clearCache(const std::string& jwks_url) {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    jwks_cache_.erase(jwks_url);
    CROW_LOG_DEBUG << "Cleared JWKS cache for: " << jwks_url;
}

void OIDCJWKSManager::clearAllCaches() {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    jwks_cache_.clear();
    CROW_LOG_DEBUG << "Cleared all JWKS caches";
}

std::optional<std::vector<std::shared_ptr<const JWKSKey>>> OIDCJWKSManager::fetchJWKS(
    const std::string& jwks_url) {

    CROW_LOG_DEBUG << "Fetching JWKS from: " << jwks_url;

    auto response = HTTPClient::get(jwks_url);
    if (!response) {
        CROW_LOG_ERROR << "Failed to fetch JWKS from: " << jwks_url;
        return std::nullopt;
    }

    if (response->status_code != 200) {
        CROW_LOG_ERROR << "JWKS endpoint returned status " << response->status_code
                       << " from: " << jwks_url;
        return std::nullopt;
    }

    auto keys = ParseJWKS(response->body);
    if (!keys) {
        CROW_LOG_ERROR << "Failed to parse JWKS response from: " << jwks_url;
        return std::nullopt;
    }

    CROW_LOG_DEBUG << "Successfully fetched " << keys->size() << " keys from: " << jwks_url;
    return keys;
}

std::optional<std::vector<std::shared_ptr<const JWKSKey>>> OIDCJWKSManager::ParseJWKS(
    const std::string& json_content) {

    try {
        auto json = crow::json::load(json_content);
        if (!json || json.t() != crow::json::type::Object) {
            CROW_LOG_WARNING << "JWKS response is not a JSON object";
            return std::nullopt;
        }

        if (!json.has("keys")) {
            CROW_LOG_WARNING << "JWKS response missing 'keys' field";
            return std::nullopt;
        }

        const auto& keys_array = json["keys"];
        if (keys_array.t() != crow::json::type::List) {
            CROW_LOG_WARNING << "JWKS 'keys' field is not an array";
            return std::nullopt;
        }

        std::vector<std::shared_ptr<const JWKSKey>> keys;

        for (const auto& jwk : keys_array) {
            if (jwk.t() != crow::json::type::Object) {
                continue;
            }
            auto key = std::make_shared<JWKSKey>();
            key->kid = stringMember(jwk, "kid");
            if (key->kid.empty()) {
                CROW_LOG_DEBUG << "Skipping JWK without 'kid' field";
                continue;
            }
            // A JWK without kty is invalid (RFC 7517 4.1); RSA was assumed
            // before EC support, and still is, so such a JWKS keeps working.
            key->kty = jwk.has("kty") ? stringMember(jwk, "kty") : "RSA";
            key->use = jwk.has("use") ? stringMember(jwk, "use") : "sig";
            key->alg = stringMember(jwk, "alg");

            if (key->use != "sig") {
                CROW_LOG_DEBUG << "Skipping JWK '" << key->kid << "' with use '" << key->use << "'";
                continue;
            }

            if (key->kty == "RSA") {
                key->evp_key = rsaJwkToEVPKey(jwk);
            } else if (key->kty == "EC") {
                key->crv = stringMember(jwk, "crv");
                const CurveInfo* curve = nullptr;
                for (const auto& c : kCurves) {
                    if (key->crv == c.jwk_name) {
                        curve = &c;
                    }
                }
                if (!curve) {
                    CROW_LOG_DEBUG << "Skipping EC JWK '" << key->kid << "' on unsupported curve '"
                                   << key->crv << "' (supported: P-256, P-384)";
                    continue;
                }
                key->evp_key = ecJwkToEVPKey(jwk, *curve);
            } else {
                CROW_LOG_DEBUG << "Skipping JWK '" << key->kid << "' of unsupported type '"
                               << key->kty << "'";
                continue;
            }

            if (!key->evp_key) {
                CROW_LOG_WARNING << "Skipping JWK '" << key->kid << "': not a usable public key";
                continue;
            }
            keys.push_back(std::move(key));
        }

        CROW_LOG_DEBUG << "Parsed JWKS with " << keys.size() << " keys";
        return keys;

    } catch (const std::exception& e) {
        CROW_LOG_WARNING << "Error parsing JWKS response: " << e.what();
        return std::nullopt;
    }
}

} // namespace flapi
