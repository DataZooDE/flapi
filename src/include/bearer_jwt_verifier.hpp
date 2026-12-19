#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include <jwt-cpp/jwt.h>

namespace flapi {

/** Parameters governing HS256 Bearer JWT verification on REST and MCP surfaces. */
struct BearerVerifyConfig {
    std::string jwt_secret;
    std::string jwt_issuer;
    std::vector<std::string> allowed_audiences;
    bool require_exp = false;
};

/** Claims extracted from a verified HS256 Bearer JWT. */
struct BearerClaims {
    std::string username;
    std::string email;
    std::vector<std::string> roles;
};

/** Returns true when `allowed_audiences` is empty or the token's `aud` string/array contains a match. */
inline bool BearerAudienceMatches(const jwt::decoded_jwt<jwt::traits::kazuho_picojson>& decoded,
                                  const std::vector<std::string>& allowed_audiences) {
    if (allowed_audiences.empty()) {
        return true;
    }
    if (!decoded.has_payload_claim("aud")) {
        return false;
    }
    const auto aud_claim = decoded.get_payload_claim("aud");
    const auto type = aud_claim.get_type();
    if (type == jwt::json::type::string) {
        const auto& val = aud_claim.as_string();
        return std::find(allowed_audiences.begin(), allowed_audiences.end(), val) !=
               allowed_audiences.end();
    }
    if (type == jwt::json::type::array) {
        for (const auto& entry : aud_claim.as_array()) {
            if (entry.is<std::string>()) {
                const auto& val = entry.get<std::string>();
                if (std::find(allowed_audiences.begin(), allowed_audiences.end(), val) !=
                    allowed_audiences.end()) {
                    return true;
                }
            }
        }
    }
    return false;
}

/** Verify an HS256 Bearer JWT and extract subject, optional email, and optional roles. */
inline std::optional<BearerClaims> VerifyBearerJwt(const std::string& token,
                                                   const BearerVerifyConfig& cfg,
                                                   std::string* error_out = nullptr) {
    const auto fail = [&](const std::string& msg) -> std::optional<BearerClaims> {
        if (error_out != nullptr) {
            *error_out = msg;
        }
        return std::nullopt;
    };

    if (cfg.jwt_secret.empty()) {
        return fail("jwt-secret is empty");
    }

    try {
        auto decoded = jwt::decode(token);
        if (cfg.require_exp && !decoded.has_payload_claim("exp")) {
            return fail("missing required 'exp' claim");
        }

        auto verifier = jwt::verify()
                            .allow_algorithm(jwt::algorithm::hs256{cfg.jwt_secret});
        // An explicit empty jwt-issuer disables issuer enforcement rather than demanding `iss: ""`.
        if (!cfg.jwt_issuer.empty()) {
            verifier.with_issuer(cfg.jwt_issuer);
        }
        verifier.verify(decoded);

        if (!BearerAudienceMatches(decoded, cfg.allowed_audiences)) {
            return fail("token 'aud' claim is not in allowed-audiences");
        }

        if (!decoded.has_payload_claim("sub") ||
            decoded.get_payload_claim("sub").get_type() != jwt::json::type::string) {
            return fail("missing or non-string 'sub' claim");
        }

        BearerClaims claims;
        claims.username = decoded.get_payload_claim("sub").as_string();
        if (claims.username.empty()) {
            return fail("empty 'sub' claim");
        }

        if (decoded.has_payload_claim("email") &&
            decoded.get_payload_claim("email").get_type() == jwt::json::type::string) {
            claims.email = decoded.get_payload_claim("email").as_string();
        }
        if (decoded.has_payload_claim("roles") &&
            decoded.get_payload_claim("roles").get_type() == jwt::json::type::array) {
            for (const auto& role : decoded.get_payload_claim("roles").as_array()) {
                if (role.is<std::string>()) {
                    claims.roles.push_back(role.get<std::string>());
                }
            }
        }
        return claims;
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

}  // namespace flapi
