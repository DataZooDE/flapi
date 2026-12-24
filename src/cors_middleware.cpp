#include "cors_middleware.hpp"

#include "config_manager.hpp"
#include "flapi_app.hpp"

namespace flapi {

void FlapiCorsMiddleware::initialize(std::shared_ptr<ConfigManager> config_manager) {
    if (!config_manager) {
        allow_origins_.clear();
        allow_headers_.clear();
        allow_methods_.clear();
        auth_enabled_ = false;
        reject_disallowed_ = false;
        return;
    }
    const auto& cors = config_manager->getCorsConfig();
    allow_origins_ = cors.allow_origins;
    allow_headers_ = cors.allow_headers;
    allow_methods_ = cors.allow_methods;
    reject_disallowed_ = cors.reject_disallowed_origins;

    bool any_auth = config_manager->isAuthEnabled() || config_manager->getMCPConfig().auth.enabled;
    const auto endpoint_table = config_manager->getEndpoints();
    for (const auto& endpoint : *endpoint_table) {
        any_auth = any_auth || endpoint.auth.enabled;
    }
    auth_enabled_ = any_auth;
}

bool FlapiCorsMiddleware::isDashboardAsset(const crow::request& req) {
    return req.method == crow::HTTPMethod::Get && req.url.rfind("/ui-assets/", 0) == 0;
}

bool FlapiCorsMiddleware::isPreflight(const crow::request& req) {
    return req.method == crow::HTTPMethod::Options &&
           req.headers.find("Access-Control-Request-Method") != req.headers.end();
}

void FlapiCorsMiddleware::rejectOriginsExcept(std::vector<std::string> origins) {
    allow_origins_ = std::move(origins);
    reject_disallowed_ = true;
}

void FlapiCorsMiddleware::before_handle(crow::request& req, crow::response& res, context& /*ctx*/) {
    // Without reject-disallowed-origins the policy applies on the response only:
    // the browser withholds it, but the request has run.
    if (!reject_disallowed_ || isDashboardAsset(req) || policy_.isOriginAdmitted(req.get_header_value("Origin"), allow_origins_)) {
        return;
    }
    res.code = 403;
    res.set_header("Content-Type", "text/plain");
    res.body = "Origin not allowed";
    res.end();
}

void FlapiCorsMiddleware::after_handle(crow::request& req, crow::response& res, context& /*ctx*/) {
    // An MCP host shows a dashboard in a sandboxed frame, whose origin is `null`:
    // no allowlist can name it. The renderer's files are the same for everyone,
    // so any origin may read them - without credentials.
    if (isDashboardAsset(req)) {
        res.headers.erase("Access-Control-Allow-Credentials");
        res.set_header("Access-Control-Allow-Origin", CorsPolicy::kWildcard);
        return;
    }

    std::string request_origin;
    auto it = req.headers.find("Origin");
    if (it != req.headers.end()) {
        request_origin = it->second;
    }

    // Rejecting with an empty list allows no origin; the historic "*" for an
    // empty list must not come back on the response.
    const auto resolved = reject_disallowed_ && allow_origins_.empty()
                              ? std::nullopt
                              : policy_.resolveAllowedOrigin(request_origin, allow_origins_);
    if (!resolved.has_value()) {
        // No CORS header - the browser blocks cross-origin access. Crow's own CORS
        // handler may already have set its wildcard defaults on this response, which
        // would hand a disallowed origin `Access-Control-Allow-Origin: *`; take them off.
        res.headers.erase("Access-Control-Allow-Origin");
        res.headers.erase("Access-Control-Allow-Headers");
        res.headers.erase("Access-Control-Allow-Methods");
        res.headers.erase("Access-Control-Allow-Credentials");
        res.headers.erase("Access-Control-Max-Age");
        return;
    }

    // Overwrite any value Crow's CORSHandler may already have set. The
    // built-in handler keeps a static origin string (defaults to "*") and
    // applies it without inspecting the request's Origin header — when an
    // operator configures `cors.allow-origins`, the per-request value
    // resolved here must take precedence so a non-allowlisted Origin does
    // not see "*" echoed back.
    res.set_header("Access-Control-Allow-Origin", *resolved);
    if (*resolved != CorsPolicy::kWildcard) {
        // The answer depends on the request's Origin: a cache that stored it
        // for one origin must not serve it to another.
        res.add_header("Vary", "Origin");
    }

    if (isPreflight(req)) {
        res.set_header("Access-Control-Allow-Methods", policy_.resolveAllowMethods(allow_methods_));
        res.set_header("Access-Control-Allow-Headers",
                       policy_.resolveAllowHeaders(allow_headers_,
                                                   req.get_header_value("Access-Control-Request-Headers"),
                                                   auth_enabled_));
        res.set_header("Access-Control-Max-Age", std::to_string(CorsPolicy::kPreflightMaxAgeSeconds));
    }
}

} // namespace flapi

// Crow answers OPTIONS inside handle_initial, which its connection calls as soon
// as the request LINE is parsed - before any header has been read (crow/parser.h
// on_url -> http_connection.h handle_url). The middlewares then ran on a request
// with no headers at all: a preflight's `Origin` and `Access-Control-Request-*`
// were invisible, and every allowlisted preflight was answered 204 without a
// single Access-Control-Allow-* header, so browsers blocked every authenticated
// or JSON cross-origin call.
//
// For OPTIONS, handle_initial now only DEFERS: it returns a placeholder route so
// the connection reads the headers and runs the middlewares as for any other
// request, and handle() then produces Crow's own answer (204 + Allow, or 404).
// Every other method goes to Crow's router unchanged.
namespace {
constexpr std::size_t kDeferredOptionsRule = static_cast<std::size_t>(-1);
}  // namespace

template<>
std::unique_ptr<crow::routing_handle_result> flapi::FlapiApp::handle_initial(crow::request& req,
                                                                              crow::response& res) {
    if (req.method != crow::HTTPMethod::Options) {
        return router_.handle_initial(req, res);
    }
    return std::make_unique<crow::routing_handle_result>(
        kDeferredOptionsRule, std::vector<std::size_t>(), crow::routing_params(), crow::HTTPMethod::Options);
}

template<>
void flapi::FlapiApp::handle(crow::request& req, crow::response& res,
                             std::unique_ptr<crow::routing_handle_result>& found) {
    if (found->method != crow::HTTPMethod::Options || found->rule_index != kDeferredOptionsRule) {
        router_.handle<self_t>(req, res, *found);
        return;
    }
    // Crow's built-in OPTIONS answer, computed now that the request is complete.
    crow::response answer;
    router_.handle_initial(req, answer);
    res.code = answer.code;
    const auto allow = crow::get_header_value(answer.headers, "Allow");
    if (!allow.empty()) {
        res.set_header("Allow", allow);
    }
    res.end();
}
