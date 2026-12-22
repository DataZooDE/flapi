#include "include/oidc_auth_handler.hpp"
#include "include/http_client.hpp"
#include "redaction.hpp"
#include <crow/logging.h>
#include <algorithm>
#include <cctype>
#include <sstream>
#include <ctime>

namespace flapi {

namespace {

std::string stripTrailingSlashes(std::string s) {
    while (!s.empty() && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

std::string urlFormEncode(std::string_view value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size());
    for (const unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0f]);
            out.push_back(kHex[c & 0x0f]);
        }
    }
    return out;
}

bool parseEpochSecondsClaim(const crow::json::rvalue& payload,
                            const char* name,
                            std::chrono::system_clock::time_point& out) {
    if (!payload.has(name) || payload[name].t() != crow::json::type::Number) {
        return false;
    }
    try {
        const auto secs = payload[name].i();
        if (secs < 0) {
            return false;
        }
        out = std::chrono::system_clock::time_point(std::chrono::seconds(secs));
        return true;
    } catch (...) {
        return false;
    }
}

std::optional<crow::json::rvalue> resolveClaimNode(
    const crow::json::rvalue& payload,
    const std::string& claim_path) {
    if (payload.t() != crow::json::type::Object) {
        return std::nullopt;
    }
    // Literal flat claim lookup first so URL-namespaced claims like
    // "https://app.example.com/roles" resolve directly instead of splitting on `.`.
    if (payload.has(claim_path.c_str())) {
        return payload[claim_path.c_str()];
    }
    const size_t dot_pos = claim_path.find('.');
    if (dot_pos == std::string::npos) {
        return std::nullopt;
    }
    const std::string parent = claim_path.substr(0, dot_pos);
    const std::string child = claim_path.substr(dot_pos + 1);
    if (!payload.has(parent.c_str())) {
        return std::nullopt;
    }
    return resolveClaimNode(payload[parent.c_str()], child);
}

}  // namespace

OIDCIssuerCache::OIDCIssuerCache(int jwks_cache_hours, int jwks_cooldown_seconds) {
    if (jwks_cache_hours > 0) {
        jwks.setCacheTTL(jwks_cache_hours);
    }
    if (jwks_cooldown_seconds >= 0) {
        const auto cooldown = std::chrono::seconds(jwks_cooldown_seconds);
        jwks.setMissCooldown(cooldown);
        discovery_cooldown = cooldown;
    }
}

OIDCAuthHandler::OIDCAuthHandler(const Config& config,
                                 std::shared_ptr<OIDCIssuerCache> issuer_cache)
    : config_(config),
      issuer_(issuer_cache ? std::move(issuer_cache)
                           : std::make_shared<OIDCIssuerCache>(config.jwks_cache_hours,
                                                               config.jwks_cooldown_seconds)) {
    CROW_LOG_INFO << "Initialized OIDCAuthHandler for issuer: " << config_.issuer_url;
}

OIDCAuthHandler::~OIDCAuthHandler() {}

std::optional<OIDCTokenClaims> OIDCAuthHandler::validateToken(const std::string& token) {
    CROW_LOG_DEBUG << "Validating OIDC token";

    // Extract Bearer token if needed
    std::string actual_token = token;
    if (token.find("Bearer ") == 0) {
        actual_token = extractTokenFromHeader(token);
    }

    // Decode JWT header and payload (without verification first)
    auto decoded = decodeJWT(actual_token);
    if (!decoded) {
        logError("Failed to decode JWT");
        return std::nullopt;
    }

    // References into `decoded`, which outlives every use below. Do not copy
    // these into a value that outlives it (see DecodedJWT).
    const crow::json::rvalue& header = decoded->header();
    const crow::json::rvalue& payload = decoded->payload();

    // The algorithm first, before any key is looked up: `none` and HS* are
    // refused outright, whatever the kid says. A token is verified with the
    // algorithm its header names only when that is on the allowlist AND fits
    // the key (algorithm confusion: RS256 claimed for an EC key, ES256 for an
    // RSA key, ES384 for a P-256 key).
    std::string alg;
    if (header.has("alg") && header["alg"].t() == crow::json::type::String) {
        alg = header["alg"].s();
    } else {
        logError("JWT header missing 'alg' field");
        return std::nullopt;
    }
    const auto accepted_alg = ParseAcceptedJwsAlgorithm(alg);
    if (!accepted_alg) {
        logError("JWT alg '" + sanitizeLogToken(alg) + "' is not accepted (accepted: " +
                 AcceptedJwsAlgorithmsList() + ")");
        return std::nullopt;
    }

    // Extract kid (key ID) from header
    std::string kid;
    if (header.has("kid") && header["kid"].t() == crow::json::type::String) {
        kid = header["kid"].s();
    } else {
        logError("JWT header missing 'kid' field");
        return std::nullopt;
    }

    // One signature, one spelling: crow's decoder would also take padding,
    // foreign characters and set unused bits (RFC 7515 2).
    if (!IsCanonicalBase64Url(actual_token.substr(actual_token.rfind('.') + 1))) {
        logError("JWT signature is not canonical base64url (unpadded, URL alphabet, RFC 7515)");
        return std::nullopt;
    }

    const auto jwks_uri = cachedJwksUri();
    if (!jwks_uri) {
        logError("Failed to get provider metadata");
        return std::nullopt;
    }

    // The key whose kid matches AND which fits the alg. getKey refetches the
    // JWKS once when no cached key fits (key rotation).
    const auto lookup = issuer_->jwks.getKey(kid, *accepted_alg, *jwks_uri);
    if (!lookup.key) {
        logError(lookup.problem);
        return std::nullopt;
    }
    const auto& key = lookup.key;

    // Verify JWT signature
    if (!verifySignature(actual_token, *accepted_alg, *key)) {
        logError("JWT signature verification failed");
        return std::nullopt;
    }

    CROW_LOG_DEBUG << "JWT signature verified successfully";

    // Extract claims
    OIDCTokenClaims claims;

    // Subject (required, non-empty)
    auto sub = getClaimValue(payload, "sub");
    if (!sub || sub->empty()) {
        logError("Token missing or empty 'sub' claim");
        return std::nullopt;
    }
    claims.subject = *sub;

    // Username (mapped from configurable claim; fall back to sub if missing or empty)
    auto username = getClaimValue(payload, config_.username_claim);
    claims.username = (username && !username->empty()) ? *username : claims.subject;
    if (claims.username.empty()) {
        logError("Resolved empty username claim");
        return std::nullopt;
    }

    // Issuer (required for validation)
    auto iss = getClaimValue(payload, "iss");
    if (!iss) {
        logError("Token missing 'iss' claim");
        return std::nullopt;
    }
    claims.issuer = *iss;

    // Validate issuer matches (normalize trailing slash for IdPs like Auth0)
    const std::string norm_token_iss = stripTrailingSlashes(claims.issuer);
    const std::string norm_cfg_iss = stripTrailingSlashes(config_.issuer_url);
    if (norm_token_iss.empty() || norm_token_iss != norm_cfg_iss) {
        logError("Token issuer mismatch: " + claims.issuer + " != " + config_.issuer_url);
        return std::nullopt;
    }

    // Audience
    auto aud = getClaimArray(payload, "aud");
    if (aud) {
        claims.audience = *aud;
    }

    // Validate audience
    if (!validateAudience(claims)) {
        logError("Token audience validation failed");
        return std::nullopt;
    }

    // Expiration. A token without one never expires; refuse it rather than
    // lean on the zero time_point that an absent `exp` leaves behind.
    if (config_.verify_expiration && !payload.has("exp")) {
        logError("Token missing 'exp' claim");
        return std::nullopt;
    }
    if (payload.has("exp")) {
        if (!parseEpochSecondsClaim(payload, "exp", claims.expires_at)) {
            logError("Failed to parse 'exp' claim");
            return std::nullopt;
        }
    }

    // Validate expiration
    if (config_.verify_expiration && isTokenExpired(claims)) {
        logError("Token has expired");
        return std::nullopt;
    }

    const auto now = std::chrono::system_clock::now();
    const auto skew = std::chrono::seconds(std::max(0, config_.clock_skew_seconds));

    // Not-before ('nbf'): reject malformed or future-dated tokens beyond skew
    if (payload.has("nbf")) {
        std::chrono::system_clock::time_point nbf_tp;
        if (!parseEpochSecondsClaim(payload, "nbf", nbf_tp)) {
            logError("Failed to parse 'nbf' claim");
            return std::nullopt;
        }
        claims.not_before = nbf_tp;
        if (isTokenNotYetValid(claims)) {
            logError("Token is not yet valid ('nbf' claim in the future)");
            return std::nullopt;
        }
    }

    // Issued at ('iat'): reject malformed or future-dated tokens beyond skew
    if (payload.has("iat")) {
        if (!parseEpochSecondsClaim(payload, "iat", claims.issued_at)) {
            logError("Failed to parse 'iat' claim");
            return std::nullopt;
        }
        if (claims.issued_at > now + skew) {
            logError("Token issued in the future ('iat' claim)");
            return std::nullopt;
        }
    }

    // JTI (JWT ID)
    auto jti = getClaimValue(payload, "jti");
    if (jti) {
        claims.jti = *jti;
    }

    // Email
    auto email = getClaimValue(payload, config_.email_claim);
    if (email) {
        claims.email = *email;
    }

    // Email verified
    if (payload.has("email_verified") &&
        (payload["email_verified"].t() == crow::json::type::True ||
         payload["email_verified"].t() == crow::json::type::False)) {
        claims.email_verified = payload["email_verified"].b();
    }

    // Name
    auto name = getClaimValue(payload, "name");
    if (name) {
        claims.name = *name;
    }

    // Roles (from configurable path)
    auto roles = getClaimArray(payload, config_.role_claim_path.empty() ?
                                          config_.roles_claim :
                                          config_.role_claim_path);
    if (roles) {
        claims.roles = *roles;
    }

    // Groups
    auto groups = getClaimArray(payload, config_.groups_claim);
    if (groups) {
        claims.groups = *groups;
    }

    CROW_LOG_INFO << "Token validated successfully for user: " << claims.username;
    return claims;
}

std::optional<OIDCProviderMetadata> OIDCAuthHandler::getProviderMetadata() {
    return issuer_->discovery.getProviderMetadata(config_.issuer_url);
}

bool OIDCAuthHandler::isTokenExpired(const OIDCTokenClaims& claims) const {
    // system_clock, to match the epoch `exp` is expressed in.
    auto now = std::chrono::system_clock::now();
    auto skew = std::chrono::seconds(std::max(0, config_.clock_skew_seconds));
    return now > (claims.expires_at + skew);
}

bool OIDCAuthHandler::isTokenNotYetValid(const OIDCTokenClaims& claims) const {
    if (!claims.not_before) {
        return false;
    }
    auto now = std::chrono::system_clock::now();
    auto skew = std::chrono::seconds(std::max(0, config_.clock_skew_seconds));
    return (now + skew) < *claims.not_before;
}

bool OIDCAuthHandler::validateAudience(const OIDCTokenClaims& claims) const {
    if (!config_.allowed_audiences.empty()) {
        for (const auto& aud : claims.audience) {
            for (const auto& allowed : config_.allowed_audiences) {
                if (aud == allowed) {
                    return true;
                }
            }
        }
        logError("Token audience not in allowed list");
        return false;
    }

    // When allowed-audiences is omitted, fall back to verifying aud contains client-id when set.
    if (!config_.client_id.empty()) {
        for (const auto& aud : claims.audience) {
            if (aud == config_.client_id) {
                return true;
            }
        }
        logError("Token audience does not match configured client-id");
        return false;
    }

    return true;
}

std::optional<std::string> OIDCAuthHandler::cachedJwksUri() {
    // Requests run on several threads; the first ones race to fill this (#289).
    // The discovery fetch runs under the lock, so it happens once.
    // The cache is the issuer's, so handlers for other settings of the same
    // issuer wait here too instead of discovering again.
    std::lock_guard<std::mutex> lock(issuer_->metadata_mutex);
    if (!issuer_->metadata) {
        const auto now = std::chrono::steady_clock::now();
        if (issuer_->discovery_cooldown_until != std::chrono::steady_clock::time_point{} &&
            now < issuer_->discovery_cooldown_until) {
            return std::nullopt;
        }
        issuer_->metadata = getProviderMetadata();
        if (!issuer_->metadata) {
            if (issuer_->discovery_cooldown > std::chrono::milliseconds::zero()) {
                issuer_->discovery_cooldown_until =
                    std::chrono::steady_clock::now() + issuer_->discovery_cooldown;
            } else {
                issuer_->discovery_cooldown_until = {};
            }
            return std::nullopt;
        }
        issuer_->discovery_cooldown_until = {};
    }
    return issuer_->metadata->jwks_uri;
}

bool OIDCAuthHandler::refreshJWKS() {
    const auto jwks_uri = cachedJwksUri();
    return jwks_uri && issuer_->jwks.refreshJWKS(*jwks_uri);
}

std::string OIDCAuthHandler::extractTokenFromHeader(const std::string& auth_header) {
    const std::string bearer_prefix = "Bearer ";
    if (auth_header.find(bearer_prefix) == 0) {
        return auth_header.substr(bearer_prefix.length());
    }
    return auth_header;
}

std::optional<DecodedJWT> DecodedJWT::Decode(const std::string& token) {
    const size_t first_dot = token.find('.');
    if (first_dot == std::string::npos || first_dot == 0) {
        return std::nullopt;
    }
    const size_t second_dot = token.find('.', first_dot + 1);
    if (second_dot == std::string::npos || second_dot == first_dot + 1 ||
        token.find('.', second_dot + 1) != std::string::npos) {
        return std::nullopt;
    }

    // base64decode accepts the URL alphabet and missing padding.
    const std::string header_json =
        crow::utility::base64decode(token.substr(0, first_dot));
    const std::string payload_json =
        crow::utility::base64decode(token.substr(first_dot + 1, second_dot - first_dot - 1));

    // load() copies the text into a buffer the returned root owns. The roots
    // are MOVED into the result; a copy would not own that buffer.
    crow::json::rvalue header = crow::json::load(header_json);
    crow::json::rvalue payload = crow::json::load(payload_json);
    if (!header || header.t() != crow::json::type::Object ||
        !payload || payload.t() != crow::json::type::Object) {
        return std::nullopt;
    }
    return DecodedJWT(std::move(header), std::move(payload));
}

std::optional<DecodedJWT> OIDCAuthHandler::decodeJWT(const std::string& token) {
    try {
        auto decoded = DecodedJWT::Decode(token);
        if (!decoded) {
            logError("Invalid JWT format");
        }
        return decoded;
    } catch (const std::exception& e) {
        logError("JWT decode error: " + std::string(e.what()));
        return std::nullopt;
    }
}

std::optional<std::string> OIDCAuthHandler::getClaimValue(
    const crow::json::rvalue& payload,
    const std::string& claim_path) {

    try {
        auto node = resolveClaimNode(payload, claim_path);
        if (!node) {
            return std::nullopt;
        }
        if (node->t() == crow::json::type::String) {
            return node->s();
        }
        return std::nullopt;
    } catch (const std::exception& e) {
        CROW_LOG_DEBUG << "Error extracting claim '" << claim_path << "': " << e.what();
        return std::nullopt;
    }
}

std::optional<std::vector<std::string>> OIDCAuthHandler::getClaimArray(
    const crow::json::rvalue& payload,
    const std::string& claim_path) {

    try {
        auto node = resolveClaimNode(payload, claim_path);
        if (!node) {
            return std::nullopt;
        }
        std::vector<std::string> result;
        if (node->t() == crow::json::type::List) {
            for (const auto& item : *node) {
                if (item.t() == crow::json::type::String) {
                    result.push_back(item.s());
                }
            }
            return result;
        } else if (node->t() == crow::json::type::String) {
            // Single value treated as array of one
            result.push_back(node->s());
            return result;
        }
        return std::nullopt;
    } catch (const std::exception& e) {
        CROW_LOG_DEBUG << "Error extracting array claim '" << claim_path << "': " << e.what();
        return std::nullopt;
    }
}

bool OIDCAuthHandler::verifySignature(
    const std::string& token_to_verify,
    JwsAlgorithm algorithm,
    const JWKSKey& key) {

    // DecodedJWT::Decode already insisted on exactly three segments.
    const size_t second_dot = token_to_verify.rfind('.');
    if (second_dot == std::string::npos) {
        return false;
    }
    try {
        const std::string signature =
            crow::utility::base64decode(token_to_verify.substr(second_dot + 1));
        return VerifyJwsSignature(algorithm, key, token_to_verify.substr(0, second_dot), signature);
    } catch (const std::exception& e) {
        logError("Exception during signature verification: " + std::string(e.what()));
        return false;
    }
}

void OIDCAuthHandler::logError(const std::string& error) const {
    CROW_LOG_WARNING << "OIDC error: " << error;
    if (error_callback_) {
        error_callback_(error);
    }
}

std::optional<OIDCAuthHandler::TokenResponse> OIDCAuthHandler::getClientCredentialsToken(
    const std::vector<std::string>& scopes) {

    CROW_LOG_DEBUG << "Getting access token using client credentials flow";

    // Ensure client credentials are configured
    if (config_.client_id.empty() || config_.client_secret.empty()) {
        logError("Client credentials not configured");
        return std::nullopt;
    }

    // Ensure client credentials flow is enabled
    if (!config_.enable_client_credentials) {
        logError("Client credentials flow is not enabled");
        return std::nullopt;
    }

    // Get provider metadata to find token endpoint
    auto metadata = getProviderMetadata();
    if (!metadata || metadata->token_endpoint.empty()) {
        logError("Cannot determine token endpoint for client credentials exchange");
        return std::nullopt;
    }

    // Use provided scopes or fall back to config scopes
    auto request_scopes = scopes.empty() ? config_.scopes : scopes;

    // Exchange credentials for token
    return exchangeClientCredentials(metadata->token_endpoint, request_scopes);
}

std::optional<OIDCAuthHandler::TokenResponse> OIDCAuthHandler::refreshAccessToken(
    const std::string& refresh_token,
    const std::vector<std::string>& scopes) {

    CROW_LOG_DEBUG << "Refreshing access token";

    if (refresh_token.empty()) {
        logError("Refresh token is empty");
        return std::nullopt;
    }

    if (!config_.enable_refresh_tokens) {
        logError("Refresh token flow is not enabled");
        return std::nullopt;
    }

    // Get provider metadata
    auto metadata = getProviderMetadata();
    if (!metadata || metadata->token_endpoint.empty()) {
        logError("Cannot determine token endpoint for token refresh");
        return std::nullopt;
    }

    // TODO: Phase 2 - Implement refresh token grant
    // For now, return nullopt to indicate not yet implemented
    CROW_LOG_INFO << "Token refresh not fully implemented yet (requires HTTP client)";
    return std::nullopt;
}

std::optional<OIDCAuthHandler::TokenResponse> OIDCAuthHandler::exchangeClientCredentials(
    const std::string& token_endpoint,
    const std::vector<std::string>& scopes) {

    CROW_LOG_DEBUG << "Exchanging client credentials at: " << token_endpoint;

    // Validate required credentials
    if (config_.client_id.empty() || config_.client_secret.empty()) {
        logError("Client credentials missing: client_id or client_secret");
        return std::nullopt;
    }

    // Build form data for token request
    std::ostringstream form_data_stream;
    form_data_stream << "grant_type=client_credentials";
    form_data_stream << "&client_id=" << urlFormEncode(config_.client_id);
    form_data_stream << "&client_secret=" << urlFormEncode(config_.client_secret);

    // Add scopes if provided
    std::vector<std::string> request_scopes = scopes;
    if (request_scopes.empty()) {
        request_scopes = config_.scopes;
    }

    if (!request_scopes.empty()) {
        std::ostringstream scope_stream;
        for (size_t i = 0; i < request_scopes.size(); ++i) {
            if (i > 0) scope_stream << " ";
            scope_stream << request_scopes[i];
        }
        form_data_stream << "&scope=" << urlFormEncode(scope_stream.str());
    }

    std::string form_data = form_data_stream.str();

    // Make HTTP POST request to token endpoint
    auto response = HTTPClient::post_form(token_endpoint, form_data);
    if (!response) {
        logError("Failed to POST to token endpoint: " + token_endpoint);
        return std::nullopt;
    }

    // Check HTTP status
    if (response->status_code != 200) {
        logError("Token endpoint returned status " + std::to_string(response->status_code));
        CROW_LOG_DEBUG << "Token endpoint returned non-200 response ("
                       << response->body.size() << " bytes, body redacted)";
        return std::nullopt;
    }

    // Parse token response
    auto token_response = parseTokenResponse(response->body);
    if (!token_response) {
        logError("Failed to parse token endpoint response");
        return std::nullopt;
    }

    CROW_LOG_INFO << "Successfully obtained access token via client credentials flow";
    return token_response;
}

std::optional<OIDCAuthHandler::TokenResponse> OIDCAuthHandler::parseTokenResponse(
    const std::string& json_content) {

    try {
        auto json = crow::json::load(json_content);

        if (!json.has("access_token")) {
            logError("Token response missing 'access_token' field");
            return std::nullopt;
        }

        TokenResponse response;
        response.access_token = json["access_token"].s();

        // Optional fields
        if (json.has("token_type")) {
            response.token_type = json["token_type"].s();
        }

        if (json.has("expires_in")) {
            response.expires_in = json["expires_in"].i();
        }

        if (json.has("scope")) {
            response.scope = json["scope"].s();
        }

        if (json.has("refresh_token")) {
            response.refresh_token = json["refresh_token"].s();
        }

        CROW_LOG_DEBUG << "Token response parsed successfully";
        return response;

    } catch (const std::exception& e) {
        logError("Error parsing token response: " + std::string(e.what()));
        return std::nullopt;
    }
}

} // namespace flapi
