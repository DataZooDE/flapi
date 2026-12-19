#include "include/mcp_auth_handler.hpp"
#include "auth_middleware.hpp"
#include "auth_params.hpp"
#include <crow/logging.h>
#include <crow/utility.h>
#include <jwt-cpp/jwt.h>
#include "bearer_jwt_verifier.hpp"
#include <sstream>

namespace flapi {

MCPAuthHandler::MCPAuthHandler(std::shared_ptr<ConfigManager> config_manager)
    : config_manager_(config_manager) {}

std::optional<MCPSession::AuthContext> MCPAuthHandler::authenticate(const crow::request& req) {
    const auto& mcp_auth = config_manager_->getMCPConfig().auth;
    if (!mcp_auth.enabled) {
        return std::nullopt;
    }

    auto auth_header = req.get_header_value("Authorization");
    if (auth_header.empty()) {
        CROW_LOG_DEBUG << "MCP auth required but no Authorization header provided";
        return std::nullopt;
    }

    std::optional<MCPSession::AuthContext> authenticated;
    if (mcp_auth.type == "basic") {
        authenticated = authenticateBasic(auth_header);
    } else if (mcp_auth.type == "bearer") {
        authenticated = authenticateBearer(auth_header);
    } else if (mcp_auth.type == "oidc") {
        authenticated = authenticateOIDC(auth_header);
    } else {
        CROW_LOG_WARNING << "Unknown MCP auth type: " << mcp_auth.type;
        return std::nullopt;
    }

    // An identity with a control character, or a role containing a comma, is
    // refused, as on REST (AuthMiddleware). See auth_params.hpp.
    if (authenticated) {
        if (const char* refusal =
                IdentityRefusal(authenticated->username, authenticated->email, authenticated->roles)) {
            CROW_LOG_WARNING << "MCP " << mcp_auth.type << " authentication refused: " << refusal;
            return std::nullopt;
        }
    }
    return authenticated;
}

bool MCPAuthHandler::methodRequiresAuth(const std::string& method) const {
    const auto& mcp_auth = config_manager_->getMCPConfig().auth;
    if (!mcp_auth.enabled) {
        return false;
    }

    // Check method-specific override
    auto it = mcp_auth.methods.find(method);
    if (it != mcp_auth.methods.end()) {
        return it->second.required;
    }

    // Default: require auth if protocol auth enabled
    return true;
}

bool MCPAuthHandler::authorizeMethod(
    const std::string& method,
    const std::optional<MCPSession::AuthContext>& auth_context) const {

    if (!methodRequiresAuth(method)) {
        return true;  // Method doesn't require auth
    }

    // Method requires auth - check if session is authenticated
    return auth_context && auth_context->authenticated;
}

std::optional<MCPSession::AuthContext> MCPAuthHandler::authenticateBasic(
    const std::string& auth_header) {

    const auto parsed = AuthMiddleware::parseBasicHeader(auth_header);
    if (!parsed) {
        CROW_LOG_DEBUG << "Invalid Basic auth header";
        return std::nullopt;
    }

    const auto& mcp_auth = config_manager_->getMCPConfig().auth;
    const auto principal =
        AuthMiddleware::authenticateBasicUsers(parsed->first, parsed->second, mcp_auth.users);
    if (!principal) {
        CROW_LOG_WARNING << "MCP Basic authentication failed for user: " << parsed->first;
        return std::nullopt;
    }

    MCPSession::AuthContext ctx;
    ctx.authenticated = true;
    ctx.username = principal->username;
    ctx.roles = principal->roles;
    ctx.auth_type = "basic";
    ctx.auth_time = std::chrono::steady_clock::now();
    CROW_LOG_INFO << "MCP Basic authentication successful for user: " << ctx.username;
    return ctx;
}

std::optional<MCPSession::AuthContext> MCPAuthHandler::authenticateBearer(
    const std::string& auth_header) {

    const auto& mcp_auth = config_manager_->getMCPConfig().auth;
    BearerVerifyConfig verify_cfg{
        mcp_auth.jwt_secret,
        mcp_auth.jwt_issuer,
        mcp_auth.allowed_audiences,
        mcp_auth.require_exp,
    };
    const auto principal = AuthMiddleware::authenticateBearerHeader(auth_header, verify_cfg, "MCP");
    if (!principal) {
        return std::nullopt;
    }

    MCPSession::AuthContext ctx;
    ctx.authenticated = true;
    ctx.username = principal->username;
    ctx.email = principal->email;
    ctx.roles = principal->roles;
    ctx.auth_type = "bearer";
    ctx.auth_time = std::chrono::steady_clock::now();

    CROW_LOG_INFO << "MCP Bearer token authentication successful for user: " << ctx.username;
    return ctx;
}

std::shared_ptr<OIDCAuthHandler> MCPAuthHandler::getOIDCHandler(const OIDCConfig& oidc_config) {
    return oidc_handlers.getOrCreate(oidc_config);
}

std::optional<MCPSession::AuthContext> MCPAuthHandler::authenticateOIDC(
    const std::string& auth_header) {

    if (auth_header.rfind("Bearer ", 0) != 0) {
        CROW_LOG_DEBUG << "MCP OIDC: Authorization header does not start with 'Bearer '";
        return std::nullopt;
    }

    // Ensure MCP auth has OIDC configuration
    const auto& mcp_auth = config_manager_->getMCPConfig().auth;
    if (!mcp_auth.oidc) {
        CROW_LOG_WARNING << "MCP OIDC authentication requested but no OIDC config present";
        return std::nullopt;
    }

    auto oidc_handler = getOIDCHandler(*mcp_auth.oidc);
    const auto principal = AuthMiddleware::authenticateOIDCHeader(auth_header, oidc_handler);
    if (!principal) {
        CROW_LOG_DEBUG << "MCP OIDC token validation failed";
        return std::nullopt;
    }

    MCPSession::AuthContext ctx;
    ctx.authenticated = true;
    ctx.username = principal->username;
    ctx.email = principal->email;
    ctx.roles = principal->roles;
    ctx.auth_type = "oidc";
    ctx.auth_time = std::chrono::steady_clock::now();
    ctx.bound_token_jti = principal->jti;
    ctx.token_expires_at = principal->expires_at;

    CROW_LOG_INFO << "MCP OIDC authentication successful for user: " << ctx.username;
    return ctx;
}

} // namespace flapi
