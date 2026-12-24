#include "mcp_route_handlers.hpp"
#include "mcp_constants.hpp"
#include "template_secrets.hpp"
#include "request_context.hpp"
#include "trace_context.hpp"
#include "in_flight_registry.hpp"
#include "cors_policy.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <deque>
#include <unordered_set>
#include "json_utils.hpp"
#include "arrow_metrics.hpp"
#include "mcp_authorization_policy.hpp"
#include "mcp_schema_builder.hpp"
#include "mcp_header_validation.hpp"
#include "query_executor.hpp"
#include "dashboard_loader.hpp"
#include "dashboard_fallback.hpp"
#include <iostream>
#include <thread>
#include <sstream>
#include <optional>

namespace flapi {

// ========== Helper function implementations ==========

MCPResponse MCPRouteHandlers::initResponse(const MCPRequest& request) {
    MCPResponse response;
    response.id = request.id;
    return response;
}

void MCPRouteHandlers::setPermissionDenied(MCPResponse& response,
                                           const crow::request& http_req,
                                           const std::string& message) const {
    response.error = jsonRpcError(-32000, message);
    response.http_status = 403;
    response.www_authenticate = buildWwwAuthenticate(http_req, /*insufficient_scope=*/true);
}

std::string MCPRouteHandlers::taskPrincipalOf(const crow::request& http_req) const {
    const McpPrincipal p = principalOf(http_req);
    return p.subject.empty() ? std::string("anonymous") : p.subject;
}

std::vector<DashboardConfig> MCPRouteHandlers::getVisibleDashboards(const crow::request& http_req) const {
    std::vector<DashboardConfig> visible;
    if (!config_manager_) {
        return visible;
    }
    const auto dashboards = config_manager_->liveDashboardsSnapshot();
    if (!dashboards || dashboards->empty()) {
        return visible;
    }
    const bool mcp_auth_enabled = config_manager_->getMCPConfig().auth.enabled;
    if (host_authorizes_calls_ || !mcp_auth_enabled) {
        return *dashboards;
    }
    const McpPrincipal principal = principalOf(http_req);
    MCPAuthorizationPolicy policy;
    for (const auto& d : *dashboards) {
        if (policy.authorizeRoles(d.allowed_roles, "Dashboard '" + d.id + "'", principal.roles, true).allowed) {
            visible.push_back(d);
        }
    }
    return visible;
}

bool MCPRouteHandlers::isSseSupported() const {
    if (registered_app_ && registered_app_->ssl_used()) {
        return false;
    }
    if (config_manager_ && config_manager_->getHttpsConfig().enabled) {
        return false;
    }
    return true;
}

bool MCPRouteHandlers::extractRequiredStringParam(const crow::json::wvalue& params,
                                                   const std::string& param_name,
                                                   std::string& out_value,
                                                   MCPResponse& response) const {
    // Check if parameter exists
    if (params.count(param_name) == 0) {
        response.error = jsonRpcError(-32602, "Invalid params: missing " + param_name);
        return false;
    }

    auto param_value = params[param_name];

    // Check for null
    if (JsonUtils::isNull(param_value)) {
        response.error = jsonRpcError(-32602, "Invalid params: " + param_name + " cannot be null");
        return false;
    }

    // Extract string value
    if (JsonUtils::isString(param_value)) {
        out_value = JsonUtils::extractString(param_value);
    } else {
        out_value = param_value.dump();
    }

    return true;
}

void MCPRouteHandlers::setCallAuthorizer(McpCallAuthorizer authorizer, bool only_authorization) {
    call_authorizer_ = std::move(authorizer);
    // Without an authorizer there is no one to hand the decision to.
    host_authorizes_calls_ = only_authorization && static_cast<bool>(call_authorizer_);
    if (tool_handler_) {
        tool_handler_->setRoleChecks(!host_authorizes_calls_);
    }
}

void MCPRouteHandlers::setCallFinished(McpCallFinished callback) {
    call_finished_ = std::move(callback);
}

void MCPRouteHandlers::setAuthFailed(McpAuthFailed callback) {
    auth_failed_ = std::move(callback);
}

void MCPRouteHandlers::setPublicToolError(
    std::function<std::string(const std::string&, const std::string&)> publisher) {
    if (tool_handler_) {
        tool_handler_->setPublicToolError(std::move(publisher));
    }
}

void MCPRouteHandlers::setListFilter(McpListFilter filter) {
    list_filter_ = std::move(filter);
}

void MCPRouteHandlers::setTaskHooks(McpTaskHooksFactory factory) {
    task_hooks_ = std::move(factory);
}

void MCPRouteHandlers::setHostUiHooks(McpUiAppsProvider apps_provider,
                                      McpUiResourceProvider resource_provider,
                                      McpToolUiUriResolver tool_ui_resolver) {
    ui_apps_provider_ = std::move(apps_provider);
    ui_resource_provider_ = std::move(resource_provider);
    tool_ui_uri_resolver_ = std::move(tool_ui_resolver);
}

std::optional<std::string> MCPRouteHandlers::resolveToolUiResourceUri(const EndpointConfig* endpoint) const {
    if (!endpoint) {
        return std::nullopt;
    }
    if (tool_ui_uri_resolver_) {
        try {
            if (auto resolved = tool_ui_uri_resolver_(*endpoint); resolved && !resolved->empty()) {
                return resolved;
            }
        } catch (const std::exception& e) {
            CROW_LOG_ERROR << "the host's MCP tool UI resolver failed: " << e.what();
        } catch (...) {
            CROW_LOG_ERROR << "the host's MCP tool UI resolver failed";
        }
    }
    if (endpoint->mcp_tool && !endpoint->mcp_tool->ui_resource.empty()) {
        return endpoint->mcp_tool->ui_resource;
    }
    return std::nullopt;
}

std::string MCPRouteHandlers::attachToolUiMeta(const std::string& result_json, const std::string& ui_uri) {
    if (ui_uri.empty()) {
        return result_json;
    }
    auto parsed = crow::json::load(result_json);
    if (!parsed || parsed.t() != crow::json::type::Object) {
        return result_json;
    }
    crow::json::wvalue out(parsed);
    out["_meta"]["ui"]["resourceUri"] = ui_uri;
    return out.dump();
}

std::optional<std::string> MCPRouteHandlers::authorizeMCPEntity(
    const crow::request& http_req,
    const std::optional<std::vector<std::string>>& allowed_roles,
    const std::string& entity_label) const
{
    // The embedding host authorized this call already and decides alone
    // (flapi::Embedder::Options::host_authorizes_mcp_calls).
    if (host_authorizes_calls_) {
        return std::nullopt;
    }
    const bool mcp_auth_enabled = config_manager_ && config_manager_->getMCPConfig().auth.enabled;

    // Demo mode (auth disabled): the startup auditor already warns; keep the
    // open-by-default behaviour so first-run experiences are unaffected.
    if (!mcp_auth_enabled) {
        return std::nullopt;
    }

    std::vector<std::string> user_roles;
    if (auth_handler_) {
        auto auth_context = auth_handler_->authenticate(http_req);
        if (auth_context) {
            user_roles = auth_context->roles;
        }
    }

    MCPAuthorizationPolicy policy;
    auto decision = policy.authorizeRoles(allowed_roles, entity_label, user_roles, mcp_auth_enabled);
    if (decision.allowed) {
        return std::nullopt;
    }
    return decision.reason;
}

bool MCPRouteHandlers::applyPagination(const MCPRequest& request, size_t total,
                                       size_t& out_offset, size_t& out_count,
                                       std::string& out_next_cursor, MCPResponse& response) const {
    out_offset = 0;
    out_count = total;
    out_next_cursor.clear();

    const int page_size = config_manager_->getMCPConfig().page_size;
    const uint64_t gen = entity_generation_.load(std::memory_order_relaxed);

    // Decode an incoming cursor if present. The cursor is base64 of
    // {"kind":<method>,"offset":N,"gen":G}. A mismatched generation, a cursor
    // minted for a different list method, a malformed cursor, or out-of-range
    // fields are all a client error (-32602) — never silently paged over.
    size_t offset = 0;
    auto params = crow::json::load(request.params.dump());
    if (params && params.has("cursor") && params["cursor"].t() == crow::json::type::String) {
        std::string decoded = crow::utility::base64decode(params["cursor"].s());
        auto cur = crow::json::load(decoded);
        // offset and gen must be present, non-negative integers; kind must match
        // the current method so a tools/list cursor can't page resources/list.
        const bool well_formed = cur
            && cur.has("offset") && cur["offset"].t() == crow::json::type::Number
            && cur.has("gen") && cur["gen"].t() == crow::json::type::Number
            && cur.has("kind") && cur["kind"].t() == crow::json::type::String;
        if (!well_formed || cur["offset"].i() < 0 || cur["gen"].i() < 0) {
            response.error = jsonRpcError(-32602, "Invalid pagination cursor");
            return false;
        }
        if (std::string(cur["kind"].s()) != request.method) {
            response.error = jsonRpcError(-32602,
                "Pagination cursor was issued for a different list method");
            return false;
        }
        if (static_cast<uint64_t>(cur["gen"].u()) != gen) {
            response.error = jsonRpcError(-32602,
                "Pagination cursor is stale (the list changed); restart from the first page");
            return false;
        }
        offset = static_cast<size_t>(cur["offset"].u());
    }

    if (offset > total) {
        offset = total;
    }
    out_offset = offset;

    // page_size <= 0 disables pagination: one page with everything, no cursor.
    if (page_size <= 0) {
        out_count = total - offset;
        return true;
    }

    const size_t remaining = total - offset;
    out_count = std::min(remaining, static_cast<size_t>(page_size));
    const size_t next_offset = offset + out_count;
    if (next_offset < total) {
        crow::json::wvalue cur;
        cur["kind"] = request.method;
        cur["offset"] = static_cast<uint64_t>(next_offset);
        cur["gen"] = static_cast<uint64_t>(gen);
        out_next_cursor = crow::utility::base64encode(cur.dump(), cur.dump().size());
    }
    return true;
}

std::optional<std::string> MCPRouteHandlers::validateMirroredHeaders(
    const crow::request& http_req, const MCPRequest& request) const {
    // MCP-Protocol-Version must be present and equal the _meta version.
    std::string proto = http_req.get_header_value("MCP-Protocol-Version");
    if (proto.empty()) {
        return std::string("Missing required MCP-Protocol-Version header");
    }
    if (!mcp::headerMatches(proto, request.meta_protocol_version)) {
        return std::string("MCP-Protocol-Version header does not match _meta protocolVersion");
    }

    // Mcp-Method must be present and equal the JSON-RPC method.
    std::string method_hdr = http_req.get_header_value("Mcp-Method");
    if (method_hdr.empty()) {
        return std::string("Missing required Mcp-Method header");
    }
    if (!mcp::headerMatches(method_hdr, request.method)) {
        return std::string("Mcp-Method header does not match the request method");
    }

    // Mcp-Name mirrors the primary target for name/uri-bearing methods.
    std::string expected_name;
    bool name_required = false;
    auto params = crow::json::load(request.params.dump());
    if (request.method == "tools/call" || request.method == "prompts/get") {
        name_required = true;
        if (params && params.has("name") && params["name"].t() == crow::json::type::String) {
            expected_name = params["name"].s();
        }
    } else if (request.method == "resources/read") {
        name_required = true;
        if (params && params.has("uri") && params["uri"].t() == crow::json::type::String) {
            expected_name = params["uri"].s();
        }
    }
    if (name_required) {
        std::string name_hdr = http_req.get_header_value("Mcp-Name");
        if (name_hdr.empty()) {
            return std::string("Missing required Mcp-Name header");
        }
        if (!mcp::headerMatches(name_hdr, expected_name)) {
            return std::string("Mcp-Name header does not match the request target");
        }
    }

    return std::nullopt;
}

namespace {

std::string trimAsciiWs(std::string_view sv) {
    size_t start = 0;
    while (start < sv.size() && (sv[start] == ' ' || sv[start] == '\t' || sv[start] == '\r' || sv[start] == '\n')) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && (sv[end - 1] == ' ' || sv[end - 1] == '\t' || sv[end - 1] == '\r' || sv[end - 1] == '\n')) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

std::string firstHeaderHop(const std::string& raw) {
    const auto comma = raw.find(',');
    return trimAsciiWs(comma == std::string::npos ? std::string_view(raw) : std::string_view(raw).substr(0, comma));
}

std::string validOriginScheme(const std::string& raw) {
    std::string lower = firstHeaderHop(raw);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (lower == "http" || lower == "https") {
        return lower;
    }
    return "";
}

bool isValidOriginHost(const std::string& host) {
    if (host.empty() || host.size() > 255) {
        return false;
    }
    for (unsigned char c : host) {
        const bool ok = std::isalnum(c) || c == '.' || c == ':' || c == '-' || c == '[' || c == ']';
        if (!ok) {
            return false;
        }
    }
    if (host.front() == '.' || host.back() == '.' || host.find("..") != std::string::npos) {
        return false;
    }
    if (host.front() == '[') {
        const auto close = host.find(']');
        if (close == std::string::npos || close == 1) {
            return false;
        }
        if (close + 1 < host.size()) {
            if (host[close + 1] != ':' || close + 2 >= host.size()) {
                return false;
            }
            for (size_t i = close + 2; i < host.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(host[i]))) {
                    return false;
                }
            }
        }
        return true;
    }
    if (host.find('[') != std::string::npos || host.find(']') != std::string::npos) {
        return false;
    }
    const auto colon = host.find(':');
    if (colon != std::string::npos) {
        if (colon == 0 || colon + 1 >= host.size() || host.find(':', colon + 1) != std::string::npos) {
            return false;
        }
        for (size_t i = colon + 1; i < host.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(host[i]))) {
                return false;
            }
        }
    }
    return true;
}

std::string sanitizeQuotedHeaderParam(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        if (c < 0x20 || c == 0x7f) {
            continue;
        }
        if (c == '"' || c == '\\') {
            out += '\\';
        }
        out += static_cast<char>(c);
    }
    return out;
}

bool hasAuthorizationCredentials(const crow::request& http_req) {
    // A scheme with nothing after it ("Bearer ", which a client sends when the
    // variable holding its token is empty) is no credential at all.
    const std::string header = http_req.get_header_value("Authorization");
    const auto space = header.find(' ');
    return space != std::string::npos && header.find_first_not_of(' ', space) != std::string::npos;
}

}  // namespace

std::string MCPRouteHandlers::deriveExternalOrigin(const crow::request& http_req) const {
    const bool https_enabled = config_manager_ && config_manager_->getHttpsConfig().enabled;
    std::string scheme = https_enabled ? "https" : "http";
    std::string host;

    const bool trusted_proxy = config_manager_ &&
        IsTrustedProxyIp(http_req.remote_ip_address, config_manager_->getHttpConfig().trusted_proxy_rules);

    if (trusted_proxy) {
        const std::string fwd_proto = validOriginScheme(http_req.get_header_value("X-Forwarded-Proto"));
        if (!fwd_proto.empty()) {
            scheme = fwd_proto;
        }
        const std::string fwd_host = firstHeaderHop(http_req.get_header_value("X-Forwarded-Host"));
        if (isValidOriginHost(fwd_host)) {
            host = fwd_host;
        }
    }

    if (host.empty()) {
        const std::string hdr_host = trimAsciiWs(http_req.get_header_value("Host"));
        if (isValidOriginHost(hdr_host)) {
            host = hdr_host;
        }
    }
    if (host.empty()) {
        host = "localhost:" + std::to_string(port_);
    }
    return scheme + "://" + host;
}

std::string MCPRouteHandlers::buildResourceMetadataUrl(const crow::request& http_req) const {
    // Prefer an explicit canonical URI; else derive the origin from trusted
    // forwarded headers or validated Host header.
    const auto& auth = config_manager_->getMCPConfig().auth;
    std::string origin;
    if (!auth.canonical_resource_uri.empty()) {
        origin = auth.canonical_resource_uri;
        // Strip any path so we can append the well-known path cleanly.
        auto scheme_end = origin.find("://");
        auto path_start = origin.find('/', scheme_end == std::string::npos ? 0 : scheme_end + 3);
        if (path_start != std::string::npos) {
            origin = origin.substr(0, path_start);
        }
    } else {
        origin = deriveExternalOrigin(http_req);
    }
    return origin + "/.well-known/oauth-protected-resource";
}

std::string MCPRouteHandlers::buildWwwAuthenticate(const crow::request& http_req, bool insufficient_scope) const {
    const auto& auth = config_manager_->getMCPConfig().auth;
    if (auth.type == "basic") {
        return "Basic realm=\"flAPI\"";
    }
    std::string value = "Bearer";
    // Point clients at the metadata document only when there is an OAuth/OIDC
    // authorization server to discover.
    if (auth.type == "oidc" && auth.oidc.has_value()) {
        value += " resource_metadata=\"" + sanitizeQuotedHeaderParam(buildResourceMetadataUrl(http_req)) + "\"";
    }
    if (insufficient_scope) {
        value += (value == "Bearer" ? " " : ", ");
        value += "error=\"insufficient_scope\"";
    }
    return value;
}

namespace {

// The JSON-RPC error of a refused MCP call. A request that SENT credentials
// which were refused (a bad or expired JWT, a wrong password) is told so in
// the words REST uses; "Authentication required" sent a client that had
// authenticated looking for a missing header. Built with wvalue so a method
// name cannot break out of the string.
std::string mcpAuthFailureError(const crow::request& http_req, const std::string& what) {
    const bool credentials_sent = hasAuthorizationCredentials(http_req);
    crow::json::wvalue err;
    err["code"] = -32000;
    err["message"] = credentials_sent ? std::string("The credentials sent were not accepted.")
                                      : "Authentication required for " + what;
    return err.dump();
}

// A successful tools/call result: the rows as a text block and, when they are
// JSON, as structuredContent too. The rows go in as the TEXT the tool handler
// produced (columns in SELECT/RETURNING order, shortest doubles); routing them
// through a wvalue scrambled the keys of every row object.
//
// B3: a tool with `response.max-rows` carries structuredContent.truncated, and when the cap cut
// its rows, `_meta: {truncated, max_rows}` on the text block - what a capped resources/read
// carries on its content item.
std::string toolSuccessResultJson(const std::string& result_text,
                                  const std::unordered_map<std::string, std::string>& metadata = {}) {
    const auto truncated_it = metadata.find(kTruncatedMetadataKey);
    const bool capped = truncated_it != metadata.end();
    const bool truncated = capped && truncated_it->second == "true";
    mcp::ContentResponse content_response;
    content_response.addText(result_text);
    crow::json::wvalue envelope = content_response.toJson();
    if (truncated) {
        envelope["content"][0]["_meta"]["truncated"] = true;
        const auto max_rows = metadata.find(kMaxRowsMetadataKey);
        if (max_rows != metadata.end()) {
            envelope["content"][0]["_meta"]["max_rows"] = static_cast<int64_t>(std::stoll(max_rows->second));
        }
    }
    std::string out = envelope.dump();
    const auto rows = crow::json::load(result_text);
    if (!rows) {
        return out;
    }
    std::string structured;
    if (rows.t() == crow::json::type::Object && rows.has("sampled") &&
        rows["sampled"].t() == crow::json::type::True) {
        // Sampled payload: keep `rows` as an empty array alongside summary
        // fields rather than nesting the summary object inside `rows`.
        structured = "{\"rows\":[],\"sampled\":true";
        if (rows.has("row_count")) {
            structured += ",\"row_count\":" + static_cast<std::string>(rows["row_count"]);
        }
        if (rows.has("columns") && rows["columns"].t() == crow::json::type::List) {
            crow::json::wvalue cols_w(rows["columns"]);
            structured += ",\"columns\":" + cols_w.dump();
        }
    } else {
        structured = "{\"rows\":" + result_text;
        if (rows.t() == crow::json::type::List) {
            structured += ",\"row_count\":" + std::to_string(rows.size());
        }
    }
    if (capped) {
        structured += truncated ? ",\"truncated\":true" : ",\"truncated\":false";
    }
    structured += '}';
    const auto close = out.find_last_of('}');
    return out.substr(0, close) + ",\"structuredContent\":" + structured + out.substr(close);
}

}  // namespace

// ========== End helper functions ==========

MCPRouteHandlers::MCPRouteHandlers(std::shared_ptr<ConfigManager> config_manager,
                                 std::shared_ptr<DatabaseManager> db_manager,
                                 std::shared_ptr<MCPSessionManager> session_manager,
                                 std::shared_ptr<MCPClientCapabilitiesDetector> capabilities_detector,
                                 std::unique_ptr<ConfigToolAdapter> config_tool_adapter,
                                 int port,
                                 bool persist_tasks)
    : config_manager_(config_manager), db_manager_(db_manager),
      session_manager_(session_manager), capabilities_detector_(capabilities_detector),
      config_tool_adapter_(std::move(config_tool_adapter)),
      alive_flag_(std::make_shared<std::atomic<bool>>(true)),
      sse_registry_(std::make_shared<SSEStreamRegistry>()),
      port_(port)
{
    CROW_LOG_INFO << "MCPRouteHandlers constructor called - initializing MCP server components";
    // Initialize tool handler
    try {
        tool_handler_ = std::make_unique<MCPToolHandler>(db_manager, config_manager);
        CROW_LOG_DEBUG << "MCPToolHandler initialized successfully";
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Failed to initialize MCPToolHandler: " << e.what();
        tool_handler_ = nullptr;
    }

    // Initialize the Tasks worker pool (MCP 2026-07-28 Tasks extension). When a
    // database manager is available, back the task store with a DuckDB table so
    // tasks survive a restart (durable only when duckdb.db_path is file-backed).
    {
        const auto& mcp_cfg = config_manager->getMCPConfig();
        MCPTaskManager::SqlExec sql_exec = nullptr;
        // persist_tasks false (flapi::Embedder::Options::persist_mcp_tasks):
        // tasks live in memory only, and nothing is written to the database.
        if (db_manager && persist_tasks) {
            auto dbm = db_manager;
            sql_exec = [dbm](const std::string& sql)
                -> std::vector<std::map<std::string, std::string>> {
                // executeQuery(string) returns rows only in `.data` (a JSON
                // array of objects); convert them to column->string maps.
                std::vector<std::map<std::string, std::string>> out;
                // with_pagination=false: never wrap DDL/DML (CREATE/INSERT/UPDATE)
                // or the recovery SELECT in a pagination subquery.
                auto qr = dbm->executeQuery(sql, {}, /*with_pagination=*/false);
                auto rows = crow::json::load(qr.data.dump());
                if (rows && rows.t() == crow::json::type::List) {
                    for (const auto& row : rows) {
                        if (row.t() != crow::json::type::Object) {
                            continue;
                        }
                        std::map<std::string, std::string> m;
                        for (const auto& key : row.keys()) {
                            const auto& v = row[key];
                            m[key] = (v.t() == crow::json::type::String)
                                ? std::string(v.s())
                                : crow::json::wvalue(v).dump();
                        }
                        out.push_back(std::move(m));
                    }
                }
                return out;
            };
        }
        task_manager_ = std::make_unique<MCPTaskManager>(
            static_cast<size_t>(mcp_cfg.tasks_workers > 0 ? mcp_cfg.tasks_workers : 1),
            static_cast<size_t>(mcp_cfg.tasks_queue_depth > 0 ? mcp_cfg.tasks_queue_depth : 32),
            std::move(sql_exec));
    }

    // Initialize MCP auth handler
    try {
        auth_handler_ = std::make_unique<MCPAuthHandler>(config_manager);
        CROW_LOG_DEBUG << "MCPAuthHandler initialized successfully";
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Failed to initialize MCPAuthHandler: " << e.what();
        auth_handler_ = nullptr;
    }

    // Initialize server info with default values (no separate MCP config needed)
    server_info_.name = "flapi-mcp-server";
    // The build version, as /health and --version report it; this was a
    // hard-coded "0.3.0" that no release had shipped for a long time.
    server_info_.version = FLAPI_VERSION;
    server_info_.protocol_version = "2025-11-25";

    // Initialize server capabilities with all available capabilities
    capabilities_.tools = {"tools", "resources"};
    capabilities_.resources = {"resources"};

    // Discover MCP entities from unified configuration
    // Note: This might fail if endpoints are not yet loaded. We'll retry later if needed.
    try {
        discoverMCPEntitiesImpl(/*notify_changes=*/false);
        CROW_LOG_DEBUG << "MCP entities discovered successfully: " << tool_definitions_.size() << " tools, " << resource_definitions_.size() << " resources";
    } catch (const std::exception& e) {
        CROW_LOG_WARNING << "Failed to discover MCP entities during construction: " << e.what();
        CROW_LOG_DEBUG << "Will retry MCP entity discovery when routes are registered";
    }

    if (config_manager_) {
        std::weak_ptr<std::atomic<bool>> alive_weak = alive_flag_;
        config_manager_->addEndpointsChangedListener([this, alive_weak]() {
            auto alive = alive_weak.lock();
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            onEndpointsChanged();
        });
    }

    CROW_LOG_INFO << "MCP Route Handlers initialized with " << tool_definitions_.size() << " tools and "
                  << resource_definitions_.size() << " resources";
    // No "ready at" line here: this runs before the port is known or bound.
    // APIServer::run announces the real host:port (and /mcp/jsonrpc) once the
    // listener is up.
    CROW_LOG_INFO << "Transport type: Streamable HTTP, URL ready to paste into MCP inspector tool";
}

namespace {

// A closed set of MCP method names, for anything that becomes a span name or a
// metric dimension. Everything outside it collapses to one bucket.
const char* knownMcpMethodOrUnknown(const std::string& method) {
    static const std::unordered_set<std::string> kKnown{
        "initialize", "initialized", "ping", "shutdown",
        "server/discover",
        "tools/list", "tools/call",
        "resources/list", "resources/read", "resources/templates/list",
        "resources/subscribe", "resources/unsubscribe",
        "prompts/list", "prompts/get",
        "logging/setLevel",
        "completion/complete",
        "tasks/get", "tasks/list", "tasks/cancel", "tasks/result",
        "notifications/initialized", "notifications/cancelled",
        "notifications/progress", "notifications/roots/list_changed",
        "sampling/createMessage", "roots/list", "elicitation/create",
    };
    return kKnown.count(method) > 0 ? method.c_str() : "<unknown>";
}

}  // namespace

namespace {

bool parseAcceptQValue(std::string_view raw, double& out_q) {
    const std::string trimmed = trimAsciiWs(raw);
    if (trimmed.empty()) {
        return false;
    }
    if (trimmed[0] != '0' && trimmed[0] != '1') {
        return false;
    }
    if (trimmed.size() > 1) {
        if (trimmed[1] != '.' || trimmed.size() > 5) {
            return false;
        }
        for (size_t i = 2; i < trimmed.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(trimmed[i]))) {
                return false;
            }
            if (trimmed[0] == '1' && trimmed[i] != '0') {
                return false;
            }
        }
    }
    out_q = std::stod(trimmed);
    return true;
}

bool acceptsEventStream(const std::string& accept_header) {
    // Parse comma-separated media ranges (RFC 9110 §12.5.1) while requiring an
    // explicit `text/event-stream` token (wildcards like `*/*` stay 405 per MCP
    // Streamable HTTP GET semantics). Rejects prefix matches like
    // `text/event-stream-extra` and explicit zero quality (`q=0`).
    bool saw_match = false;
    double best_q = 0.0;
    size_t pos = 0;
    while (pos <= accept_header.size()) {
        const size_t comma = accept_header.find(',', pos);
        const std::string_view item = (comma == std::string::npos)
            ? std::string_view(accept_header).substr(pos)
            : std::string_view(accept_header).substr(pos, comma - pos);

        const size_t first_semi = item.find(';');
        std::string media_type = trimAsciiWs(
            first_semi == std::string_view::npos ? item : item.substr(0, first_semi));
        std::transform(media_type.begin(), media_type.end(), media_type.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        if (media_type == "text/event-stream") {
            double q = 1.0;
            bool valid = true;
            if (first_semi != std::string_view::npos) {
                size_t p = first_semi + 1;
                while (p <= item.size()) {
                    const size_t next_semi = item.find(';', p);
                    const std::string_view param = (next_semi == std::string_view::npos)
                        ? item.substr(p)
                        : item.substr(p, next_semi - p);
                    const size_t eq = param.find('=');
                    if (eq != std::string_view::npos) {
                        std::string key = trimAsciiWs(param.substr(0, eq));
                        std::transform(key.begin(), key.end(), key.begin(),
                                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (key == "q") {
                            if (!parseAcceptQValue(param.substr(eq + 1), q)) {
                                valid = false;
                                break;
                            }
                        }
                    }
                    if (next_semi == std::string_view::npos) {
                        break;
                    }
                    p = next_semi + 1;
                }
            }
            if (valid) {
                if (!saw_match || q > best_q) {
                    best_q = q;
                }
                saw_match = true;
            }
        }

        if (comma == std::string::npos) {
            break;
        }
        pos = comma + 1;
    }
    return saw_match && best_q > 0.0;
}

class SSEConnectionStream final
    : public MCPRouteHandlers::SSEStreamBase,
      public std::enable_shared_from_this<SSEConnectionStream> {
public:
    static constexpr std::size_t kMaxOutboxFrames = 1;

    SSEConnectionStream(asio::io_context* io_ctx,
                        std::shared_ptr<FlapiTcpConnection> conn,
                        crow::response* res,
                        RequestContext* rc,
                        std::shared_ptr<MCPSessionManager> session_manager,
                        std::function<void(const std::shared_ptr<MCPRouteHandlers::SSEStreamBase>&)> on_closed)
        : io_ctx_(io_ctx),
          conn_(std::move(conn)),
          res_(res),
          rc_(rc),
          session_manager_(std::move(session_manager)),
          keepalive_timer_(*io_ctx),
          on_closed_(std::move(on_closed)) {}

    bool start(const std::string& session_id, std::string initial_payload) {
        std::weak_ptr<SSEConnectionStream> weak_self = weak_from_this();
        sub_id_ = session_manager_->subscribeSSE(
            session_id,
            [weak_self]() {
                if (auto self = weak_self.lock()) {
                    self->postDrain();
                }
            });
        if (sub_id_ == 0) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            outbox_.push_back(std::move(initial_payload));
        }
        asio::post(*io_ctx_, [self = shared_from_this()]() {
            self->startDisconnectWatch();
            self->scheduleKeepAlive();
            self->drainOnIoThread();
        });
        return true;
    }

    bool requestClose() override {
        if (!io_ctx_ || io_ctx_->stopped()) {
            return false;
        }
        asio::post(*io_ctx_, [self = shared_from_this()]() {
            self->closeOnIoThread();
        });
        return true;
    }

    void closeWithoutIo() override {
        std::function<void(const std::shared_ptr<MCPRouteHandlers::SSEStreamBase>&)> on_closed;
        MCPSessionManager::SSESubscriberId sub_to_remove = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_) {
                return;
            }
            closed_ = true;
            outbox_.clear();
            write_in_flight_ = false;
            sub_to_remove = sub_id_;
            sub_id_ = 0;
            res_ = nullptr;
            rc_ = nullptr;
            on_closed = std::move(on_closed_);
        }
        keepalive_timer_.cancel();
        if (session_manager_ && sub_to_remove != 0) {
            session_manager_->unsubscribeSSE(sub_to_remove);
        }
        crow::error_code ignored;
        conn_->socket().shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
        conn_->socket().close(ignored);
        if (on_closed) {
            on_closed(shared_from_this());
        }
    }

private:
    void postDrain() {
        asio::post(*io_ctx_, [self = shared_from_this()]() {
            self->drainOnIoThread();
        });
    }

    void drainOnIoThread() {
        bool can_pull = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_) {
                return;
            }
            can_pull = !write_in_flight_ && outbox_.size() < kMaxOutboxFrames;
        }
        if (session_manager_->isSSESubscriberClosed(sub_id_)) {
            closeOnIoThread();
            return;
        }
        if (can_pull) {
            if (auto frame = session_manager_->tryPopSSEEvent(sub_id_)) {
                std::lock_guard<std::mutex> lock(mu_);
                if (closed_) {
                    return;
                }
                outbox_.push_back(std::move(*frame));
            }
        }
        if (session_manager_->isSSESubscriberClosed(sub_id_)) {
            closeOnIoThread();
            return;
        }
        kickWriteOnIoThread();
    }

    void kickWriteOnIoThread() {
        std::shared_ptr<std::string> frame;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_ || write_in_flight_ || outbox_.empty()) {
                return;
            }
            write_in_flight_ = true;
            // Move the in-flight frame out of outbox_ into a ref-counted buffer
            // captured by the completion handler so closeOnIoThread() clearing
            // outbox_ can never free an active async_write buffer (V-01).
            frame = std::make_shared<std::string>(std::move(outbox_.front()));
            outbox_.pop_front();
        }
        asio::async_write(
            conn_->socket(),
            asio::buffer(*frame),
            [self = shared_from_this(), frame](const crow::error_code& ec, std::size_t) {
                self->onWriteComplete(ec);
            });
    }

    void onWriteComplete(const crow::error_code& ec) {
        if (ec) {
            closeOnIoThread();
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_) {
                return;
            }
            write_in_flight_ = false;
        }
        drainOnIoThread();
    }

    void scheduleKeepAlive() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_) {
                return;
            }
        }
        const auto interval = session_manager_->getSSEKeepAliveInterval();
        keepalive_timer_.expires_after(
            interval > std::chrono::milliseconds::zero()
                ? interval
                : MCPSessionManager::kDefaultSSEKeepAliveInterval);
        std::weak_ptr<SSEConnectionStream> weak_self = weak_from_this();
        keepalive_timer_.async_wait([weak_self](const crow::error_code& ec) {
            if (ec) {
                return;
            }
            if (auto self = weak_self.lock()) {
                self->onKeepAlive();
            }
        });
    }

    void onKeepAlive() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_) {
                return;
            }
            if (!write_in_flight_ && outbox_.empty()) {
                outbox_.push_back(": keepalive\n\n");
            }
        }
        kickWriteOnIoThread();
        scheduleKeepAlive();
    }

    void startDisconnectWatch() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_) {
                return;
            }
        }
        std::weak_ptr<SSEConnectionStream> weak_self = weak_from_this();
        conn_->socket().async_read_some(
            asio::buffer(read_buf_),
            [weak_self](const crow::error_code& ec, std::size_t) {
                auto self = weak_self.lock();
                if (!self) {
                    return;
                }
                if (ec) {
                    self->closeOnIoThread();
                    return;
                }
                self->startDisconnectWatch();
            });
    }

    void closeOnIoThread() {
        std::function<void(const std::shared_ptr<MCPRouteHandlers::SSEStreamBase>&)> on_closed;
        MCPSessionManager::SSESubscriberId sub_to_remove = 0;
        crow::response* res = nullptr;
        RequestContext* rc = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_) {
                return;
            }
            closed_ = true;
            outbox_.clear();
            write_in_flight_ = false;
            sub_to_remove = sub_id_;
            sub_id_ = 0;
            res = res_;
            res_ = nullptr;
            rc = rc_;
            rc_ = nullptr;
            on_closed = std::move(on_closed_);
        }
        keepalive_timer_.cancel();
        if (session_manager_ && sub_to_remove != 0) {
            session_manager_->unsubscribeSSE(sub_to_remove);
        }
        crow::error_code ignored;
        conn_->socket().shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
        conn_->socket().close(ignored);
        if (res) {
            res->code = 200;
            if (rc) {
                RequestContextScope::activate(rc);
            }
            res->end();
            if (rc) {
                RequestContextScope::clearIf(rc);
            }
        }
        if (on_closed) {
            on_closed(shared_from_this());
        }
    }

    asio::io_context* io_ctx_;
    std::shared_ptr<FlapiTcpConnection> conn_;
    crow::response* res_;
    RequestContext* rc_;
    std::shared_ptr<MCPSessionManager> session_manager_;
    MCPSessionManager::SSESubscriberId sub_id_ = 0;
    asio::steady_timer keepalive_timer_;
    std::array<char, 64> read_buf_{};
    std::mutex mu_;
    std::deque<std::string> outbox_;
    bool write_in_flight_ = false;
    bool closed_ = false;
    std::function<void(const std::shared_ptr<MCPRouteHandlers::SSEStreamBase>&)> on_closed_;
};

}  // namespace

MCPRouteHandlers::~MCPRouteHandlers() {
    shutdown();
}

void MCPRouteHandlers::shutdown() {
    if (alive_flag_) {
        alive_flag_->store(false, std::memory_order_release);
    }
    if (session_manager_) {
        session_manager_->shutdownSSE();
    }
    if (!sse_registry_) {
        return;
    }
    std::vector<std::shared_ptr<SSEStreamBase>> snapshot;
    {
        std::lock_guard<std::mutex> lock(sse_registry_->mu);
        sse_registry_->shutting_down = true;
        snapshot.reserve(sse_registry_->active_streams.size());
        for (const auto& s : sse_registry_->active_streams) {
            snapshot.push_back(s);
        }
    }
    std::size_t pending_close = 0;
    for (const auto& s : snapshot) {
        if (s->requestClose()) {
            ++pending_close;
        } else {
            s->closeWithoutIo();
        }
    }
    if (pending_close > 0) {
        std::unique_lock<std::mutex> lock(sse_registry_->mu);
        sse_registry_->cv.wait_for(lock, std::chrono::milliseconds(1000), [&] {
            return sse_registry_->active_streams.empty();
        });
    }
}

void MCPRouteHandlers::onEndpointsChanged() {
    ensureEntitiesFresh();
}

void MCPRouteHandlers::registerRoutes(flapi::FlapiApp& app, int port, bool service_routes,
                                      RequestOffloader offload) {
    port_ = port; // Update port if provided
    registered_app_ = &app;

    CROW_LOG_INFO << "Registering MCP routes with application...";
    CROW_LOG_INFO << "MCP Route Handlers registerRoutes called - tools: " << tool_definitions_.size() << ", resources: " << resource_definitions_.size();

    // MCP JSON-RPC endpoint (main protocol endpoint), registered below.
    const auto handle_jsonrpc = [this](const crow::request& req) -> crow::response {
            try {
                CROW_LOG_DEBUG << "MCP JSON-RPC route handler called";

                // MCP audits at the TOOL level (MCPToolHandler::executeToolImpl):
                // one JSON-RPC call per HTTP POST, and a line naming the tool is
                // far more useful than a "POST /mcp/jsonrpc" line. Suppressing the
                // HTTP-level line here also keeps protocol chatter (initialize,
                // tools/list) out of the audit log, which is the behaviour MCP has
                // always had.
                //
                // Suppression NEVER applies to a denial. RequestContextMiddleware
                // overrides it for 401/403/429, because a request rejected before
                // the tool handler runs would otherwise produce no audit record at
                // all - precisely the event the log exists to capture.
                if (auto* rc = RequestContextScope::current()) {
                    rc->audit_suppressed = true;
                }

                // Extract session ID from request (if present)
                auto session_id = extractSessionIdFromRequest(req);

                // Parse and validate the request EARLY to determine if it's initialize
                int parse_error_code = -32700;
                std::string parse_error_msg;
                std::string parse_id_raw;
                auto mcp_request = parseMCPRequest(req, parse_error_code, parse_error_msg, parse_id_raw);

                // The middleware already resolved trace context (including the
                // SEP-414 _meta precedence, which it must do before the span is
                // created). Here we only record what the span should be NAMED,
                // which is knowable solely after the body is parsed.
                if (mcp_request) {
                    if (auto* rc = RequestContextScope::current()) {
                        // Whitelisted, NOT taken verbatim. parseMCPRequest falls
                        // back to method_value.dump() for a non-string method
                        // (:806), so `{"method": {...}}` would otherwise put
                        // attacker-controlled JSON straight into a span NAME and
                        // into mcp.method.name - unbounded cardinality and a
                        // content-injection vector in one. Span names and metric
                        // dimensions must come from a closed set.
                        rc->mcp_method = knownMcpMethodOrUnknown(mcp_request->method);
                    }
                }

                if (!mcp_request) {
                    CROW_LOG_ERROR << "Failed to parse MCP request: " << parse_error_msg;
                    return createJsonRpcErrorResponse("", parse_error_code, parse_error_msg,
                                                      session_id, parse_id_raw);
                }

                CROW_LOG_DEBUG << "MCP request: method=" << mcp_request->method << ", id=" << mcp_request->id;

                // JSON-RPC notification: a request object with no `id` member.
                // The receiver MUST NOT return a response (previously flAPI
                // replied with a spurious -32601 and id:null). Acknowledge at the
                // transport level with 202 and no body. notifications/initialized
                // and notifications/cancelled are no-ops for this server.
                if (!mcp_request->id_present) {
                    CROW_LOG_DEBUG << "MCP notification (no id), method=" << mcp_request->method
                                   << " — acknowledged without a response body";
                    return crow::response(202);
                }

                // MCP 2026-07-28 modern-era preamble validation. Legacy requests
                // (no _meta protocolVersion) skip this entirely and keep the
                // initialize+session path.
                if (mcp_request->modern_era) {
                    // Unknown/unsupported requested version → -32022 with the
                    // supported list, HTTP 400.
                    bool supported = false;
                    for (const auto* v : flapi::mcp::constants::MCP_SUPPORTED_VERSIONS) {
                        if (mcp_request->meta_protocol_version == v) {
                            supported = true;
                            break;
                        }
                    }
                    if (!supported) {
                        crow::json::wvalue data;
                        crow::json::wvalue sv = crow::json::wvalue::list();
                        size_t i = 0;
                        for (const auto* v : flapi::mcp::constants::MCP_SUPPORTED_VERSIONS) {
                            sv[i++] = std::string(v);
                        }
                        data["supported"] = std::move(sv);
                        MCPResponse mcp_response;
                        mcp_response.id = mcp_request->id;
                        crow::json::wvalue err;
                        err["code"] = flapi::mcp::constants::UNSUPPORTED_PROTOCOL_VERSION;
                        err["message"] = "Unsupported protocol version: " + mcp_request->meta_protocol_version;
                        err["data"] = std::move(data);
                        mcp_response.error = err.dump();
                        mcp_response.http_status = 400;
                        return createJsonRpcResponse(*mcp_request, mcp_response, std::nullopt);
                    }
                    // clientCapabilities is required in the modern preamble.
                    if (!mcp_request->meta_has_client_capabilities) {
                        MCPResponse mcp_response;
                        mcp_response.id = mcp_request->id;
                        mcp_response.error = jsonRpcError(
                            -32602, "Missing required _meta clientCapabilities");
                        mcp_response.http_status = 400;
                        return createJsonRpcResponse(*mcp_request, mcp_response, std::nullopt);
                    }

                    // Mirrored-header validation. The modern transport requires
                    // MCP-Protocol-Version, Mcp-Method and (for name/uri-bearing
                    // methods) Mcp-Name to mirror the body so an edge proxy can
                    // route without parsing it. A mismatch or a missing required
                    // header is -32020 HeaderMismatch / HTTP 400.
                    if (auto mismatch = validateMirroredHeaders(req, *mcp_request)) {
                        MCPResponse mcp_response;
                        mcp_response.id = mcp_request->id;
                        crow::json::wvalue err;
                        err["code"] = flapi::mcp::constants::HEADER_MISMATCH;
                        err["message"] = *mismatch;
                        mcp_response.error = err.dump();
                        mcp_response.http_status = 400;
                        return createJsonRpcResponse(*mcp_request, mcp_response, std::nullopt);
                    }
                }

                // Layer 1 (protocol) authorization.
                //
                // SECURITY: authentication and method authorization are derived
                // from the HTTP request on EVERY call and are independent of any
                // session header. A prior version only ran authorizeMethod inside
                // the "session header present" branch, so a client that simply
                // omitted `Mcp-Session-Id` bypassed the check entirely and could
                // reach resources/read, tools/call, etc. unauthenticated. Sessions
                // are now a legacy echo only — never an authorization carrier.
                std::optional<MCPSession::AuthContext> auth_context;
                if (auth_handler_) {
                    auth_context = auth_handler_->authenticate(req);

                    // server/discover is the modern entry point (the analogue of
                    // initialize) and must be publicly reachable so a client can
                    // discover how to authenticate.
                    if (mcp_request->method == "initialize" || mcp_request->method == "server/discover") {
                        if (mcp_request->method == "initialize"
                            && auth_handler_->methodRequiresAuth("initialize") && !auth_context) {
                            CROW_LOG_WARNING << "MCP initialize: authentication required but failed";
                            notifyAuthFailed(req);
                            MCPResponse mcp_response;
                            mcp_response.id = mcp_request->id;
                            mcp_response.error = mcpAuthFailureError(req, "initialize");
                            mcp_response.http_status = 401;
                            mcp_response.www_authenticate = buildWwwAuthenticate(req, /*insufficient_scope=*/false);
                            return createJsonRpcResponse(*mcp_request, mcp_response, session_id);
                        }
                    } else if (!auth_handler_->authorizeMethod(mcp_request->method, auth_context)) {
                        CROW_LOG_WARNING << "MCP method " << mcp_request->method << " requires authentication";
                        notifyAuthFailed(req);
                        MCPResponse mcp_response;
                        mcp_response.id = mcp_request->id;
                        mcp_response.error = mcpAuthFailureError(req, "method: " + mcp_request->method);
                        // RFC 9728 / RFC 6750: an authentication challenge is HTTP
                        // 401 with a WWW-Authenticate header so an OAuth client can
                        // discover the authorization server and start its flow.
                        mcp_response.http_status = 401;
                        mcp_response.www_authenticate = buildWwwAuthenticate(req, /*insufficient_scope=*/false);
                        return createJsonRpcResponse(*mcp_request, mcp_response, session_id);
                    }
                }

                // Session lifecycle (legacy shim only): mint a session for legacy
                // clients that expect an `Mcp-Session-Id` back, and keep an
                // existing one's activity fresh. The session no longer gates
                // authorization — that happened above, unconditionally. The
                // modern (2026-07-28) path is stateless: it never mints or echoes
                // a session and ignores any inbound Mcp-Session-Id.
                if (mcp_request->modern_era) {
                    session_id = std::nullopt;
                } else if (session_manager_) {
                    // Only initialize opens a session: any other request without the
                    // header (a refused tools/call, say) must not leave state behind.
                    if (!session_id) {
                        if (mcp_request->method == "initialize") {
                            session_id = session_manager_->createSession("", auth_context);
                            CROW_LOG_INFO << "Created new session: " << session_id.value();
                        }
                    } else {
                        CROW_LOG_DEBUG << "Session ID extracted from request: " << session_id.value();
                        session_manager_->updateSessionActivity(session_id.value());
                    }
                    if (mcp_request->method == "initialize" && session_id) {
                        session_manager_->setSessionCapabilities(
                            *session_id,
                            MCPClientCapabilitiesDetector::detectFromInitialize(mcp_request->params));
                    }
                }

                // Dispatch the request to appropriate handler (passing HTTP request for auth access)
                MCPResponse mcp_response = dispatchMCPRequest(*mcp_request, req);

                // Create and return JSON-RPC response with session header
                return createJsonRpcResponse(*mcp_request, mcp_response, session_id);
            } catch (const std::exception& e) {
                CROW_LOG_ERROR << "Error handling MCP request: " << e.what();
                return createJsonRpcErrorResponse("", -32603, "Internal JSON-RPC error: " + std::string(e.what()), std::nullopt);
            }
        };

    // RFC 9728 OAuth 2.0 Protected Resource Metadata. Lets a standard OAuth
    // client (Claude, VS Code, Goose, ...) discover which authorization server
    // guards this MCP endpoint and begin the browser OAuth flow, instead of
    // needing a bearer token handed over out of band. Only meaningful when an
    // OIDC authorization server is configured.
    CROW_ROUTE(app, "/.well-known/oauth-protected-resource")
        .methods("GET"_method)
        ([this](const crow::request& req) -> crow::response {
            const auto& auth = config_manager_->getMCPConfig().auth;
            if (!(auth.type == "oidc" && auth.oidc.has_value())) {
                // No discoverable authorization server; nothing to advertise.
                return crow::response(404);
            }
            crow::json::wvalue doc;
            doc["resource"] = auth.canonical_resource_uri.empty()
                ? (deriveExternalOrigin(req) + config_manager_->getMCPConfig().path)
                : auth.canonical_resource_uri;
            crow::json::wvalue servers = crow::json::wvalue::list();
            servers[0] = auth.oidc->issuer_url;
            doc["authorization_servers"] = std::move(servers);
            crow::json::wvalue methods = crow::json::wvalue::list();
            methods[0] = "header";
            doc["bearer_methods_supported"] = std::move(methods);
            if (!auth.scopes_supported.empty()) {
                crow::json::wvalue scopes = crow::json::wvalue::list();
                for (size_t i = 0; i < auth.scopes_supported.size(); ++i) {
                    scopes[i] = auth.scopes_supported[i];
                }
                doc["scopes_supported"] = std::move(scopes);
            }
            auto resp = crow::response(200, doc.dump());
            resp.set_header("Content-Type", "application/json");
            return resp;
        });

    // Health check endpoint (not with service_routes off: a host serves its own).
    if (service_routes) {
    CROW_ROUTE(app, "/mcp/health")
        .methods("GET"_method)
        ([this]() -> crow::response {
            crow::json::wvalue health;
            health["status"] = "healthy";
            health["server"] = server_info_.name;
            health["version"] = server_info_.version;
            health["protocol_version"] = server_info_.protocol_version;
            auto tool_defs = getToolDefinitionsFromConfig();
            auto resource_defs = getResourceDefinitionsFromConfig();
            health["mcp_available"] = true;
            health["tools_available"] = (tool_defs.size() > 0);
            health["resources_available"] = (resource_defs.size() > 0);
            health["tools_count"] = static_cast<int>(tool_defs.size());
            health["resources_count"] = static_cast<int>(resource_defs.size());

            // Arrow IPC status
            auto& arrowMetrics = ArrowMetrics::instance();
            health["arrow_available"] = true;
            health["arrow_active_streams"] = arrowMetrics.gauges.activeStreams.load();
            health["arrow_total_requests"] = arrowMetrics.counters.totalRequests.load();

            return crow::response(200, health);
        });
    }

    // GET on the MCP endpoint opens a server-to-client SSE stream when the
    // client sends `Accept: text/event-stream`; without it, respond 405.
    const auto handle_get = [this, &app](const crow::request& req, crow::response& res) {
        if (app.ssl_used() || !req.io_context || !res.connection_keepalive || !session_manager_) {
            res = crow::response(405);
            res.set_header("Allow", "POST, DELETE");
            res.end();
            return;
        }

        if (!acceptsEventStream(req.get_header_value("Accept"))) {
            res = crow::response(405);
            res.set_header("Allow", "GET, POST, DELETE");
            res.end();
            return;
        }

        const bool mcp_auth_enabled = config_manager_ && config_manager_->getMCPConfig().auth.enabled;
        std::optional<MCPSession::AuthContext> auth_context;
        if (mcp_auth_enabled && auth_handler_) {
            auth_context = auth_handler_->authenticate(req);
            if (!auth_context) {
                CROW_LOG_WARNING << "MCP SSE stream rejected: authentication required";
                notifyAuthFailed(req);
                res = crow::response(401, mcpAuthFailureError(req, "SSE stream"));
                res.set_header("Content-Type", "application/json");
                res.set_header("WWW-Authenticate", buildWwwAuthenticate(req, /*insufficient_scope=*/false));
                res.end();
                return;
            }
        }

        auto session_id = extractSessionIdFromRequest(req);
        if (session_id && session_manager_) {
            if (!session_manager_->isSessionValid(*session_id)) {
                res = crow::response(404, jsonRpcError(-32000, "Session not found or expired"));
                res.set_header("Content-Type", "application/json");
                res.end();
                return;
            }
            if (mcp_auth_enabled && auth_handler_) {
                if (auto session_auth = session_manager_->getAuthContext(*session_id)) {
                    if (!session_auth->username.empty() &&
                        (!auth_context || auth_context->username != session_auth->username)) {
                        res = crow::response(403, jsonRpcError(-32000, "Permission denied: session belongs to another principal"));
                        res.set_header("Content-Type", "application/json");
                        res.set_header("WWW-Authenticate", buildWwwAuthenticate(req, /*insufficient_scope=*/true));
                        res.end();
                        return;
                    }
                }
            }
            session_manager_->updateSessionActivity(*session_id);
        }

        auto conn = std::static_pointer_cast<FlapiTcpConnection>(res.connection_keepalive);
        std::ostringstream hdr;
        hdr << "HTTP/1.1 200 OK\r\n"
            << "Content-Type: text/event-stream\r\n"
            << "Cache-Control: no-cache\r\n"
            << "Connection: close\r\n"
            << "X-Accel-Buffering: no\r\n";
        if (session_id) {
            hdr << "Mcp-Session-Id: " << *session_id << "\r\n";
        }
        if (const auto* rc = RequestContextScope::current()) {
            hdr << "X-Request-Id: " << rc->requestIdView() << "\r\n";
        }
        if (config_manager_) {
            const auto& cors_cfg = config_manager_->getCorsConfig();
            const std::string origin = req.get_header_value("Origin");
            const auto allowed_origin = CorsPolicy{}.resolveAllowedOrigin(origin, cors_cfg.allow_origins);
            if (allowed_origin) {
                hdr << "Access-Control-Allow-Origin: " << *allowed_origin << "\r\n";
            }
        }
        hdr << "\r\n: connected\n\n";

        auto& mw = app.get_context<RequestContextMiddleware>(req);
        auto registry = sse_registry_;
        auto stream = std::make_shared<SSEConnectionStream>(
            req.io_context,
            std::move(conn),
            &res,
            &mw.rc,
            session_manager_,
            [registry](const std::shared_ptr<SSEStreamBase>& finished) {
                if (!registry) {
                    return;
                }
                std::lock_guard<std::mutex> lock(registry->mu);
                registry->active_streams.erase(finished);
                if (registry->active_streams.empty()) {
                    registry->cv.notify_all();
                }
            });

        bool started = false;
        {
            std::lock_guard<std::mutex> lock(registry->mu);
            if (!registry->shutting_down && stream->start(session_id.value_or(""), hdr.str())) {
                registry->active_streams.insert(stream);
                started = true;
            }
        }

        if (!started) {
            res = crow::response(503, "Server is shutting down");
            res.set_header("Content-Type", "text/plain");
            res.end();
            return;
        }

        // Release stall-tracking, handshake span, and IO-thread ambient context
        // now that this long-lived SSE stream owns the socket asynchronously.
        // Ending the handshake span here also ensures closeOnIoThread() does not
        // run a blocking Tracing().forceFlush() on the Crow io_context thread (V-10).
        InFlightRegistry::end(mw.in_flight_slot);
        mw.in_flight_slot = static_cast<std::size_t>(-1);
        mw.rc.audit_suppressed = true;
        if (mw.span) {
            mw.span.updateName("GET /mcp (sse)");
            mw.span.setAttr("http.response.status_code", static_cast<std::int64_t>(200));
            mw.span.end();
            mw.span = SpanScope{};
        }
        RequestContextScope::clearIf(&mw.rc);
        mw.span.suspendActivation();
    };

    // MCP session cleanup endpoint (DELETE request to close session)
    const auto handle_delete = [this](const crow::request& req) -> crow::response {
            try {
                CROW_LOG_DEBUG << "MCP session cleanup endpoint called";

                const bool mcp_auth_enabled = config_manager_ && config_manager_->getMCPConfig().auth.enabled;
                std::optional<MCPSession::AuthContext> auth_context;
                if (mcp_auth_enabled && auth_handler_) {
                    auth_context = auth_handler_->authenticate(req);
                    if (!auth_context) {
                        CROW_LOG_WARNING << "MCP DELETE rejected: authentication required";
                        notifyAuthFailed(req);
                        auto resp = crow::response(
                            401,
                            "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":" +
                                mcpAuthFailureError(req, "session cleanup") + "}");
                        resp.set_header("Content-Type", "application/json");
                        resp.set_header("WWW-Authenticate", buildWwwAuthenticate(req, /*insufficient_scope=*/false));
                        return resp;
                    }
                }

                // Extract session ID from request
                auto session_id = extractSessionIdFromRequest(req);
                if (!session_id) {
                    CROW_LOG_WARNING << "DELETE /mcp/jsonrpc called without session ID header";
                    crow::json::wvalue error_response;
                    error_response["jsonrpc"] = "2.0";
                    error_response["id"] = nullptr;
                    error_response["error"]["code"] = -32000;
                    error_response["error"]["message"] = "Missing Mcp-Session-Id header for session cleanup";
                    auto resp = crow::response(400, error_response.dump());
                    resp.set_header("Content-Type", "application/json");
                    return resp;
                }

                if (mcp_auth_enabled && auth_handler_ && session_manager_) {
                    if (auto session_auth = session_manager_->getAuthContext(*session_id)) {
                        if (!session_auth->username.empty() &&
                            (!auth_context || auth_context->username != session_auth->username)) {
                            CROW_LOG_WARNING << "MCP DELETE denied: session belongs to another principal";
                            auto resp = crow::response(
                                403,
                                "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":" +
                                    jsonRpcError(-32000, "Permission denied: session belongs to another principal") + "}");
                            resp.set_header("Content-Type", "application/json");
                            resp.set_header("WWW-Authenticate", buildWwwAuthenticate(req, /*insufficient_scope=*/true));
                            return resp;
                        }
                    }
                }

                CROW_LOG_INFO << "Cleaning up session: " << session_id.value();

                // Notify session manager to cleanup the session
                if (session_manager_) {
                    session_manager_->removeSession(session_id.value());
                    CROW_LOG_DEBUG << "Session removed by session manager: " << session_id.value();
                }

                // Return success response
                crow::json::wvalue success_response;
                success_response["jsonrpc"] = "2.0";
                success_response["id"] = nullptr;
                success_response["result"]["session_id"] = session_id.value();
                success_response["result"]["status"] = "closed";

                auto response = crow::response(200, success_response.dump());
                response.set_header("Content-Type", "application/json");
                addSessionHeaderToResponse(response, session_id);
                return response;
            } catch (const std::exception& e) {
                CROW_LOG_ERROR << "Error handling MCP session cleanup: " << e.what();
                crow::json::wvalue error_response;
                error_response["jsonrpc"] = "2.0";
                error_response["id"] = nullptr;
                error_response["error"]["code"] = -32603;
                error_response["error"]["message"] = std::string("Internal error during session cleanup: ") + e.what();
                auto resp = crow::response(500, error_response.dump());
                resp.set_header("Content-Type", "application/json");
                return resp;
            }
        };

    // The MCP endpoint answers at mcp.path (default /mcp) and at /mcp/jsonrpc,
    // where it has always been.
    std::vector<std::string> paths{config_manager_->getMCPConfig().path};
    if (paths.front() != mcp::constants::MCP_LEGACY_PATH) {
        paths.emplace_back(mcp::constants::MCP_LEGACY_PATH);
    }
    for (const auto& path : paths) {
        app.route_dynamic(path).methods("POST"_method)(
            [handle_jsonrpc, offload](const crow::request& req, crow::response& res) {
                if (offload) {
                    offload(req, res, [handle_jsonrpc](const crow::request& r, crow::response& out) {
                        out = handle_jsonrpc(r);
                    });
                    return;
                }
                res = handle_jsonrpc(req);
                res.end();
            });
        // Keep GET SSE on the IO thread: it performs non-blocking async socket ownership.
        app.route_dynamic(path).methods("GET"_method)(handle_get);
        app.route_dynamic(path).methods("DELETE"_method)(
            [handle_delete, offload](const crow::request& req, crow::response& res) {
                if (offload) {
                    offload(req, res, [handle_delete](const crow::request& r, crow::response& out) {
                        out = handle_delete(r);
                    });
                    return;
                }
                res = handle_delete(req);
                res.end();
            });
    }

    // Try to refresh MCP entities now that configuration should be loaded
    discoverMCPEntitiesImpl(/*notify_changes=*/false);

    CROW_LOG_INFO << "MCP routes registered with application";
}

void MCPRouteHandlers::cacheOutputSchemaFromRows(const std::string& tool_name,
                                                const std::string& rows_json, bool capped,
                                                 const VaryingJsonTypes& varying) const {
    // A call still running on a table a reload replaced must not teach the
    // new tool of that name its old row shape: the cache belongs to the table
    // tools/list was last built from, and only a call on that table may fill
    // it. Checked again under the lock at the insert - a reload and the
    // rediscovery that clears the cache may land while the schema is built.
    const auto call_table = config_manager_->getEndpoints();
    {
        std::lock_guard<std::mutex> lock(output_schema_mu_);
        if (call_table != output_schema_snapshot_) {
            return;  // another table's call
        }
    }
    auto rows = crow::json::load(rows_json);
    if (!rows || rows.t() != crow::json::type::List || rows.size() == 0) {
        return;
    }

    std::map<std::string, LearnedOutput::Column> columns;
    for (const auto& row : rows) {
        if (row.t() != crow::json::type::Object) {
            return;
        }
        for (const auto& value : row) {
            auto& types = columns[value.key()].types;
            switch (value.t()) {
                // Type numbers as "number" rather than guessing "integer" from the
                // values seen: 3.0 must not advertise "integer" and then be
                // violated by a later 3.14. "number" accepts both.
                case crow::json::type::Number: types.insert("number"); break;
                case crow::json::type::True:
                case crow::json::type::False:  types.insert("boolean"); break;
                case crow::json::type::String: types.insert("string"); break;
                case crow::json::type::List:   types.insert("array"); break;
                case crow::json::type::Object: types.insert("object"); break;
                default: break;  // null says nothing about the type
            }
        }
    }

    for (auto& [name, column] : columns) {
        if (const auto it = varying.find(name); it != varying.end()) {
            column.any = it->second.empty();
            column.types.insert(it->second.begin(), it->second.end());
        }
    }

    if (before_output_schema_insert_for_test_) {
        before_output_schema_insert_for_test_();
    }
    std::lock_guard<std::mutex> lock(output_schema_mu_);
    if (call_table == output_schema_snapshot_) {
        auto& learned = output_schema_cache_[tool_name];
        for (const auto& [name, column] : columns) {
            auto& known = learned.columns[name];
            known.types.insert(column.types.begin(), column.types.end());
            known.any = known.any || column.any;
        }
        learned.capped = learned.capped || capped;
    }
}

std::string MCPRouteHandlers::getCachedOutputSchema(const std::string& tool_name) const {
    LearnedOutput learned;
    {
        std::lock_guard<std::mutex> lock(output_schema_mu_);
        auto it = output_schema_cache_.find(tool_name);
        if (it == output_schema_cache_.end()) {
            return "";
        }
        learned = it->second;
    }

    // The full result shape: {rows: array<row>, row_count: integer}. Any column
    // may be NULL in a row not seen yet; {} takes any value.
    crow::json::wvalue row_props = crow::json::wvalue::object();
    for (const auto& [name, column] : learned.columns) {
        crow::json::wvalue col = crow::json::wvalue::object();
        if (!column.any && !column.types.empty()) {
            unsigned i = 0;
            for (const auto& type : column.types) {
                col["type"][i++] = type;
            }
            col["type"][i] = "null";
        }
        row_props[name] = std::move(col);
    }

    crow::json::wvalue schema;
    schema["type"] = "object";
    schema["properties"]["rows"]["type"] = "array";
    schema["properties"]["rows"]["items"]["type"] = "object";
    schema["properties"]["rows"]["items"]["properties"] = std::move(row_props);
    schema["properties"]["row_count"]["type"] = "integer";
    if (learned.capped) {
        schema["properties"]["truncated"]["type"] = "boolean";   // B3: response.max-rows cut the rows
    }
    return schema.dump();
}

void MCPRouteHandlers::refreshMCPEntities() {
    try {
        // Clears learned output schemas and bumps the cursor generation too.
        discoverMCPEntitiesImpl(/*notify_changes=*/true);
    } catch (const std::exception& e) {
        CROW_LOG_WARNING << "Failed to refresh MCP entities: " << e.what();
        CROW_LOG_DEBUG << "Continuing with existing MCP definitions";
    }
}

// Request parsing and validation methods
std::optional<MCPRequest> MCPRouteHandlers::parseMCPRequest(const crow::request& req,
                                                            int& out_error_code,
                                                            std::string& out_error_message,
                                                            std::string& out_id_raw) const {
    out_error_code = -32700;
    out_error_message = "Parse error: Invalid JSON";
    out_id_raw.clear();

    // Parse JSON request
    auto json_request = crow::json::load(req.body);
    if (!json_request) {
        // Never the body: it may carry secrets, and its newlines would forge log lines.
        CROW_LOG_WARNING << "MCP request body is not valid JSON (" << req.body.size() << " bytes); body not logged";
        return std::nullopt;
    }
    if (json_request.t() != crow::json::type::Object) {
        // Not one request object (a batch, a number, ...): the caller answers -32600.
        out_error_code = -32600;
        out_error_message = "Invalid Request: the body must be one JSON-RPC request object (batches are not supported)";
        return std::nullopt;
    }

    // Preserve a valid request id if present so -32600 errors can echo it.
    if (json_request.has("id")) {
        const auto id_t = json_request["id"].t();
        if (id_t == crow::json::type::String || id_t == crow::json::type::Number || id_t == crow::json::type::Null) {
            out_id_raw = crow::json::wvalue(json_request["id"]).dump();
        }
    }

    // Extract fields from JSON
    MCPRequest mcp_request = extractRequestFields(json_request);

    // Validate the request
    std::string validation_error;
    if (!validateMCPRequest(json_request, mcp_request, validation_error)) {
        out_error_code = -32600;
        out_error_message = validation_error;
        return std::nullopt;
    }

    CROW_LOG_DEBUG << "parseMCPRequest returning method: '" << mcp_request.method << "'";

    return mcp_request;
}

MCPRequest MCPRouteHandlers::extractRequestFields(const crow::json::wvalue& json_request) const {
    MCPRequest mcp_req;

    // Handle params field - copy the JSON value
    if (json_request.count("params") > 0) {
        mcp_req.params = crow::json::wvalue(json_request["params"]);
    } else {
        mcp_req.params = crow::json::wvalue::object();
    }

    // Handle jsonrpc field which should be "2.0"
    auto jsonrpc_value = json_request["jsonrpc"];
    if (JsonUtils::isString(jsonrpc_value)) {
        mcp_req.jsonrpc = JsonUtils::extractString(jsonrpc_value);
    } else if (JsonUtils::isNull(jsonrpc_value)) {
        mcp_req.jsonrpc = "2.0";  // Default to 2.0 for null
    } else {
        // Convert to string using dump()
        mcp_req.jsonrpc = jsonrpc_value.dump();
    }

    // Handle method field which should be a string
    auto method_value = json_request["method"];
    if (JsonUtils::isString(method_value)) {
        mcp_req.method = JsonUtils::extractString(method_value);
    } else if (JsonUtils::isNull(method_value)) {
        mcp_req.method = "";  // Will be caught by validation
    } else {
        // Convert to string using dump()
        mcp_req.method = method_value.dump();
    }

    // Handle id field which can be string, number, or null — and may be absent
    // entirely (a JSON-RPC notification, which must not be answered).
    mcp_req.id_present = json_request.count("id") > 0;
    if (mcp_req.id_present) {
        auto id_value = json_request["id"];
        // Verbatim JSON token, echoed back losslessly.
        mcp_req.id_raw = id_value.dump();
        if (JsonUtils::isString(id_value)) {
            mcp_req.id = JsonUtils::extractString(id_value);
        } else if (JsonUtils::isNumber(id_value)) {
            mcp_req.id = id_value.dump();
        } else if (JsonUtils::isNull(id_value)) {
            mcp_req.id = "";
        } else {
            mcp_req.id = id_value.dump();
        }
    }

    // MCP 2026-07-28 per-request preamble under params._meta. Its presence (the
    // protocolVersion key specifically) selects the modern stateless path.
    if (json_request.count("params") > 0) {
        auto params_rv = crow::json::load(mcp_req.params.dump());
        if (params_rv && params_rv.has("_meta")) {
            auto meta = params_rv["_meta"];
            namespace k = flapi::mcp::constants;
            if (meta.has(k::META_PROTOCOL_VERSION)
                && meta[k::META_PROTOCOL_VERSION].t() == crow::json::type::String) {
                mcp_req.modern_era = true;
                mcp_req.meta_protocol_version = meta[k::META_PROTOCOL_VERSION].s();
            }
            mcp_req.meta_has_client_capabilities = meta.has(k::META_CLIENT_CAPABILITIES);

            // SEP-414 (Final): traceparent / tracestate / baggage live in _meta
            // UNPREFIXED - a documented exception to MCP's reverse-DNS convention,
            // made so implementations do not invent
            // io.modelcontextprotocol.traceparent and break correlation with
            // every other tracing system. Do NOT move these into mcp_constants.hpp
            // alongside the namespaced keys; see the comment in trace_context.hpp.
            //
            // flAPI advertised revision 2026-07-28 while discarding this, so every
            // conforming client's trace context was dropped on the floor and every
            // flAPI call was a hole in its caller's trace.
            if (meta.has(sep414::kTraceparent)
                && meta[sep414::kTraceparent].t() == crow::json::type::String) {
                // Bounded before copying, for the same reason as traceparent
                // below. The parser clamps again; this stops the allocation.
                const auto boundedMeta = [&](const char* key, std::size_t limit) {
                    if (!meta.has(key) || meta[key].t() != crow::json::type::String) {
                        return std::string{};
                    }
                    const auto value = meta[key].s();
                    return value.size() <= limit ? std::string(value) : std::string{};
                };
                const std::string tracestate = boundedMeta(sep414::kTracestate, kMaxTracestateBytes * 2);
                const std::string baggage = boundedMeta(sep414::kBaggage, kMaxBaggageBytes * 2);
                // Length-check BEFORE materialising: crow's r_string -> std::string
                // conversion copies, so a hostile 10 MB _meta.traceparent would
                // allocate 10 MB per request before the parser ever rejected it.
                // A valid traceparent is 55 bytes; the parser's own upper bound is
                // 256 for forward-compatible versions.
                const auto raw = meta[sep414::kTraceparent].s();
                if (raw.size() <= 256) {
                    mcp_req.meta_trace_context =
                        parseTraceparent(std::string(raw), tracestate, baggage);
                }
            }
            if (meta.has(k::META_LOG_LEVEL)
                && meta[k::META_LOG_LEVEL].t() == crow::json::type::String) {
                mcp_req.meta_log_level = meta[k::META_LOG_LEVEL].s();
            }
            // Client-declared extensions live under clientCapabilities.extensions
            // as an object keyed by extension id.
            if (meta.has(k::META_CLIENT_CAPABILITIES)
                && meta[k::META_CLIENT_CAPABILITIES].t() == crow::json::type::Object) {
                auto caps = meta[k::META_CLIENT_CAPABILITIES];
                if (caps.has("extensions") && caps["extensions"].t() == crow::json::type::Object) {
                    for (const auto& key : caps["extensions"].keys()) {
                        mcp_req.meta_extensions.push_back(key);
                    }
                }
                mcp_req.meta_supports_mcp_app = MCPClientCapabilitiesDetector::hasMcpAppExtension(caps);
            }
        }
    }

    return mcp_req;
}

bool MCPRouteHandlers::validateMCPRequest(const crow::json::rvalue& raw_json,
                                            const MCPRequest& request,
                                            std::string& out_error_message) const {
    if (!raw_json.has("jsonrpc") || raw_json["jsonrpc"].t() != crow::json::type::String || request.jsonrpc != "2.0") {
        out_error_message = "Invalid Request: jsonrpc must be '2.0'";
        CROW_LOG_ERROR << out_error_message;
        return false;
    }

    if (!raw_json.has("method") || raw_json["method"].t() != crow::json::type::String || request.method.empty()) {
        out_error_message = "Invalid Request: method must be a non-empty string";
        CROW_LOG_ERROR << out_error_message;
        return false;
    }

    if (raw_json.has("id")) {
        const auto id_t = raw_json["id"].t();
        if (id_t != crow::json::type::String && id_t != crow::json::type::Number && id_t != crow::json::type::Null) {
            out_error_message = "Invalid Request: id must be a string, number, or null";
            CROW_LOG_ERROR << out_error_message;
            return false;
        }
    }

    return true;
}

MCPResponse MCPRouteHandlers::dispatchMCPRequest(const MCPRequest& request, const crow::request& http_req) const {
    return handleMessage(request, http_req);
}

std::optional<std::string> MCPRouteHandlers::extractSessionIdFromRequest(const crow::request& req) const {
    // Try to get session ID from Mcp-Session-Id header
    auto session_header = req.get_header_value(flapi::mcp::constants::MCP_SESSION_HEADER);
    if (!session_header.empty()) {
        return session_header;
    }
    return std::nullopt;
}

void MCPRouteHandlers::addSessionHeaderToResponse(crow::response& resp,
                                                   const std::optional<std::string>& session_id) const {
    if (session_id) {
        resp.set_header(flapi::mcp::constants::MCP_SESSION_HEADER, session_id.value());
        CROW_LOG_DEBUG << "Added session header to response: " << session_id.value();
    }
}

crow::response MCPRouteHandlers::createJsonRpcResponse(const MCPRequest& request, const MCPResponse& mcp_response,
                                                       const std::optional<std::string>& session_id) const {
    // A result is spliced into the envelope as TEXT, not re-parsed into a
    // wvalue: crow's object is an unordered map, so a round trip scrambled the
    // row keys of structuredContent (and printed doubles with 21 digits) after
    // the tool handler had serialized them in column order.
    if (mcp_response.error.empty()) {
        auto parsed = crow::json::load(mcp_response.result);
        const bool is_object = parsed && parsed.t() == crow::json::type::Object;
        const bool can_splice = parsed && (!request.modern_era ||
                                           (is_object && !parsed.has("resultType") && !parsed.has("_meta")));
        if (can_splice) {
            std::string result_text = mcp_response.result;
            if (request.modern_era) {
                crow::json::wvalue extra;
                const bool is_task = parsed.has("task") && request.method == "tools/call";
                extra["resultType"] = is_task ? "task" : "complete";
                extra["_meta"][flapi::mcp::constants::META_SERVER_INFO]["name"] = server_info_.name;
                extra["_meta"][flapi::mcp::constants::META_SERVER_INFO]["version"] = server_info_.version;
                const std::string& m = request.method;
                if (m == "server/discover") {
                    extra["ttlMs"] = 3600000;
                    extra["cacheScope"] = "public";
                } else if (m == "tools/list" || m == "prompts/list" || m == "resources/list"
                           || m == "resources/templates/list" || m == "resources/read") {
                    extra["ttlMs"] = 300000;
                    extra["cacheScope"] = "private";
                }
                const std::string members = extra.dump();   // "{...}"
                const auto close = result_text.find_last_of('}');
                const bool empty_object = parsed.size() == 0;
                result_text = result_text.substr(0, close) + (empty_object ? "" : ",") +
                              members.substr(1, members.size() - 2) + result_text.substr(close);
            }
            const std::string id_text = (request.id_present && !request.id_raw.empty())
                ? crow::json::wvalue(crow::json::load(request.id_raw)).dump()
                : std::string("null");
            auto response = crow::response(mcp_response.http_status,
                                           "{\"jsonrpc\":\"2.0\",\"id\":" + id_text +
                                               ",\"result\":" + result_text + "}");
            response.set_header("Content-Type", "application/json");
            if (!mcp_response.www_authenticate.empty()) {
                response.set_header("WWW-Authenticate", mcp_response.www_authenticate);
            }
            addSessionHeaderToResponse(response, session_id);
            return response;
        }
    }

    crow::json::wvalue response_json;
    response_json["jsonrpc"] = "2.0";

    // Echo the id verbatim from the request's raw JSON token so string/number/
    // null are preserved exactly and large integers are not mangled. An absent
    // id (notification) is handled upstream and never reaches here.
    if (request.id_present && !request.id_raw.empty()) {
        response_json["id"] = crow::json::load(request.id_raw);
    } else {
        response_json["id"] = nullptr;
    }

    if (!mcp_response.error.empty()) {
        response_json["error"] = crow::json::load(mcp_response.error);
    } else if (request.modern_era) {
        // MCP 2026-07-28 result envelope: every result carries a resultType and
        // the server identity under _meta; cacheable results additionally carry
        // ttlMs + cacheScope so clients can cache the (config-stable) lists.
        crow::json::wvalue result = crow::json::load(mcp_response.result);
        // A tools/call that returned a task handle is resultType "task"; every
        // other result is "complete".
        auto parsed_for_type = crow::json::load(mcp_response.result);
        const bool is_task = parsed_for_type && parsed_for_type.has("task")
            && request.method == "tools/call";
        result["resultType"] = is_task ? "task" : "complete";
        result["_meta"][flapi::mcp::constants::META_SERVER_INFO]["name"] = server_info_.name;
        result["_meta"][flapi::mcp::constants::META_SERVER_INFO]["version"] = server_info_.version;

        const std::string& m = request.method;
        if (m == "server/discover") {
            result["ttlMs"] = 3600000;      // 1h — discovery changes only on reload
            result["cacheScope"] = "public";
        } else if (m == "tools/list" || m == "prompts/list" || m == "resources/list"
                   || m == "resources/templates/list" || m == "resources/read") {
            result["ttlMs"] = 300000;       // 5m
            // Lists may be role-filtered per caller in future; default private.
            result["cacheScope"] = "private";
        }
        response_json["result"] = std::move(result);
    } else {
        response_json["result"] = crow::json::load(mcp_response.result);
    }

    auto response = crow::response(mcp_response.http_status, response_json.dump());
    response.set_header("Content-Type", "application/json");
    if (!mcp_response.www_authenticate.empty()) {
        response.set_header("WWW-Authenticate", mcp_response.www_authenticate);
    }
    addSessionHeaderToResponse(response, session_id);
    return response;
}

crow::response MCPRouteHandlers::createJsonRpcErrorResponse(const std::string& id, int code, const std::string& message,
                                                             const std::optional<std::string>& session_id,
                                                             const std::string& id_raw) const {
    crow::json::wvalue error_json;
    error_json["code"] = code;
    error_json["message"] = message;

    crow::json::wvalue response_json;
    response_json["jsonrpc"] = "2.0";

    if (!id_raw.empty()) {
        response_json["id"] = crow::json::load(id_raw);
    } else if (id.empty()) {
        response_json["id"] = nullptr;
    } else {
        response_json["id"] = id;
    }

    response_json["error"] = std::move(error_json);

    auto response = crow::response(400, response_json.dump());
    response.set_header("Content-Type", "application/json");
    addSessionHeaderToResponse(response, session_id);
    return response;
}

std::vector<crow::json::wvalue> MCPRouteHandlers::getToolDefinitionsFromConfig() const {
    auto tools = getToolDefinitionsImpl();
    CROW_LOG_DEBUG << "getToolDefinitionsFromConfig returning " << tools.size() << " tools";
    return tools;
}

std::vector<crow::json::wvalue> MCPRouteHandlers::getResourceDefinitionsFromConfig() const {
    return getResourceDefinitionsImpl();
}

void MCPRouteHandlers::discoverMCPEntitiesImpl(bool notify_changes) const {
    CROW_LOG_DEBUG << "Starting MCP entity discovery...";
    bool tools_changed = false;
    bool resources_changed = false;
    bool prompts_changed = false;
    {
        // Held for the whole rebuild, so two concurrent rediscoveries cannot finish
        // out of order (an older snapshot's lists overwriting a newer one's), and a
        // reader never sees a half-built list: the new lists are built aside and
        // swapped in in one step.
        std::lock_guard<std::mutex> lock(state_mutex_);

        std::vector<crow::json::wvalue> tools;
        std::vector<crow::json::wvalue> resources;
        std::vector<std::string> new_tool_sigs;
        std::vector<std::string> new_resource_sigs;
        std::vector<std::string> new_prompt_sigs;

        // The live table, not this thread's pinned one: a message pinned before a
        // reload must not rebuild the shared lists from the table it replaced.
        // Taken under state_mutex_, so the lists only ever move forward.
        auto endpoints = config_manager_->liveEndpointsSnapshot();
        auto dashboards = config_manager_->liveDashboardsSnapshot();
        CROW_LOG_DEBUG << "Found " << endpoints->size() << " total endpoints in config manager";

        for (const auto& endpoint : *endpoints) {
            if (endpoint.isMCPTool()) {
                CROW_LOG_DEBUG << "Adding MCP tool: " << (endpoint.mcp_tool ? endpoint.mcp_tool->name : "null");
                auto def = endpointToMCPToolDefinition(endpoint);
                new_tool_sigs.push_back(def.dump());
                tools.push_back(std::move(def));
            }
            if (endpoint.isMCPResource()) {
                if (endpoint.mcp_resource->uri_template.empty()) {
                    CROW_LOG_DEBUG << "Adding MCP resource: " << (endpoint.mcp_resource ? endpoint.mcp_resource->name : "null");
                    auto def = endpointToMCPResourceDefinition(endpoint);
                    new_resource_sigs.push_back(def.dump());
                    resources.push_back(std::move(def));
                } else {
                    new_resource_sigs.push_back(
                        endpoint.mcp_resource->name + "|" +
                        endpoint.mcp_resource->uri_template + "|" +
                        endpoint.mcp_resource->description + "|" +
                        endpoint.mcp_resource->mime_type);
                }
            }
            if (endpoint.isMCPPrompt()) {
                new_prompt_sigs.push_back(endpointToMCPPromptDefinition(endpoint).dump());
            }
        }

        if (dashboards && !dashboards->empty()) {
            crow::json::wvalue dash_tool;
            dash_tool["name"] = "dashboard_panel";
            dash_tool["description"] = buildDashboardToolDescription(*dashboards);
            dash_tool["inputSchema"] = buildDashboardPanelInputSchema();

            crow::json::wvalue open_tool;
            open_tool["name"] = "open_dashboard";
            open_tool["description"] = buildOpenDashboardToolDescription(*dashboards);
            open_tool["inputSchema"] = buildOpenDashboardInputSchema();

            crow::json::wvalue set_view_tool;
            set_view_tool["name"] = "set_dashboard_view";
            set_view_tool["description"] = buildSetDashboardViewToolDescription(*dashboards);
            set_view_tool["inputSchema"] = buildSetDashboardViewInputSchema();

            crow::json::wvalue render_view_tool;
            render_view_tool["name"] = "render_dashboard_view";
            render_view_tool["description"] = buildRenderDashboardViewToolDescription(*dashboards);
            render_view_tool["inputSchema"] = buildRenderDashboardViewInputSchema();

            std::string dash_sig_suffix;
            for (const auto& d : *dashboards) {
                dash_sig_suffix += "|" + d.id + "|" + std::to_string(std::hash<std::string>{}(d.script_sql));
                crow::json::wvalue rdef;
                rdef["name"] = d.id;
                rdef["description"] = "Dashboard specification for " + d.id;
                rdef["mimeType"] = "application/json";
                rdef["uri"] = d.resourceUri();
                new_resource_sigs.push_back(
                    rdef.dump() + "|" + serializeDescribingResourceJson(d) + "|" +
                    std::to_string(std::hash<std::string>{}(d.script_sql)));
                resources.push_back(std::move(rdef));
            }
            new_tool_sigs.push_back(dash_tool.dump() + dash_sig_suffix);
            tools.push_back(std::move(dash_tool));
            new_tool_sigs.push_back(open_tool.dump() + dash_sig_suffix);
            tools.push_back(std::move(open_tool));
            new_tool_sigs.push_back(set_view_tool.dump() + dash_sig_suffix);
            tools.push_back(std::move(set_view_tool));
            new_tool_sigs.push_back(render_view_tool.dump() + dash_sig_suffix);
            tools.push_back(std::move(render_view_tool));
        }

        // Add the flapi_* config-service tools (independent of endpoints).
        if (config_tool_adapter_) {
            try {
                auto config_tools = config_tool_adapter_->getRegisteredTools();
                for (const auto& tool : config_tools) {
                    crow::json::wvalue tool_def;
                    tool_def["name"] = tool.name;
                    tool_def["description"] = tool.description;
                    tool_def["inputSchema"] = crow::json::load(tool.input_schema.dump());
                    tool_def["outputSchema"] = crow::json::load(tool.output_schema.dump());
                    new_tool_sigs.push_back(tool_def.dump());
                    tools.push_back(std::move(tool_def));
                }
                CROW_LOG_DEBUG << "Loaded " << config_tools.size() << " config tools";
            } catch (const std::exception& e) {
                CROW_LOG_WARNING << "Failed to load config tools: " << e.what();
            }
        }

        tools_changed = notify_changes && (new_tool_sigs != tool_signatures_);
        resources_changed = notify_changes && (new_resource_sigs != resource_signatures_);
        prompts_changed = notify_changes && (new_prompt_sigs != prompt_signatures_);

        tool_definitions_ = std::move(tools);
        resource_definitions_ = std::move(resources);
        tool_signatures_ = std::move(new_tool_sigs);
        resource_signatures_ = std::move(new_resource_sigs);
        prompt_signatures_ = std::move(new_prompt_sigs);
        {
            std::lock_guard<std::mutex> schema_lock(output_schema_mu_);
            output_schema_cache_.clear();  // a tool's result shape may have changed
            output_schema_snapshot_ = endpoints;
        }
        discovered_snapshot_ = std::move(endpoints);
        discovered_dashboards_snapshot_ = std::move(dashboards);
        // Invalidate outstanding pagination cursors: a cursor minted against the
        // previous list must not silently page over a changed one.
        entity_generation_.fetch_add(1, std::memory_order_relaxed);

        CROW_LOG_INFO << "Discovered " << tool_definitions_.size() << " MCP tools and "
                       << resource_definitions_.size() << " MCP resources";
    }

    if (session_manager_) {
        if (tools_changed) {
            session_manager_->broadcastSSENotification("notifications/tools/list_changed");
        }
        if (resources_changed) {
            session_manager_->broadcastSSENotification("notifications/resources/list_changed");
        }
        if (prompts_changed) {
            session_manager_->broadcastSSENotification("notifications/prompts/list_changed");
        }
    }
}

void MCPRouteHandlers::ensureEntitiesFresh() const {
    const auto current = config_manager_->liveEndpointsSnapshot();
    const auto current_dashboards = config_manager_->liveDashboardsSnapshot();
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (current == discovered_snapshot_ && current_dashboards == discovered_dashboards_snapshot_) {
            return;
        }
    }
    try {
        discoverMCPEntitiesImpl(/*notify_changes=*/true);
    } catch (const std::exception& e) {
        CROW_LOG_WARNING << "Failed to refresh MCP entities: " << e.what();
    }
}

std::vector<crow::json::wvalue> MCPRouteHandlers::getToolDefinitionsImpl() const {
    ensureEntitiesFresh();
    std::lock_guard<std::mutex> lock(state_mutex_);
    CROW_LOG_DEBUG << "getToolDefinitionsImpl returning " << tool_definitions_.size() << " tools from member variable";
    return tool_definitions_;
}

std::vector<crow::json::wvalue> MCPRouteHandlers::getResourceDefinitionsImpl() const {
    ensureEntitiesFresh();
    std::lock_guard<std::mutex> lock(state_mutex_);
    return resource_definitions_;
}

crow::json::wvalue MCPRouteHandlers::endpointToMCPToolDefinition(const EndpointConfig& endpoint) const {
    crow::json::wvalue tool_def;

    // Basic tool information
    tool_def["name"] = endpoint.mcp_tool->name;
    tool_def["description"] = endpoint.mcp_tool->description;

    // Build a typed input schema from the request-field validators (int/date/
    // uuid/enum/... with min/max/regex) rather than typing every parameter as a
    // bare string. The validator metadata already drives prepared-statement
    // binding; projecting it lets the model call the tool correctly first time.
    tool_def["inputSchema"] = MCPSchemaBuilder::buildInputSchema(endpoint.request_fields);

    return tool_def;
}

crow::json::wvalue MCPRouteHandlers::endpointToMCPResourceDefinition(const EndpointConfig& endpoint) const {
    crow::json::wvalue resource_def;

    resource_def["name"] = endpoint.mcp_resource->name;
    resource_def["description"] = endpoint.mcp_resource->description;
    resource_def["mimeType"] = endpoint.mcp_resource->mime_type;
    resource_def["uri"] = "flapi://" + endpoint.mcp_resource->name;

    return resource_def;
}

namespace {

// The MCP methods that only list or negotiate: they run nothing a host could
// want to refuse, and are not put to it. Everything else is, including methods
// this flAPI does not know (#297: logging/setLevel, completion/complete and
// tasks/* went unasked when the host was asked about a fixed set instead).
bool mcpMethodSkipsHost(const std::string& method) {
    return method == "initialize" || method == "ping" || method == "server/discover"
        || method == "tools/list" || method == "resources/list" || method == "resources/templates/list"
        || method == "prompts/list" || method.rfind("notifications/", 0) == 0;
}

// `obj[key]` when it is a string, else "".
std::string stringMember(const crow::json::rvalue& obj, const char* key) {
    if (obj.t() == crow::json::type::Object && obj.has(key) && obj[key].t() == crow::json::type::String) {
        return obj[key].s();
    }
    return "";
}

// At most `max` bytes of client text for an error message (crow escapes it).
std::string clientText(const std::string& text, size_t max = 128) {
    return text.size() <= max ? text : text.substr(0, max) + "...";
}

}  // namespace

std::string MCPRouteHandlers::jsonRpcError(int code, const std::string& message) {
    crow::json::wvalue error;
    error["code"] = code;
    error["message"] = message;
    return error.dump();
}

McpPrincipal MCPRouteHandlers::principalOf(const crow::request& http_req) const {
    McpPrincipal principal;
    if (auth_handler_) {
        if (auto ac = auth_handler_->authenticate(http_req)) {
            principal.authenticated = ac->authenticated || !ac->username.empty();
            principal.subject = ac->username;
            principal.email = ac->email;
            principal.roles = ac->roles;
            principal.auth_type = ac->auth_type;
        }
    }
    return principal;
}

bool MCPRouteHandlers::hostListsItem(const McpListItem& item) const {
    try {
        return list_filter_(item);
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "the host's MCP list filter failed on " << clientText(item.method) << " "
                       << clientText(item.name) << ": " << e.what() << "; the item is not listed";
    } catch (...) {
        CROW_LOG_ERROR << "the host's MCP list filter failed on " << clientText(item.method) << " "
                       << clientText(item.name) << "; the item is not listed";
    }
    // Fail closed: an item the host could not decide on is not shown.
    return false;
}

namespace {

void summarizeMcpResponse(const MCPResponse& response,
                          McpCallOutcome& out_outcome,
                          std::string& out_error,
                          std::int64_t& out_rows) {
    out_outcome = McpCallOutcome::Ok;
    out_error.clear();
    out_rows = 0;

    if (!response.error.empty()) {
        out_outcome = McpCallOutcome::Error;
        auto err = crow::json::load(response.error);
        if (err && err.t() == crow::json::type::Object && err.has("message") &&
            err["message"].t() == crow::json::type::String) {
            out_error = err["message"].s();
        } else {
            out_error = response.error;
        }
        return;
    }

    if (response.result.empty()) {
        return;
    }

    auto res = crow::json::load(response.result);
    if (!res || res.t() != crow::json::type::Object) {
        return;
    }

    if (res.has("isError") && res["isError"].t() == crow::json::type::True) {
        out_outcome = McpCallOutcome::Error;
        if (res.has("content") && res["content"].t() == crow::json::type::List && res["content"].size() > 0) {
            const auto& first = res["content"][0];
            if (first.t() == crow::json::type::Object && first.has("text") &&
                first["text"].t() == crow::json::type::String) {
                out_error = first["text"].s();
            }
        }
        if (out_error.empty()) {
            out_error = response.result;
        }
        return;
    }

    if (res.has("structuredContent") && res["structuredContent"].t() == crow::json::type::Object) {
        const auto& sc = res["structuredContent"];
        if (sc.has("row_count") && sc["row_count"].t() == crow::json::type::Number) {
            out_rows = sc["row_count"].i();
            return;
        }
        if (sc.has("rows") && sc["rows"].t() == crow::json::type::Object) {
            const auto& rows_obj = sc["rows"];
            if (rows_obj.has("row_count") && rows_obj["row_count"].t() == crow::json::type::Number) {
                out_rows = rows_obj["row_count"].i();
                return;
            }
            if (rows_obj.has("data") && rows_obj["data"].t() == crow::json::type::List &&
                rows_obj["data"].size() > 0) {
                out_rows = static_cast<std::int64_t>(rows_obj["data"].size());
                return;
            }
            if (rows_obj.has("rows_affected") && rows_obj["rows_affected"].t() == crow::json::type::Number) {
                out_rows = rows_obj["rows_affected"].i();
                return;
            }
        }
        return;
    }

    if (res.has("contents") && res["contents"].t() == crow::json::type::List && res["contents"].size() > 0) {
        const auto& first = res["contents"][0];
        if (first.t() == crow::json::type::Object && first.has("text") &&
            first["text"].t() == crow::json::type::String) {
            auto rows = crow::json::load(first["text"].s());
            if (rows && rows.t() == crow::json::type::List) {
                out_rows = static_cast<std::int64_t>(rows.size());
            }
        }
    }
}

void classifyAuthFailure(const crow::request& http_req,
                         const MCPAuthConfig& auth,
                         std::string& out_reason,
                         std::string& out_issuer) {
    out_reason.clear();
    out_issuer.clear();

    const std::string header = http_req.get_header_value("Authorization");
    const bool has_creds = hasAuthorizationCredentials(http_req);

    if (!has_creds) {
        out_reason = "missing_token";
    } else if (auth.type == "basic") {
        out_reason = "invalid_credentials";
    } else if (header.rfind("Bearer ", 0) != 0) {
        out_reason = "invalid_token";
    } else {
        const std::string token = header.substr(7);
        auto decoded = DecodedJWT::Decode(token);
        if (!decoded) {
            out_reason = "invalid_token";
        } else {
            const auto& payload = decoded->payload();
            if (payload.has("iss") && payload["iss"].t() == crow::json::type::String) {
                out_issuer = payload["iss"].s();
            }

            const std::string expected_issuer =
                (auth.type == "oidc" && auth.oidc) ? auth.oidc->issuer_url : auth.jwt_issuer;
            if (!expected_issuer.empty() && !out_issuer.empty() && out_issuer != expected_issuer) {
                out_reason = "unknown_issuer";
            } else if (payload.has("exp") && payload["exp"].t() == crow::json::type::Number) {
                const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                const std::int64_t exp_sec = payload["exp"].i();
                const bool expired = (auth.type == "oidc" && auth.oidc)
                    ? (now_sec > exp_sec + static_cast<std::int64_t>(auth.oidc->clock_skew_seconds))
                    : (now_sec >= exp_sec);
                out_reason = expired ? "token_expired" : "invalid_token";
            } else {
                out_reason = "invalid_token";
            }
        }
    }

    if (out_issuer.empty() && auth.type == "oidc" && auth.oidc && !auth.oidc->issuer_url.empty()) {
        out_issuer = auth.oidc->issuer_url;
    }
}

// Match a concrete URI against a `flapi://.../{var}/...` template. On success,
// fills `out` with each {var} -> the corresponding path segment and returns
// true. Only simple single-segment {var} expansion is supported (no reserved
// expansion, no query templates). A segment bound to a var must be non-empty
// and contain no '/'.
bool matchUriTemplate(const std::string& tmpl, const std::string& uri,
                      std::map<std::string, std::string>& out) {
    size_t ti = 0, ui = 0;
    std::map<std::string, std::string> bound;
    while (ti < tmpl.size()) {
        if (tmpl[ti] == '{') {
            size_t close = tmpl.find('}', ti);
            if (close == std::string::npos) {
                return false;
            }
            std::string var = tmpl.substr(ti + 1, close - ti - 1);
            char delim = (close + 1 < tmpl.size()) ? tmpl[close + 1] : '\0';
            size_t seg_end = (delim == '\0') ? uri.size() : uri.find(delim, ui);
            if (seg_end == std::string::npos) {
                seg_end = uri.size();
            }
            std::string value = uri.substr(ui, seg_end - ui);
            if (value.empty() || value.find('/') != std::string::npos) {
                return false;
            }
            bound[var] = value;
            ui = seg_end;
            ti = close + 1;
        } else {
            if (ui >= uri.size() || uri[ui] != tmpl[ti]) {
                return false;
            }
            ++ti;
            ++ui;
        }
    }
    if (ui != uri.size()) {
        return false;
    }
    out = std::move(bound);
    return true;
}

const EndpointConfig* findResourceEndpointByURI(
    const std::vector<EndpointConfig>& endpoints,
    const std::string& uri,
    std::map<std::string, std::string>& bound_params) {
    bound_params.clear();
    if (uri.find("flapi://") != 0) {
        return nullptr;
    }

    // 1) Exact static match: flapi://<name>.
    const std::string resource_name = uri.substr(8);
    for (const auto& endpoint : endpoints) {
        if (endpoint.isMCPResource() && endpoint.mcp_resource->uri_template.empty()
            && endpoint.mcp_resource->name == resource_name) {
            return &endpoint;
        }
    }

    // 2) Templated match: bind {var} path segments into params.
    for (const auto& endpoint : endpoints) {
        if (endpoint.isMCPResource() && !endpoint.mcp_resource->uri_template.empty()) {
            std::map<std::string, std::string> bound;
            if (matchUriTemplate(endpoint.mcp_resource->uri_template, uri, bound)) {
                bound_params = std::move(bound);
                return &endpoint;
            }
        }
    }

    return nullptr;
}

}  // namespace

MCPRouteHandlers::PreparedHostCall MCPRouteHandlers::prepareHostCall(const MCPRequest& request,
                                                                     const crow::request& http_req) const {
    PreparedHostCall prepared;
    prepared.method = request.method;
    prepared.params_storage = crow::json::load(request.params.dump());
    const bool has_params = prepared.params_storage &&
                            prepared.params_storage.t() == crow::json::type::Object;
    if (has_params) {
        const auto& m = request.method;
        if (m == "tools/call" || m == "prompts/get") {
            prepared.name = stringMember(prepared.params_storage, "name");
            prepared.has_arguments = prepared.params_storage.has("arguments");
        } else if (m == "resources/read") {
            prepared.name = stringMember(prepared.params_storage, "uri");
        } else if (m == "completion/complete") {
            // flAPI's own form names the tool or prompt in `ref`; the spec's is
            // {"type": "ref/prompt", "name": ...} or {"type": "ref/resource", "uri": ...}.
            prepared.name = stringMember(prepared.params_storage, "ref");
            if (prepared.name.empty() && prepared.params_storage.has("ref")) {
                prepared.name = stringMember(prepared.params_storage["ref"], "name");
                if (prepared.name.empty()) {
                    prepared.name = stringMember(prepared.params_storage["ref"], "uri");
                }
            }
        } else if (m == "logging/setLevel") {
            prepared.name = stringMember(prepared.params_storage, "level");
        } else if (m.rfind("tasks/", 0) == 0) {
            prepared.name = stringMember(prepared.params_storage, "taskId");
        }
        if (!prepared.name.empty()) {
            const auto endpoint_table = config_manager_->getEndpoints();
            if (m == "resources/read") {
                std::map<std::string, std::string> ignored_bound;
                prepared.endpoint = findResourceEndpointByURI(*endpoint_table, prepared.name, ignored_bound);
            } else {
                for (const auto& e : *endpoint_table) {
                    if ((m == "tools/call" && e.isMCPTool() && e.mcp_tool->name == prepared.name)
                        || (m == "prompts/get" && e.isMCPPrompt() && e.mcp_prompt->name == prepared.name)) {
                        prepared.endpoint = &e;
                        break;
                    }
                }
            }
        }
    }
    prepared.principal = principalOf(http_req);
    return prepared;
}

std::optional<MCPResponse> MCPRouteHandlers::askHostAboutPreparedCall(const MCPRequest& request,
                                                                      const PreparedHostCall& prepared,
                                                                      const crow::request& http_req) const {
    if (!call_authorizer_ || mcpMethodSkipsHost(request.method)) {
        return std::nullopt;
    }

    std::optional<McpCallRefusal> refusal;
    bool failed = false;
    try {
        refusal = call_authorizer_(prepared.view(http_req));
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "the host's MCP call authorizer failed on " << clientText(request.method) << ": " << e.what();
        failed = true;
    } catch (...) {
        CROW_LOG_ERROR << "the host's MCP call authorizer failed on " << clientText(request.method);
        failed = true;
    }
    if (failed) {
        // Fail closed. Neither the exception's text nor the client's name goes
        // back; the method is cut and escaped.
        refusal = McpCallRefusal{-32603, "Internal error: the host could not authorize " + clientText(request.method), ""};
    }
    if (!refusal) {
        return std::nullopt;
    }

    crow::json::wvalue error;
    error["code"] = refusal->code;
    error["message"] = refusal->message;
    if (!refusal->data_json.empty()) {
        auto data = crow::json::load(refusal->data_json);
        if (data) {
            error["data"] = crow::json::wvalue(data);
        } else {
            CROW_LOG_WARNING << "the host's MCP call refusal carried data that is not JSON; sent without it";
        }
    }
    MCPResponse response = initResponse(request);
    response.error = error.dump();
    return response;
}

void MCPRouteHandlers::notifyCallFinished(const McpCall& call,
                                          const MCPResponse& response,
                                          std::int64_t duration_ms) const {
    if (!call_finished_) {
        return;
    }
    McpCallOutcome outcome = McpCallOutcome::Ok;
    std::string error_text;
    std::int64_t rows = 0;
    summarizeMcpResponse(response, outcome, error_text, rows);
    try {
        call_finished_(call, outcome, error_text, rows, duration_ms);
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "the host's MCP call-finished hook failed on " << clientText(call.method)
                       << " " << clientText(call.name) << ": " << e.what();
    } catch (...) {
        CROW_LOG_ERROR << "the host's MCP call-finished hook failed on " << clientText(call.method)
                       << " " << clientText(call.name);
    }
}

void MCPRouteHandlers::notifyAuthFailed(const crow::request& http_req) const {
    if (!auth_failed_) {
        return;
    }
    std::string reason;
    std::string issuer;
    const auto& mcp_auth = config_manager_->getMCPConfig().auth;
    classifyAuthFailure(http_req, mcp_auth, reason, issuer);
    try {
        auth_failed_(http_req, reason, issuer);
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "the host's MCP auth-failed hook failed: " << e.what();
    } catch (...) {
        CROW_LOG_ERROR << "the host's MCP auth-failed hook failed";
    }
}

// JSON-RPC message handling methods
MCPResponse MCPRouteHandlers::handleMessage(const MCPRequest& request, const crow::request& http_req) const {
    // One endpoint table for the whole message: the host's authorizer, flAPI's
    // policy checks and the execution judge the same endpoints even when
    // Embedder::reloadEndpoints() lands mid-call, and every EndpointConfig*
    // taken here (McpCall::endpoint included) stays valid until it returns.
    ConfigManager::EndpointTablePin endpoint_pin(*config_manager_);
    // The embedding host decides first whether a call that runs something may go
    // ahead (flapi::Embedder::Options::authorize_mcp_call).
    const auto authorized_table = config_manager_->getEndpoints();
    const bool skips_host = mcpMethodSkipsHost(request.method);
    std::optional<PreparedHostCall> prepared_call;
    if (!skips_host && (call_authorizer_ || call_finished_)) {
        prepared_call.emplace(prepareHostCall(request, http_req));
    }
    if (call_authorizer_ && prepared_call) {
        if (auto refused = askHostAboutPreparedCall(request, *prepared_call, http_req)) {
            return *refused;
        }
    }
    // The authorizer may reload (or otherwise change) the endpoint table on
    // this thread, which moves the pin to the new table. The call it allowed
    // still runs on the endpoint it was shown: pin the authorized table again.
    std::optional<ConfigManager::EndpointTablePin> authorized_pin;
    if (config_manager_->getEndpoints() != authorized_table) {
        authorized_pin.emplace(*config_manager_, authorized_table);
    }

    const auto started_at = std::chrono::steady_clock::now();
    MCPResponse response;
    response.id = request.id;

    CROW_LOG_DEBUG << "handleMessage called with method: '" << request.method << "'";

    try {
        // Methods removed in 2026-07-28: initialize (replaced by server/discover
        // + per-request _meta), ping and logging/setLevel (log level is per-
        // request _meta now). Reject them on the modern path; keep them on legacy.
        const bool modern = request.modern_era;
        // Methods that exist only on one era. Modern-only methods (server/discover
        // and the tasks extension) return -32601 on the legacy path so a legacy
        // client sees a normal "method not found"; legacy-only methods
        // (initialize, ping, logging/setLevel) return -32601 on the modern path.
        const bool is_modern_only = request.method == "server/discover"
            || request.method == "tasks/get" || request.method == "tasks/cancel";
        const bool is_legacy_only = request.method == "initialize"
            || request.method == "ping" || request.method == "logging/setLevel";
        if ((modern && is_legacy_only) || (!modern && is_modern_only)) {
            response.error = jsonRpcError(-32601, "Method not found: " + clientText(request.method));
        } else if (request.method == "server/discover") {
            response = handleServerDiscoverRequest(request, http_req);
        } else if (request.method == "tasks/get") {
            response = handleTasksGetRequest(request, http_req);
        } else if (request.method == "tasks/cancel") {
            response = handleTasksCancelRequest(request, http_req);
        } else if (request.method == "initialize") {
            response = handleInitializeRequest(request, http_req);
        } else if (request.method == "tools/list") {
            response = handleToolsListRequest(request, http_req);
        } else if (request.method == "tools/call") {
            response = handleToolsCallRequest(request, http_req);
        } else if (request.method == "resources/list") {
            response = handleResourcesListRequest(request, http_req);
        } else if (request.method == "resources/read") {
            response = handleResourcesReadRequest(request, http_req);
        } else if (request.method == "resources/templates/list") {
            response = handleResourcesTemplatesListRequest(request, http_req);
        } else if (request.method == "prompts/list") {
            response = handlePromptsListRequest(request, http_req);
        } else if (request.method == "prompts/get") {
            response = handlePromptsGetRequest(request, http_req);
        } else if (request.method == "logging/setLevel") {
            response = handleLoggingSetLevelRequest(request, http_req);
        } else if (request.method == "completion/complete") {
            response = handleCompletionCompleteRequest(request, http_req);
        } else if (request.method == "ping") {
            response = handlePingRequest(request, http_req);
        } else {
            response.error = jsonRpcError(-32601, "Method not found: " + clientText(request.method));
        }
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Error handling MCP method '" << request.method << "': " << e.what();
        response.error = jsonRpcError(-32603, "Internal error: " + std::string(e.what()));
    }

    if (call_finished_ && prepared_call) {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started_at).count();
        notifyCallFinished(prepared_call->view(http_req), response,
                           elapsed_ms < 0 ? std::int64_t{0} : static_cast<std::int64_t>(elapsed_ms));
    }

    return response;
}

MCPResponse MCPRouteHandlers::handleServerDiscoverRequest(const MCPRequest& request, const crow::request& http_req) const {
    MCPResponse response;
    response.id = request.id;

    try {
        crow::json::wvalue result;

        crow::json::wvalue versions = crow::json::wvalue::list();
        size_t i = 0;
        for (const auto* v : flapi::mcp::constants::MCP_SUPPORTED_VERSIONS) {
            versions[i++] = std::string(v);
        }
        result["supportedVersions"] = std::move(versions);

        // Advertise listChanged: true when plain-HTTP GET SSE is available
        // (false under TLS, where GET returns 405), and the Tasks extension.
        const bool list_changed = isSseSupported();
        result["capabilities"]["tools"]["listChanged"] = list_changed;
        result["capabilities"]["resources"]["subscribe"] = false;
        result["capabilities"]["resources"]["listChanged"] = list_changed;
        result["capabilities"]["prompts"]["listChanged"] = list_changed;
        result["capabilities"]["completions"] = crow::json::wvalue::object();
        result["capabilities"]["extensions"][flapi::mcp::constants::EXTENSION_TASKS] =
            crow::json::wvalue::object();
        if (config_manager_ && !config_manager_->liveDashboardsSnapshot()->empty()) {
            result["capabilities"]["extensions"]["io.modelcontextprotocol/ui"] = crow::json::wvalue::object();
        }

        std::string instructions = config_manager_->loadMCPInstructions();
        if (!instructions.empty()) {
            result["instructions"] = instructions;
        }

        result["_meta"][flapi::mcp::constants::META_SERVER_INFO]["name"] = server_info_.name;
        result["_meta"][flapi::mcp::constants::META_SERVER_INFO]["version"] = server_info_.version;

        response.result = result.dump();
    } catch (const std::exception& e) {
        response.error = jsonRpcError(-32603, "server/discover error: " + std::string(e.what()));
    }

    return response;
}

bool MCPRouteHandlers::clientSupportsTasks(const MCPRequest& request) {
    for (const auto& ext : request.meta_extensions) {
        if (ext == flapi::mcp::constants::EXTENSION_TASKS) {
            return true;
        }
    }
    return false;
}

crow::json::wvalue MCPRouteHandlers::taskToJson(const MCPTaskManager::Task& task) const {
    crow::json::wvalue t;
    t["taskId"] = task.task_id;
    switch (task.status) {
        case MCPTaskManager::Status::Working:   t["status"] = "working"; break;
        case MCPTaskManager::Status::Completed: t["status"] = "completed"; break;
        case MCPTaskManager::Status::Failed:    t["status"] = "failed"; break;
        case MCPTaskManager::Status::Cancelled: t["status"] = "cancelled"; break;
    }
    t["pollIntervalMs"] = static_cast<int64_t>(task.poll_interval_ms);
    t["ttlMs"] = static_cast<int64_t>(task.ttl_ms);
    if (!task.status_message.empty()) {
        t["statusMessage"] = task.status_message;
    }
    return t;
}

MCPResponse MCPRouteHandlers::handleTasksGetRequest(const MCPRequest& request, const crow::request& http_req) const {
    auto response = initResponse(request);
    try {
        std::string task_id;
        if (!extractRequiredStringParam(request.params, "taskId", task_id, response)) {
            return response;
        }
        const std::string principal = taskPrincipalOf(http_req);

        MCPTaskManager::Task task;
        bool found = false;
        if (!task_manager_ || !task_manager_->get(task_id, principal, task, found)) {
            // Not found and not-authorized are both reported as not found so a
            // task id cannot be probed across principals.
            response.error = jsonRpcError(-32602, "Task not found: " + task_id);
            return response;
        }

        crow::json::wvalue result;
        result["task"] = taskToJson(task);
        if (task.status == MCPTaskManager::Status::Completed) {
            result["result"] = crow::json::load(task.result_json);
        } else if (task.status == MCPTaskManager::Status::Failed) {
            result["error"] = task.error_message;
        }
        response.result = result.dump();
    } catch (const std::exception& e) {
        response.error = jsonRpcError(-32603, "tasks/get error: " + std::string(e.what()));
    }
    return response;
}

MCPResponse MCPRouteHandlers::handleTasksCancelRequest(const MCPRequest& request, const crow::request& http_req) const {
    auto response = initResponse(request);
    try {
        std::string task_id;
        if (!extractRequiredStringParam(request.params, "taskId", task_id, response)) {
            return response;
        }
        const std::string principal = taskPrincipalOf(http_req);

        const bool ok = task_manager_ && task_manager_->cancel(task_id, principal);
        if (!ok) {
            response.error = jsonRpcError(-32602, "Task not found: " + task_id);
            return response;
        }
        crow::json::wvalue result;
        result["taskId"] = task_id;
        // Why the task may not stop at once, as the host said (McpTaskHooks::on_cancel),
        // and report actual terminal status if the task had already finished.
        MCPTaskManager::Task task;
        bool found = false;
        if (task_manager_->get(task_id, principal, task, found)) {
            switch (task.status) {
                case MCPTaskManager::Status::Working:   result["status"] = "cancelling"; break;
                case MCPTaskManager::Status::Completed: result["status"] = "completed"; break;
                case MCPTaskManager::Status::Failed:    result["status"] = "failed"; break;
                case MCPTaskManager::Status::Cancelled: result["status"] = "cancelled"; break;
            }
            if (!task.status_message.empty()) {
                result["statusMessage"] = task.status_message;
            }
        } else {
            result["status"] = "cancelling";
        }
        response.result = result.dump();
    } catch (const std::exception& e) {
        response.error = jsonRpcError(-32603, "tasks/cancel error: " + std::string(e.what()));
    }
    return response;
}

MCPResponse MCPRouteHandlers::handleInitializeRequest(const MCPRequest& request, const crow::request&) const {
    MCPResponse response;
    response.id = request.id;

    try {
        // Extract client protocol version from request params
        std::string client_version = "2024-11-05";  // Default to oldest supported for compatibility
        if (request.params.count("protocolVersion") > 0) {
            auto version_value = request.params["protocolVersion"];
            if (version_value.t() == crow::json::type::String) {
                std::string version_str = version_value.dump();
                // Remove quotes if present
                if (version_str.length() >= 2 && version_str.front() == '"' && version_str.back() == '"') {
                    client_version = version_str.substr(1, version_str.length() - 2);
                } else {
                    client_version = version_str;
                }
            }
        }

        // Negotiate protocol version - select highest mutually supported version
        // Supported versions: 2024-11-05, 2025-03-26, 2025-06-18, 2025-11-25
        std::string negotiated_version = "2024-11-05";  // Minimum supported

        if (client_version == "2025-11-25" || client_version == "2025-06-18" ||
            client_version == "2025-03-26" || client_version == "2024-11-05") {
            // Client requested a supported version - use the minimum of client and server
            if (client_version == "2025-11-25") {
                negotiated_version = "2025-11-25";
            } else if (client_version == "2025-06-18") {
                negotiated_version = "2025-06-18";
            } else if (client_version == "2025-03-26") {
                negotiated_version = "2025-03-26";
            } else {
                negotiated_version = "2024-11-05";
            }
        } else {
            // Unknown version - try to handle gracefully by using latest server supports
            CROW_LOG_WARNING << "Client requested unknown protocol version: " << client_version
                           << ", using server default: " << server_info_.protocol_version;
            negotiated_version = server_info_.protocol_version;
        }

        CROW_LOG_DEBUG << "Protocol version negotiated - Client: " << client_version
                      << ", Server: " << server_info_.protocol_version
                      << ", Negotiated: " << negotiated_version;

        crow::json::wvalue result;
        result["protocolVersion"] = negotiated_version;
        result["capabilities"] = crow::json::wvalue();
        // listChanged is advertised as true when plain-HTTP GET SSE is available
        // (false under TLS, where GET returns 405).
        const bool list_changed = isSseSupported();
        result["capabilities"]["tools"] = crow::json::wvalue();
        result["capabilities"]["tools"]["listChanged"] = list_changed;
        result["capabilities"]["resources"] = crow::json::wvalue();
        result["capabilities"]["resources"]["subscribe"] = false;
        result["capabilities"]["resources"]["listChanged"] = list_changed;
        result["capabilities"]["prompts"] = crow::json::wvalue();
        result["capabilities"]["prompts"]["listChanged"] = list_changed;
        result["capabilities"]["logging"] = crow::json::wvalue::object();  // NEW in 2025-11-25; must serialize as {} — null fails strict client schema validation (#100)
        if (config_manager_ && !config_manager_->liveDashboardsSnapshot()->empty()) {
            result["capabilities"]["extensions"]["io.modelcontextprotocol/ui"] = crow::json::wvalue::object();
        }
        result["serverInfo"]["name"] = server_info_.name;
        result["serverInfo"]["version"] = server_info_.version;

        // Add instructions if configured
        std::string instructions = config_manager_->loadMCPInstructions();
        if (!instructions.empty()) {
            result["instructions"] = instructions;
            CROW_LOG_DEBUG << "Included MCP instructions in initialize response ("
                           << instructions.length() << " characters)";
        }

        response.result = result.dump();
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Initialize error: " << e.what();
        response.error = jsonRpcError(-32603, "Initialize error: " + std::string(e.what()));
    }

    return response;
}

MCPResponse MCPRouteHandlers::handleToolsListRequest(const MCPRequest& request, const crow::request& http_req) const {
    auto response = initResponse(request);
    // NOTE: http_req is available here for authentication when needed

    try {
        auto tool_definitions = getToolDefinitionsFromConfig();
        CROW_LOG_DEBUG << "Tools list request: found " << tool_definitions.size() << " tools";

        // Filter dashboard tool descriptions (and omit dashboard tools when
        // the caller has zero authorized dashboards) so restricted dashboard
        // metadata is never leaked via tools/list (Dashboards V-05).
        const auto all_dashboards = config_manager_ ? config_manager_->liveDashboardsSnapshot() : nullptr;
        if (all_dashboards && !all_dashboards->empty()) {
            const auto visible_dashboards = getVisibleDashboards(http_req);
            if (visible_dashboards.size() < all_dashboards->size()) {
                std::vector<crow::json::wvalue> filtered_tools;
                filtered_tools.reserve(tool_definitions.size());
                for (auto& def : tool_definitions) {
                    auto parsed = crow::json::load(def.dump());
                    const std::string name = parsed ? stringMember(parsed, "name") : std::string();
                    const bool is_dash_tool =
                        (name == "dashboard_panel" || name == "open_dashboard" ||
                         name == "set_dashboard_view" || name == "render_dashboard_view");
                    if (!is_dash_tool) {
                        filtered_tools.push_back(std::move(def));
                        continue;
                    }
                    if (visible_dashboards.empty()) {
                        continue;
                    }
                    if (name == "dashboard_panel") {
                        def["description"] = buildDashboardToolDescription(visible_dashboards);
                    } else if (name == "open_dashboard") {
                        def["description"] = buildOpenDashboardToolDescription(visible_dashboards);
                    } else if (name == "set_dashboard_view") {
                        def["description"] = buildSetDashboardViewToolDescription(visible_dashboards);
                    } else if (name == "render_dashboard_view") {
                        def["description"] = buildRenderDashboardViewToolDescription(visible_dashboards);
                    }
                    filtered_tools.push_back(std::move(def));
                }
                tool_definitions = std::move(filtered_tools);
            }
        }

        if (list_filter_) {
            // Before pagination: pages are cut from what this caller may see.
            const McpPrincipal principal = principalOf(http_req);
            const auto endpoints = config_manager_->getEndpoints();
            std::vector<crow::json::wvalue> shown;
            for (auto& def : tool_definitions) {
                auto parsed = crow::json::load(def.dump());
                const std::string name = parsed ? stringMember(parsed, "name") : std::string();
                const EndpointConfig* endpoint = nullptr;
                for (const auto& e : *endpoints) {
                    if (e.isMCPTool() && e.mcp_tool->name == name) {
                        endpoint = &e;
                        break;
                    }
                }
                if (hostListsItem(McpListItem{McpListItem::Kind::Tool, request.method, name, http_req, principal, endpoint})) {
                    shown.push_back(std::move(def));
                }
            }
            tool_definitions = std::move(shown);
        }

        size_t offset = 0, count = tool_definitions.size();
        std::string next_cursor;
        if (!applyPagination(request, tool_definitions.size(), offset, count, next_cursor, response)) {
            return response;
        }

        crow::json::wvalue result;
        crow::json::wvalue tools_array = crow::json::wvalue::list();

        const auto endpoints_for_ui = config_manager_ ? config_manager_->getEndpoints() : nullptr;
        const bool client_supports_mcp_app = sessionSupportsMcpApp(request, http_req);
        for (size_t i = 0; i < count; ++i) {
            auto def = crow::json::load(tool_definitions[offset + i].dump());
            crow::json::wvalue tool_def(def);
            // Attach a learned outputSchema when this tool has returned rows at
            // least once (endpoint tools only; config tools carry their own).
            if (def && def.has("name")) {
                const std::string name_str = def["name"].s();
                if (!def.has("outputSchema")) {
                    std::string schema = getCachedOutputSchema(name_str);
                    if (!schema.empty()) {
                        tool_def["outputSchema"] = crow::json::load(schema);
                    }
                }
                if (client_supports_mcp_app && endpoints_for_ui) {
                    for (const auto& e : *endpoints_for_ui) {
                        if (e.isMCPTool() && e.mcp_tool->name == name_str) {
                            if (auto ui_uri = resolveToolUiResourceUri(&e)) {
                                tool_def["_meta"]["ui"]["resourceUri"] = *ui_uri;
                            }
                            break;
                        }
                    }
                }
            }
            tools_array[i] = std::move(tool_def);
        }

        result["tools"] = std::move(tools_array);
        if (!next_cursor.empty()) {
            result["nextCursor"] = next_cursor;
        }

        response.result = result.dump();
        CROW_LOG_DEBUG << "Tools list response: " << response.result;
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Tools list error: " << e.what();
        response.error = jsonRpcError(-32603, "Tools list error: " + std::string(e.what()));
    }

    return response;
}

MCPResponse MCPRouteHandlers::handleToolsCallRequest(const MCPRequest& request, const crow::request& http_req) const {
    auto response = initResponse(request);
    // NOTE: http_req is available here for authentication when needed

    try {
        // Extract tool name from params
        std::string tool_name;
        if (!extractRequiredStringParam(request.params, "name", tool_name, response)) {
            return response;
        }

        // Extract arguments from params
        crow::json::wvalue arguments;
        if (request.params.count("arguments") > 0) {
            arguments = crow::json::wvalue(request.params["arguments"]);
        } else {
            arguments = crow::json::wvalue::object();
        }

        CROW_LOG_DEBUG << "Tool call request: " << tool_name;

        // Check if this is a config tool (starts with "flapi_")
        if (tool_name.find("flapi_") == 0) {
            // Config tool - use ConfigToolAdapter
            if (config_tool_adapter_) {
                // The config-service token. X-Config-Token first, as the REST
                // config service accepts it: with MCP auth enabled the
                // Authorization header already carries the MCP credential, and
                // one header cannot carry both - reading only Bearer made the
                // flapi_* tools unusable exactly when MCP was secured.
                std::string auth_token = http_req.get_header_value("X-Config-Token");
                if (auth_token.empty() && http_req.headers.count("Authorization") > 0) {
                    auto auth_header = http_req.get_header_value("Authorization");
                    if (auth_header.find("Bearer ") == 0) {
                        auth_token = auth_header.substr(7);
                    }
                }

                auto config_result = config_tool_adapter_->executeTool(tool_name, arguments, auth_token);

                if (config_result.success) {
                    // Convert result to MCP format using ContentResponse
                    mcp::ContentResponse content_response;
                    content_response.addText(config_result.result);
                    crow::json::wvalue mcp_result = content_response.toJson();
                    response.result = mcp_result.dump();
                } else if (config_result.error_code == -32001) {
                    // A missing/rejected config-service token is an AUTH error,
                    // not an internal one: -32603 "Tool execution failed:
                    // Authentication validation failed" sent clients looking for
                    // a server bug. -32001 is the adapter's auth code.
                    response.error = jsonRpcError(-32001, config_result.error_message);
                } else {
                    // Config-service (flapi_*) tools are management operations;
                    // their failures stay JSON-RPC errors (isError is reserved for
                    // data/endpoint tool execution the model can self-correct).
                    response.error = jsonRpcError(-32603, "Tool execution failed: " + config_result.error_message);
                }
            } else {
                response.error = jsonRpcError(-32603, "Tool execution failed: Config tools not available");
            }
        } else if ((tool_name == "open_dashboard" || tool_name == "set_dashboard_view") &&
                   config_manager_ && !config_manager_->getDashboards()->empty()) {
            handleDashboardViewTool(tool_name, arguments, request, http_req, response);
        } else if ((tool_name == "dashboard_panel" || tool_name == "render_dashboard_view") &&
                   config_manager_ && db_manager_ &&
                   !config_manager_->getDashboards()->empty()) {
            if (auto* rc = RequestContextScope::current()) {
                rc->mcp_tool = tool_name;
            }
            const std::string raw_args = arguments.dump();
            auto args_r = crow::json::load(raw_args);
            if (!args_r || args_r.t() != crow::json::type::Object || !args_r.has("dashboard") ||
                args_r["dashboard"].t() != crow::json::type::String) {
                response.error = jsonRpcError(-32602, "Missing or invalid 'dashboard' parameter");
                response.http_status = 400;
                return response;
            }
            const std::string dash_id = args_r["dashboard"].s();
            const auto dash = config_manager_->getDashboardById(dash_id);
            if (!dash) {
                response.error = jsonRpcError(-32602, "Unknown dashboard '" + dash_id + "'");
                response.http_status = 400;
                return response;
            }
            if (auto denial = authorizeMCPEntity(
                    http_req, dash->allowed_roles, "Dashboard '" + dash->id + "'")) {
                setPermissionDenied(response, http_req, "Permission denied: " + *denial);
                return response;
            }
            if (args_r.has("view")) {
                const auto vres = DashboardViewValidator::validateAndNormalize(
                    *dash, &args_r["view"], /*require_view=*/false);
                if (!vres.valid) {
                    response.error = jsonRpcError(vres.error_code, vres.error_message);
                    response.http_status = vres.http_status;
                    return response;
                }
            }
            std::vector<std::string> user_roles;
            if (auth_handler_) {
                user_roles = MCPToolHandler::parseRolesFromContext(
                    mcpAuthContextFrom(auth_handler_->authenticate(http_req)));
            }
            const bool enforce_rbac = config_manager_->getMCPConfig().auth.enabled && !host_authorizes_calls_;
            const auto exec_res = (tool_name == "render_dashboard_view")
                                      ? DashboardFallback::renderView(*dash, args_r, user_roles, enforce_rbac, *db_manager_)
                                      : DashboardExecutor::execute(*dash, args_r, user_roles, enforce_rbac, *db_manager_);
            if (!exec_res.success) {
                if (exec_res.http_status == 403) {
                    setPermissionDenied(response, http_req, "Permission denied: " + exec_res.error_message);
                } else if (exec_res.error_code == -32602) {
                    response.error = jsonRpcError(-32602, exec_res.error_message);
                    response.http_status = 400;
                } else {
                    mcp::ContentResponse cr;
                    cr.addText(exec_res.error_message);
                    cr.setError(true);
                    response.result = cr.toJson().dump();
                }
            } else {
                if (auto* rc = RequestContextScope::current()) {
                    rc->row_count = static_cast<int64_t>(exec_res.row_count);
                }
                mcp::ContentResponse cr;
                cr.addText(exec_res.structured_json);
                std::string out = cr.toJson().dump();
                const auto close_brace = out.find_last_of('}');
                response.result = out.substr(0, close_brace) + ",\"structuredContent\":" +
                                  exec_res.structured_json + out.substr(close_brace);
            }
        } else {
            // Endpoint tool - use MCPToolHandler
            if (tool_handler_) {
                MCPToolCallRequest tool_request;
                tool_request.tool_name = tool_name;
                // Record the name ONLY once it has been resolved against the
                // configured endpoints. Until then it is caller-controlled, and
                // it is appended to the span name and exported as
                // gen_ai.tool.name at the DEFAULT capture tier - so an
                // unvalidated name is both leaked content and an unbounded
                // metric dimension. Unknown names collapse to one bucket, the
                // same treatment knownMcpMethodOrUnknown() gives `method`.
                if (auto* rc = RequestContextScope::current()) {
                    rc->mcp_tool = tool_handler_->isKnownTool(tool_name)
                                       ? tool_name
                                       : std::string("<unknown_tool>");
                }
                tool_request.arguments = crow::json::wvalue(arguments);

                // Plumb authenticated caller's identity into the tool request:
                //  - roles for W2.1 per-tool RBAC
                //  - username for W1.3 audit log and W2.5 per-tool rate-limit
                //    principal keying
                if (auth_handler_) {
                    tool_request.context =
                        mcpAuthContextFrom(auth_handler_->authenticate(http_req));
                }

                // MCP 2026-07-28 Tasks: run the tool as a durable task when it is
                // configured async (or async-after) AND the client declared the
                // tasks capability. A client that cannot poll never sees a task —
                // it falls through to the synchronous path below.
                const EndpointConfig* ep = nullptr;
                const auto endpoint_table = config_manager_->getEndpoints();
                for (const auto& e : *endpoint_table) {
                    if (e.isMCPTool() && e.mcp_tool->name == tool_name) {
                        ep = &e;
                        break;
                    }
                }
                const bool tool_async = ep && ep->mcp_tool
                    && (ep->mcp_tool->async || ep->mcp_tool->async_after_ms > 0);
                // `_dryRun: true` previews the rendered SQL inline and never submits
                // an async task (V-13).
                const auto parsed_args = crow::json::load(arguments.dump());
                const bool is_dry_run_call = parsed_args && parsed_args.t() == crow::json::type::Object &&
                    parsed_args.has("_dryRun") && parsed_args["_dryRun"].t() == crow::json::type::True;
                if (request.modern_era && clientSupportsTasks(request) && tool_async
                    && !is_dry_run_call && task_manager_ && tool_handler_) {
                    const auto& mcp_cfg = config_manager_->getMCPConfig();
                    // RBAC BEFORE submitting: otherwise a denied-but-authenticated
                    // caller would still get a taskId and consume a queue slot, and
                    // the error surface would differ from the synchronous 403. Run
                    // the same per-tool policy the sync path applies inside
                    // executeTool, up front - unless the host's authorizer is
                    // the only authorization (it was asked already).
                    if (!host_authorizes_calls_) {
                        const bool mcp_auth_enabled = mcp_cfg.auth.enabled;
                        const auto user_roles = MCPToolHandler::parseRolesFromContext(tool_request.context);
                        MCPAuthorizationPolicy policy;
                        auto decision = policy.authorize(*ep, user_roles, mcp_auth_enabled);
                        if (!decision.allowed) {
                            setPermissionDenied(response, http_req, "Permission denied: " + decision.reason);
                            return response;
                        }
                    }
                    std::string principal = "anonymous";
                    auto pit = tool_request.context.find("auth.username");
                    if (pit != tool_request.context.end() && !pit->second.empty()) {
                        principal = pit->second;
                    }
                    // The host's part in the task (Embedder::Options::mcp_task_hooks),
                    // asked here, on the thread its authorizer ran on.
                    McpTaskHooks hooks;
                    if (task_hooks_) {
                        try {
                            hooks = task_hooks_(tool_name, principal);
                        } catch (const std::exception& e) {
                            CROW_LOG_ERROR << "the host could not start a task for " << clientText(tool_name) << ": "
                                           << e.what();
                            response.error = jsonRpcError(-32603, "Internal error: the host could not start the task");
                            return response;
                        } catch (...) {
                            CROW_LOG_ERROR << "the host could not start a task for " << clientText(tool_name);
                            response.error = jsonRpcError(-32603, "Internal error: the host could not start the task");
                            return response;
                        }
                    }
                    const std::string new_task_id = MCPTaskManager::newTaskId();
                    // Resolve UI resource URI on the request thread before moving work off-thread
                    // so the worker never references `request`, `http_req`, or `ep`.
                    const std::optional<std::string> async_ui_uri =
                        sessionSupportsMcpApp(request, http_req) ? resolveToolUiResourceUri(ep) : std::nullopt;
                    // The work runs the tool and serializes the same envelope a
                    // synchronous call would (content + structuredContent, or an
                    // isError text block on failure).
                    MCPToolHandler* handler = tool_handler_.get();
                    // The task runs on another thread, later: on the table this
                    // call was authorized against, not on whatever a reload has
                    // published since.
                    auto work = [handler, tool_request, cm = config_manager_,
                                 table = config_manager_->endpointsSnapshot(), around = hooks.around,
                                 new_task_id, async_ui_uri](
                                    const std::atomic<bool>&,
                                    const MCPTaskManager::SetInterrupt& set_interrupt) -> std::string {
                        ConfigManager::EndpointTablePin endpoint_pin(*cm, table);
                        // Publish a preemptive-cancel hook: tasks/cancel and
                        // shutdown interrupt the DuckDB query running on THIS
                        // worker thread (the executor self-registers under this
                        // id for the duration of its query — see issue #111).
                        set_interrupt([tid = std::this_thread::get_id()]() {
                            interruptActiveExecutor(tid);
                        });
                        bool tool_failed = false;
                        std::string tool_error;
                        const std::function<std::string()> run = [&]() -> std::string {
                            auto r = handler->executeTool(tool_request);
                            if (r.success) {
                                std::string json = toolSuccessResultJson(r.result, r.metadata);
                                if (async_ui_uri) {
                                    json = attachToolUiMeta(json, *async_ui_uri);
                                }
                                return json;
                            }
                            tool_failed = true;
                            tool_error = r.error_message;
                            mcp::ContentResponse cr;
                            cr.addText(r.error_message);
                            cr.setError(true);
                            return cr.toJson().dump();
                        };
                        std::string encoded = around ? around(new_task_id, run) : run();
                        if (tool_failed) {
                            throw std::runtime_error(tool_error);
                        }
                        return encoded;
                    };
                    MCPTaskManager::OnCancel on_cancel;
                    if (hooks.on_cancel) {
                        on_cancel = [ask = hooks.on_cancel, new_task_id]() { return ask(new_task_id); };
                    }

                    std::string task_id = task_manager_->submit(
                        tool_name, principal,
                        mcp_cfg.tasks_default_ttl_ms, mcp_cfg.tasks_poll_interval_ms, work,
                        std::move(on_cancel), new_task_id);
                    if (task_id.empty()) {
                        response.error = jsonRpcError(-32603,
                            "Task queue is full; retry shortly");
                        return response;
                    }

                    // async-after: give the work a synchronous grace period; if it
                    // finishes in time, return the result inline, else hand back a
                    // task. Pure `async` returns the task immediately.
                    if (!ep->mcp_tool->async && ep->mcp_tool->async_after_ms > 0) {
                        const auto deadline = std::chrono::steady_clock::now()
                            + std::chrono::milliseconds(ep->mcp_tool->async_after_ms);
                        while (std::chrono::steady_clock::now() < deadline) {
                            MCPTaskManager::Task t;
                            bool found = false;
                            if (task_manager_->get(task_id, principal, t, found)
                                && t.status != MCPTaskManager::Status::Working) {
                                // Reached a terminal state within the grace window:
                                // return the result inline if completed, otherwise
                                // stop waiting and hand back the task (whose status
                                // is failed/cancelled) so the client polls it.
                                if (t.status == MCPTaskManager::Status::Completed) {
                                    response.result = t.result_json;
                                    return response;
                                }
                                break;
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        }
                    }

                    crow::json::wvalue task_result;
                    MCPTaskManager::Task t;
                    bool found = false;
                    task_manager_->get(task_id, principal, t, found);
                    task_result["task"] = taskToJson(t);
                    response.result = task_result.dump();
                    return response;
                }

                auto result = tool_handler_->executeTool(tool_request);

                if (result.success) {
                    // Convert result to MCP format using ContentResponse. The
                    // serialized rows are also attached as structuredContent so
                    // a client gets machine-readable JSON without re-parsing the
                    // text block.
                    const auto dry = result.metadata.find("dry_run");
                    const bool is_dry_run = dry != result.metadata.end() && dry->second == "true";
                    auto parsed_rows = is_dry_run ? crow::json::load(result.result) : crow::json::rvalue();
                    if (parsed_rows && is_dry_run) {
                        mcp::ContentResponse content_response;
                        content_response.addText(result.result);
                        crow::json::wvalue structured(parsed_rows);
                        content_response.setStructuredContent(std::move(structured));
                        response.result = content_response.toJson().dump();
                    } else {
                        std::string json = toolSuccessResultJson(result.result, result.metadata);
                        if (sessionSupportsMcpApp(request, http_req)) {
                            const auto eps = config_manager_ ? config_manager_->getEndpoints() : nullptr;
                            if (eps) {
                                for (const auto& e : *eps) {
                                    if (e.isMCPTool() && e.mcp_tool->name == tool_name) {
                                        if (auto ui_uri = resolveToolUiResourceUri(&e)) {
                                            json = attachToolUiMeta(json, *ui_uri);
                                        }
                                        break;
                                    }
                                }
                            }
                        }
                        response.result = std::move(json);
                    }
                    // Learn this tool's outputSchema from the real result columns
                    // so a subsequent tools/list can advertise it - never from a
                    // dry-run preview, whose shape is not the tool's.
                    if (!is_dry_run) {
                        cacheOutputSchemaFromRows(tool_name, result.result,
                                                  result.metadata.count(kTruncatedMetadataKey) > 0,
                                                  result.varying_types);
                    }
                } else if (result.failure_kind == MCPToolExecutionResult::FailureKind::NotFound) {
                    // Unknown tool is a protocol-level error the model cannot fix.
                    response.error = jsonRpcError(-32602, result.error_message);
                } else if (result.failure_kind == MCPToolExecutionResult::FailureKind::PermissionDenied) {
                    // RBAC denial: the caller authenticated (Layer 1) but lacks
                    // the tool's role → HTTP 403 insufficient_scope (RFC 6750).
                    setPermissionDenied(response, http_req, result.error_message);
                } else if (result.failure_kind == MCPToolExecutionResult::FailureKind::ServiceUnavailable) {
                    response.error = jsonRpcError(-32000, result.error_message);
                    response.http_status = 503;
                } else {
                    // Tool-execution failures the model CAN act on (bad
                    // arguments, a SQL/runtime error, a rate limit) are returned
                    // as a normal result with isError:true, per the MCP spec, so
                    // the error text reaches the model instead of an opaque
                    // protocol failure.
                    mcp::ContentResponse content_response;
                    std::string message = result.error_message;
                    auto rl = result.metadata.find("retry_after_seconds");
                    if (rl != result.metadata.end()) {
                        message += " (retry_after_seconds=" + rl->second + ")";
                    }
                    content_response.addText(message);
                    content_response.setError(true);
                    crow::json::wvalue mcp_result = content_response.toJson();
                    response.result = mcp_result.dump();
                }
            } else {
                response.error = jsonRpcError(-32601, "Tool handler not available");
            }
        }
    } catch (const std::exception& e) {
        // Detail to the log only, like the tool's own failures (see
        // MCPToolHandler::executeToolImpl): it can name files and SQL.
        CROW_LOG_ERROR << "Tool call error: " << e.what();
        std::string message = "Tool call failed on the server. The details are in the server log";
        if (const auto* rc = RequestContextScope::current()) {
            message += " under request_id " + std::string(rc->requestIdView());
        }
        response.error = jsonRpcError(-32603, message + ".");
    }

    return response;
}

MCPResponse MCPRouteHandlers::handleResourcesListRequest(const MCPRequest& request, const crow::request& http_req) const {
    auto response = initResponse(request);
    // NOTE: http_req is available here for authentication when needed

    try {
        auto resource_definitions = getResourceDefinitionsFromConfig();
        const auto all_dashboards = config_manager_ ? config_manager_->liveDashboardsSnapshot() : nullptr;
        std::vector<DashboardConfig> visible_dashboards;
        std::unordered_set<std::string> visible_dashboard_uris;
        if (all_dashboards && !all_dashboards->empty()) {
            visible_dashboards = getVisibleDashboards(http_req);
            for (const auto& d : visible_dashboards) {
                visible_dashboard_uris.insert(d.resourceUri());
            }
            if (visible_dashboards.size() < all_dashboards->size()) {
                std::vector<crow::json::wvalue> filtered;
                filtered.reserve(resource_definitions.size());
                for (auto& def : resource_definitions) {
                    auto parsed = crow::json::load(def.dump());
                    const std::string uri = parsed ? stringMember(parsed, "uri") : std::string();
                    if (uri.rfind("flapi://dashboards/", 0) == 0 && visible_dashboard_uris.count(uri) == 0) {
                        continue;
                    }
                    filtered.push_back(std::move(def));
                }
                resource_definitions = std::move(filtered);
            }
        }
        if (sessionSupportsMcpApp(request, http_req) && config_manager_) {
            for (const auto& d : visible_dashboards) {
                crow::json::wvalue ui_def;
                ui_def["name"] = d.id + "-ui";
                ui_def["description"] = "Interactive MCP App UI for dashboard " + d.id;
                ui_def["mimeType"] = "text/html;profile=mcp-app";
                ui_def["uri"] = d.uiResourceUri();
                resource_definitions.push_back(std::move(ui_def));
            }
        }
        if (sessionSupportsMcpApp(request, http_req) && ui_apps_provider_) {
            try {
                for (const auto& app : ui_apps_provider_()) {
                    if (app.uri.empty()) {
                        continue;
                    }
                    crow::json::wvalue ui_def;
                    ui_def["name"] = app.name.empty() ? app.uri : app.name;
                    ui_def["description"] = app.description;
                    ui_def["mimeType"] = app.mime_type.empty() ? "text/html;profile=mcp-app" : app.mime_type;
                    ui_def["uri"] = app.uri;
                    resource_definitions.push_back(std::move(ui_def));
                }
            } catch (const std::exception& e) {
                CROW_LOG_ERROR << "the host's MCP UI apps provider failed: " << e.what();
            } catch (...) {
                CROW_LOG_ERROR << "the host's MCP UI apps provider failed";
            }
        }
        if (list_filter_) {
            // Before pagination: pages are cut from what this caller may see.
            const McpPrincipal principal = principalOf(http_req);
            const auto endpoints = config_manager_->getEndpoints();
            std::vector<crow::json::wvalue> shown;
            for (auto& def : resource_definitions) {
                auto parsed = crow::json::load(def.dump());
                const std::string uri = parsed ? stringMember(parsed, "uri") : std::string();
                const std::string resource_name =
                    uri.rfind("flapi://", 0) == 0 ? uri.substr(std::string("flapi://").size()) : std::string();
                const EndpointConfig* endpoint = nullptr;
                for (const auto& e : *endpoints) {
                    if (e.isMCPResource() && e.mcp_resource->name == resource_name) {
                        endpoint = &e;
                        break;
                    }
                }
                if (hostListsItem(McpListItem{McpListItem::Kind::Resource, request.method, uri, http_req, principal, endpoint})) {
                    shown.push_back(std::move(def));
                }
            }
            resource_definitions = std::move(shown);
        }

        size_t offset = 0, count = resource_definitions.size();
        std::string next_cursor;
        if (!applyPagination(request, resource_definitions.size(), offset, count, next_cursor, response)) {
            return response;
        }

        crow::json::wvalue result;
        crow::json::wvalue resources_array = crow::json::wvalue::list();

        for (size_t i = 0; i < count; ++i) {
            resources_array[i] = crow::json::wvalue(resource_definitions[offset + i]);
        }

        result["resources"] = std::move(resources_array);
        if (!next_cursor.empty()) {
            result["nextCursor"] = next_cursor;
        }

        response.result = result.dump();
    } catch (const std::exception& e) {
        response.error = jsonRpcError(-32603, "Resources list error: " + std::string(e.what()));
    }

    return response;
}

MCPResponse MCPRouteHandlers::handleResourcesTemplatesListRequest(const MCPRequest& request, const crow::request& http_req) const {
    auto response = initResponse(request);

    try {
        // Collect resources that declare a uri-template.
        std::vector<crow::json::wvalue> templates;
        const auto endpoint_table = config_manager_->getEndpoints();
        const McpPrincipal principal = list_filter_ ? principalOf(http_req) : McpPrincipal{};
        for (const auto& endpoint : *endpoint_table) {
            if (endpoint.isMCPResource() && !endpoint.mcp_resource->uri_template.empty()) {
                if (list_filter_
                    && !hostListsItem(McpListItem{McpListItem::Kind::Resource, request.method,
                                                  endpoint.mcp_resource->uri_template, http_req, principal, &endpoint})) {
                    continue;
                }
                crow::json::wvalue t;
                t["uriTemplate"] = endpoint.mcp_resource->uri_template;
                t["name"] = endpoint.mcp_resource->name;
                t["description"] = endpoint.mcp_resource->description;
                t["mimeType"] = endpoint.mcp_resource->mime_type;
                templates.push_back(std::move(t));
            }
        }

        size_t offset = 0, count = templates.size();
        std::string next_cursor;
        if (!applyPagination(request, templates.size(), offset, count, next_cursor, response)) {
            return response;
        }

        crow::json::wvalue result;
        crow::json::wvalue arr = crow::json::wvalue::list();
        for (size_t i = 0; i < count; ++i) {
            arr[i] = crow::json::wvalue(templates[offset + i]);
        }
        result["resourceTemplates"] = std::move(arr);
        if (!next_cursor.empty()) {
            result["nextCursor"] = next_cursor;
        }
        response.result = result.dump();
    } catch (const std::exception& e) {
        response.error = jsonRpcError(-32603, "Resource templates list error: " + std::string(e.what()));
    }

    return response;
}

MCPResponse MCPRouteHandlers::handleResourcesReadRequest(const MCPRequest& request, const crow::request& http_req) const {
    auto response = initResponse(request);
    // NOTE: http_req is available here for authentication when needed

    try {
        // Extract resource URI from params
        std::string resource_uri;
        if (!extractRequiredStringParam(request.params, "uri", resource_uri, response)) {
            return response;
        }
        CROW_LOG_DEBUG << "Resource read request: " << resource_uri;

        static constexpr const char kDashboardUriPrefix[] = "flapi://dashboards/";
        static constexpr const char kDashboardUiUriPrefix[] = "ui://flapi/dashboards/";
        if (resource_uri.rfind(kDashboardUriPrefix, 0) == 0) {
            const std::string dash_id = resource_uri.substr(sizeof(kDashboardUriPrefix) - 1);
            const auto dash = config_manager_ ? config_manager_->getDashboardById(dash_id) : std::nullopt;
            if (!dash) {
                response.error = jsonRpcError(-32602, "Resource not found: " + resource_uri);
                return response;
            }
            if (auto denial = authorizeMCPEntity(
                    http_req, dash->allowed_roles, "Dashboard '" + dash->id + "'")) {
                CROW_LOG_WARNING << "MCP resources/read denied for dashboard '"
                                 << dash->id << "': " << *denial;
                setPermissionDenied(response, http_req, "Permission denied: " + *denial);
                return response;
            }
            crow::json::wvalue content;
            content["uri"] = resource_uri;
            content["mimeType"] = "application/json";
            content["text"] = serializeDescribingResourceJson(*dash);
            crow::json::wvalue contents = crow::json::wvalue::list();
            contents[0] = std::move(content);
            crow::json::wvalue result;
            result["contents"] = std::move(contents);
            response.result = result.dump();
            return response;
        }
        if (resource_uri.rfind(kDashboardUiUriPrefix, 0) == 0) {
            const std::string dash_id = resource_uri.substr(sizeof(kDashboardUiUriPrefix) - 1);
            const auto dash = config_manager_ ? config_manager_->getDashboardById(dash_id) : std::nullopt;
            if (!dash) {
                response.error = jsonRpcError(-32602, "Resource not found: " + resource_uri);
                return response;
            }
            if (auto denial = authorizeMCPEntity(
                    http_req, dash->allowed_roles, "Dashboard '" + dash->id + "'")) {
                CROW_LOG_WARNING << "MCP resources/read ui:// denied for dashboard '"
                                 << dash->id << "': " << *denial;
                setPermissionDenied(response, http_req, "Permission denied: " + *denial);
                return response;
            }
            const std::string self_origin = DashboardAppHandler::buildSelfOriginFromRequest(
                http_req, config_manager_->getHttpPort(), config_manager_->getHttpsConfig().enabled);
            const std::string assets_ver = config_manager_->getDashboardsGlobalConfig().ui_assets_version;
            crow::json::wvalue content;
            content["uri"] = resource_uri;
            content["mimeType"] = "text/html;profile=mcp-app";
            content["text"] = DashboardAppHandler::renderUiShellHtml(*dash, self_origin, assets_ver);
            content["_meta"] = DashboardAppHandler::buildUiResourceMeta(self_origin);
            crow::json::wvalue contents = crow::json::wvalue::list();
            contents[0] = std::move(content);
            crow::json::wvalue result;
            result["contents"] = std::move(contents);
            response.result = result.dump();
            return response;
        }

        // Host-provided MCP App resources (ui://...). `askHostAboutPreparedCall`
        // has already run `authorize_mcp_call` before dispatch reaches here.
        if (ui_resource_provider_ && resource_uri.rfind("ui://", 0) == 0) {
            std::optional<HostMcpUiResource> host_res;
            try {
                host_res = ui_resource_provider_(resource_uri, http_req);
            } catch (const std::exception& e) {
                CROW_LOG_ERROR << "the host's MCP UI resource provider failed for '"
                               << clientText(resource_uri) << "': " << e.what();
                response.error = jsonRpcError(-32603, "Internal error: failed to load UI resource");
                return response;
            } catch (...) {
                CROW_LOG_ERROR << "the host's MCP UI resource provider failed for '"
                               << clientText(resource_uri) << "'";
                response.error = jsonRpcError(-32603, "Internal error: failed to load UI resource");
                return response;
            }
            if (host_res) {
                const std::string self_origin = DashboardAppHandler::buildSelfOriginFromRequest(
                    http_req, config_manager_->getHttpPort(), config_manager_->getHttpsConfig().enabled);
                crow::json::wvalue content;
                content["uri"] = host_res->uri.empty() ? resource_uri : host_res->uri;
                content["mimeType"] =
                    host_res->mime_type.empty() ? "text/html;profile=mcp-app" : host_res->mime_type;
                content["text"] = host_res->html;
                content["_meta"] = DashboardAppHandler::buildUiResourceMeta(self_origin, host_res->csp_connect_src);
                crow::json::wvalue contents = crow::json::wvalue::list();
                contents[0] = std::move(content);
                crow::json::wvalue result;
                result["contents"] = std::move(contents);
                response.result = result.dump();
                return response;
            }
        }

        // Find the resource configuration by URI (exact or uri-template match).
        std::map<std::string, std::string> bound_params;
        auto resource_config = findResourceByURI(resource_uri, bound_params);
        if (!resource_config) {
            response.error = jsonRpcError(-32602, "Resource not found: " + resource_uri);
            return response;
        }

        // Layer-2 per-resource RBAC. Without this, resources/read executed the
        // query with no authorization behind the Layer-1 method check — so an
        // anonymous caller who reached this handler could read any resource's
        // full result. Runs before executing the query.
        if (auto denial = authorizeMCPEntity(
                http_req, resource_config->mcp_resource->allowed_roles,
                "Resource '" + resource_config->mcp_resource->name + "'")) {
            CROW_LOG_WARNING << "MCP resources/read denied for '"
                             << resource_config->mcp_resource->name << "': " << *denial;
            // The caller already passed Layer-1 authentication to reach here, so
            // a role denial is an authorization failure: HTTP 403 with
            // error="insufficient_scope" (RFC 6750).
            setPermissionDenied(response, http_req, "Permission denied: " + *denial);
            return response;
        }

        CROW_LOG_DEBUG << "Reading resource: " << resource_config->mcp_resource->name;

        // Defaults + the field validators, exactly as tools/call runs them. The
        // uri-template values used to reach the template unvalidated, so a
        // field's regex/enum - the guard in front of `{{{ params.x }}}` - did
        // not apply on this surface. Runs before the auth injection below, so
        // the injected `__auth_*` are not mistaken for unknown parameters.
        if (const auto invalid = validateMcpParams(*resource_config, bound_params); !invalid.empty()) {
            CROW_LOG_WARNING << "MCP resources/read rejected for '"
                             << resource_config->mcp_resource->name << "': " << invalid;
            response.error = jsonRpcError(
                -32602, "Invalid parameters for resource '" + resource_config->mcp_resource->name +
                            "': " + invalid);
            return response;
        }

        if (auto cache_manager = db_manager_->getCacheManager()) {
            if (auto readiness = cache_manager->readinessBlock(config_manager_, *resource_config)) {
                auto body = CacheManager::readinessBlockJson(*readiness);
                response.error = jsonRpcError(-32000, body.dump());
                response.http_status = 503;
                return response;
            }
        }

        // The identity, on this surface too.
        //
        // resources/read authenticated the caller and applied per-resource
        // RBAC, and then passed `bound_params` straight into executeQuery with
        // no `__auth_*` strip and no injection - so `auth.*` was
        // unconditionally empty here. The documented
        // `{{#auth.username}}WHERE tenant = '...'{{/auth.username}}` filter
        // rendered NOTHING and returned every tenant's rows to any
        // authenticated caller: the identical failure to the one fixed for
        // tools/call, one protocol method over, because that fix was made
        // inline in MCPToolHandler::prepareParameters instead of in a helper
        // both surfaces call.
        if (auth_handler_) {
            applyMcpAuthContext(bound_params,
                                mcpAuthContextFrom(auth_handler_->authenticate(http_req)));
        } else {
            applyMcpAuthContext(bound_params, {});
        }

        // Read the resource content (binding any uri-template path params).
        try {
            crow::json::wvalue result = readResourceContent(*resource_config, bound_params);
            response.result = result.dump();
        } catch (const std::exception& e) {
            // Scrubbed like tools/call and REST. A database error quotes the
            // statement that failed - the rendered template - so this
            // returned whatever the template interpolated from conn.*, env.*
            // or a credential-valued default, to an unauthenticated caller.
            // The tools/call fix did not reach here because it was written
            // inline rather than as a shared helper; the same mistake as the
            // auth injection, in the same handler.
            const std::string public_detail = publicErrorMessage(
                "Resource read error", e.what(),
                collectTemplateSecrets(config_manager_.get(), *resource_config,
                                       bound_params));
            // Scrubbed before logging too - see the REST and tools/call paths.
            CROW_LOG_ERROR << "for resource "
                           << resource_config->mcp_resource->name << ": " << public_detail;
            response.error = jsonRpcError(-32603, public_detail);
        }
    } catch (const std::exception& e) {
        // The OUTER catch. Only the inner one was scrubbed, so anything
        // thrown during URI-template binding or resource lookup bypassed it.
        // There is no endpoint in scope here - the lookup may be what failed -
        // so there are no secrets to enumerate, and the detail goes to the log.
        CROW_LOG_ERROR << "Resource read error: " << e.what();
        response.error = jsonRpcError(
            -32603, "Resource read error: see the server log for details.");
    }

    return response;
}

ResponseShape resourceResponseShape(const EndpointConfig& endpoint) {
    ResponseShape shape;
    const auto& own = endpoint.mcp_resource->response;
    const EndpointConfig::MCPToolInfo::ResponseShape* tool =
        endpoint.mcp_tool ? &endpoint.mcp_tool->response : nullptr;

    shape.max_rows = own.max_rows;
    if (!shape.max_rows && tool != nullptr) {
        shape.max_rows = tool->max_rows;
    }
    if (!shape.max_rows) {
        shape.max_rows = EndpointConfig::MCPResourceInfo::kDefaultMaxRows;
    }
    if (own.redact_columns) {
        shape.redact_columns = *own.redact_columns;
    } else if (tool != nullptr) {
        shape.redact_columns = tool->redact_columns;
    }
    return shape;
}

// Resource functionality implementation
std::optional<EndpointConfig> MCPRouteHandlers::findResourceByURI(
    const std::string& uri, std::map<std::string, std::string>& bound_params) const {
    const auto endpoints = config_manager_->getEndpoints();   // pinned snapshot
    if (const EndpointConfig* found = findResourceEndpointByURI(*endpoints, uri, bound_params)) {
        return *found;
    }
    return std::nullopt;
}

crow::json::wvalue MCPRouteHandlers::readResourceContent(
    const EndpointConfig& resource_config, const std::map<std::string, std::string>& params) const {
    crow::json::wvalue result;

    // The reported URI is the template (with bound values substituted) when the
    // resource is parameterised, else the static flapi://<name>.
    std::string reported_uri = "flapi://" + resource_config.mcp_resource->name;
    if (!resource_config.mcp_resource->uri_template.empty()) {
        reported_uri = resource_config.mcp_resource->uri_template;
        for (const auto& [k, v] : params) {
            std::string placeholder = "{" + k + "}";
            size_t pos;
            while ((pos = reported_uri.find(placeholder)) != std::string::npos) {
                reported_uri.replace(pos, placeholder.size(), v);
            }
        }
    }

    // Execute the resource's template to get the content
    try {
        // For MCP resources, we need to execute the SQL template using the database manager
        if (db_manager_) {
            // Execute the query using the same method as tools, binding any
            // params extracted from a URI template.
            std::map<std::string, std::string> query_params = params;
            // Response shaping: mcp-resource.response, else the same file's
            // mcp-tool.response, and max-rows defaults to a cap either way.
            // B3: the cap is applied while reading - the query streams and stops
            // after max-rows + 1 rows - so the total is never known.
            const auto shape = resourceResponseShape(resource_config);
            auto query_result = db_manager_->executeQuery(resource_config, query_params, false,
                                                          DatabaseManager::TotalCount::Skip, nullptr,
                                                          static_cast<idx_t>(*shape.max_rows));

            // An empty result is a valid read ("[]"), not an internal error:
            // it used to throw "Resource query returned no data" -> -32603.
            // dumpData(): columns in SELECT order, shortest doubles.
            const size_t row_count = query_result.data.size();
            std::string result_text = row_count > 0 ? query_result.dumpData() : std::string("[]");

            const bool truncated = query_result.truncated;
            // The executor applied the cap; only redaction is left for the shaper.
            ResponseShape post_shape = shape;
            post_shape.max_rows.reset();
            if (!post_shape.isNoOp() && row_count > 0) {
                result_text = MCPResponseShaper().shape(result_text, post_shape);
            }

            // Convert the result to MCP resource content format
            crow::json::wvalue content_item;
            content_item["uri"] = reported_uri;
            content_item["mimeType"] = resource_config.mcp_resource->mime_type;
            content_item["text"] = result_text;
            if (truncated) {
                // Said in the result, not only the log, so the reader knows it
                // holds a prefix and how to get the rest.
                content_item["_meta"]["truncated"] = true;
                content_item["_meta"]["max_rows"] = static_cast<int64_t>(*shape.max_rows);
            }

            crow::json::wvalue contents_array = crow::json::wvalue::list();
            contents_array[0] = std::move(content_item);

            result["contents"] = std::move(contents_array);
        } else {
            // Fallback: return a simple resource representation
            crow::json::wvalue content_item;
            content_item["uri"] = reported_uri;
            content_item["mimeType"] = resource_config.mcp_resource->mime_type;
            content_item["text"] = "Resource content for: " + resource_config.mcp_resource->name + " (database not available)";

            crow::json::wvalue contents_array = crow::json::wvalue::list();
            contents_array[0] = std::move(content_item);

            result["contents"] = std::move(contents_array);
        }
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Error reading resource " << resource_config.mcp_resource->name << ": " << e.what();
        throw;
    }

    return result;
}

// Prompt functionality implementation
MCPResponse MCPRouteHandlers::handlePromptsListRequest(const MCPRequest& request, const crow::request& http_req) const {
    auto response = initResponse(request);
    // NOTE: http_req is available here for authentication when needed

    try {
        // Prompts are read from the live table below; this only moves the
        // pagination generation when the table changed, so a prompts/list
        // cursor from before a config change is rejected like the others.
        ensureEntitiesFresh();
        // Collect all prompt definitions first so pagination has a stable count.
        std::vector<crow::json::wvalue> prompt_defs;
        const auto endpoints = config_manager_->getEndpoints();   // pinned snapshot
        const McpPrincipal principal = list_filter_ ? principalOf(http_req) : McpPrincipal{};
        for (const auto& endpoint : *endpoints) {
            if (endpoint.isMCPPrompt()) {
                if (list_filter_
                    && !hostListsItem(McpListItem{McpListItem::Kind::Prompt, request.method, endpoint.mcp_prompt->name,
                                                  http_req, principal, &endpoint})) {
                    continue;
                }
                prompt_defs.push_back(endpointToMCPPromptDefinition(endpoint));
            }
        }

        size_t offset = 0, count = prompt_defs.size();
        std::string next_cursor;
        if (!applyPagination(request, prompt_defs.size(), offset, count, next_cursor, response)) {
            return response;
        }

        crow::json::wvalue result;
        crow::json::wvalue prompts_array = crow::json::wvalue::list();
        for (size_t i = 0; i < count; ++i) {
            prompts_array[i] = crow::json::wvalue(prompt_defs[offset + i]);
        }

        result["prompts"] = std::move(prompts_array);
        if (!next_cursor.empty()) {
            result["nextCursor"] = next_cursor;
        }
        response.result = result.dump();
    } catch (const std::exception& e) {
        response.error = jsonRpcError(-32603, "Prompts list error: " + std::string(e.what()));
    }

    return response;
}

MCPResponse MCPRouteHandlers::handlePromptsGetRequest(const MCPRequest& request, const crow::request& http_req) const {
    auto response = initResponse(request);
    // NOTE: http_req is available here for authentication when needed

    try {
        // Extract prompt name from parameters
        std::string prompt_name;
        if (!extractRequiredStringParam(request.params, "name", prompt_name, response)) {
            return response;
        }

        CROW_LOG_DEBUG << "Prompt get request: " << prompt_name;

        // Find the prompt configuration by name
        auto prompt_config = findPromptByName(prompt_name);
        if (!prompt_config) {
            response.error = jsonRpcError(-32602, "Prompt not found: " + prompt_name);
            return response;
        }

        // Layer-2 per-prompt RBAC (see handleResourcesReadRequest for rationale).
        if (auto denial = authorizeMCPEntity(
                http_req, prompt_config->mcp_prompt->allowed_roles,
                "Prompt '" + prompt_config->mcp_prompt->name + "'")) {
            CROW_LOG_WARNING << "MCP prompts/get denied for '"
                             << prompt_config->mcp_prompt->name << "': " << *denial;
            // The caller already passed Layer-1 authentication to reach here, so
            // a role denial is an authorization failure: HTTP 403 with
            // error="insufficient_scope" (RFC 6750).
            setPermissionDenied(response, http_req, "Permission denied: " + *denial);
            return response;
        }

        // Get arguments for template processing
        const crow::json::wvalue* arguments_ptr = nullptr;
        if (request.params.count("arguments") && request.params["arguments"].t() != crow::json::type::Null) {
            arguments_ptr = &request.params["arguments"];
        }

        // Process the prompt template
        crow::json::wvalue result = processPromptTemplate(*prompt_config, arguments_ptr);
        response.result = result.dump();
    } catch (const std::exception& e) {
        response.error = jsonRpcError(-32603, "Prompt get error: " + std::string(e.what()));
    }

    return response;
}

std::optional<EndpointConfig> MCPRouteHandlers::findPromptByName(const std::string& name) const {
    const auto endpoints = config_manager_->getEndpoints();   // pinned snapshot
    for (const auto& endpoint : *endpoints) {
        if (endpoint.isMCPPrompt() && endpoint.mcp_prompt->name == name) {
            return endpoint;
        }
    }
    return std::nullopt;
}

crow::json::wvalue MCPRouteHandlers::processPromptTemplate(const EndpointConfig& prompt_config, const crow::json::wvalue* arguments) const {
    crow::json::wvalue result;

    try {
        std::string template_content = prompt_config.mcp_prompt->template_content;

        // Simple parameter substitution - replace {{param_name}} with argument values
        for (const auto& arg_name : prompt_config.mcp_prompt->arguments) {
            std::string placeholder = "{{" + arg_name + "}}";
            std::string replacement = "";

            if (arguments && arguments->count(arg_name) && (*arguments)[arg_name].t() != crow::json::type::Null) {
                const auto& arg_value = (*arguments)[arg_name];
                if (arg_value.t() == crow::json::type::String) {
                    std::string arg_str = arg_value.dump();
                    if (arg_str.length() >= 2 && arg_str.front() == '"' && arg_str.back() == '"') {
                        replacement = arg_str.substr(1, arg_str.length() - 2);
                    } else {
                        replacement = arg_str;
                    }
                } else {
                    replacement = arg_value.dump();
                }
            }

            size_t pos = 0;
            while ((pos = template_content.find(placeholder, pos)) != std::string::npos) {
                template_content.replace(pos, placeholder.length(), replacement);
                pos += replacement.length();
            }
        }

        // Create the prompt response
        result["description"] = prompt_config.mcp_prompt->description;
        result["messages"] = crow::json::wvalue::list();

        // Create a user message with the processed template
        crow::json::wvalue message;
        message["role"] = "user";
        message["content"]["type"] = "text";
        message["content"]["text"] = template_content;

        result["messages"][0] = std::move(message);

    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Error processing prompt template " << prompt_config.mcp_prompt->name << ": " << e.what();
        throw;
    }

    return result;
}

crow::json::wvalue MCPRouteHandlers::endpointToMCPPromptDefinition(const EndpointConfig& endpoint) const {
    crow::json::wvalue prompt_def;

    prompt_def["name"] = endpoint.mcp_prompt->name;
    prompt_def["description"] = endpoint.mcp_prompt->description;

    // Add arguments as JSON schema
    prompt_def["arguments"] = crow::json::wvalue::list();
    for (size_t i = 0; i < endpoint.mcp_prompt->arguments.size(); ++i) {
        crow::json::wvalue arg_def;
        arg_def["name"] = endpoint.mcp_prompt->arguments[i];
        arg_def["type"] = "string";  // Default to string for now
        arg_def["description"] = "Parameter " + endpoint.mcp_prompt->arguments[i];
        prompt_def["arguments"][i] = std::move(arg_def);
    }

    return prompt_def;
}

// Ping functionality implementation
MCPResponse MCPRouteHandlers::handlePingRequest(const MCPRequest& request, const crow::request& http_req) const {
    MCPResponse response;
    // NOTE: http_req is available here for authentication when needed
    response.id = request.id;

    try {
        CROW_LOG_DEBUG << "Ping request received";

        // MCP ping response should be an empty object per specification
        // This complies with standard JSON-RPC ping implementations
        crow::json::wvalue result = crow::json::wvalue::object();
        // Empty object - no additional fields needed for ping

        response.result = result.dump();
    } catch (const std::exception& e) {
        response.error = jsonRpcError(-32603, "Ping error: " + std::string(e.what()));
    }

    return response;
}

MCPResponse MCPRouteHandlers::handleLoggingSetLevelRequest(const MCPRequest& request, const crow::request& http_req) const {
    MCPResponse response;
    // NOTE: http_req is available here for authentication when needed
    response.id = request.id;

    try {
        // Extract log level from params
        if (request.params.count("level") == 0) {
            response.error = jsonRpcError(-32602, "Invalid params: missing 'level' field");
            return response;
        }

        auto level_value = request.params["level"];
        std::string log_level;

        if (JsonUtils::isString(level_value)) {
            log_level = JsonUtils::extractString(level_value);
        } else {
            response.error = jsonRpcError(-32602, "Invalid params: 'level' must be a string");
            return response;
        }

        // Map MCP log levels to Crow log levels
        // MCP levels: debug, info, notice, warning, error, critical, alert, emergency
        // Crow levels: Debug, Info, Warning, Error (lowercase to avoid Windows macro conflicts)
        crow::LogLevel crow_level = crow::LogLevel::Info;

        if (log_level == "debug") {
            crow_level = crow::LogLevel::Debug;
        } else if (log_level == "info" || log_level == "notice") {
            crow_level = crow::LogLevel::Info;
        } else if (log_level == "warning") {
            crow_level = crow::LogLevel::Warning;
        } else if (log_level == "error" || log_level == "critical" || log_level == "alert" || log_level == "emergency") {
            crow_level = crow::LogLevel::Error;
        } else {
            response.error = jsonRpcError(-32602, "Invalid log level: " + clientText(log_level));
            return response;
        }

        // Set the log level globally
        CROW_LOG_INFO << "Setting log level to: " << log_level;
        crow::logger::setLogLevel(crow_level);

        // Return success response (empty object)
        crow::json::wvalue result = crow::json::wvalue::object();
        response.result = result.dump();

    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "logging/setLevel error: " << e.what();
        response.error = jsonRpcError(-32603, "Internal error: " + std::string(e.what()));
    }

    return response;
}

MCPResponse MCPRouteHandlers::handleCompletionCompleteRequest(const MCPRequest& request, const crow::request& http_req) const {
    MCPResponse response;
    // NOTE: http_req is available here for authentication when needed
    response.id = request.id;

    try {
        // Extract parameters from request
        // ref: reference to tool/prompt/resource (e.g., "customer_lookup" or "prompt_name")
        // argument: argument name to complete
        // value: partial value prefix

        if (request.params.count("ref") == 0 || request.params.count("argument") == 0) {
            response.error = jsonRpcError(-32602, "Invalid params: missing 'ref' or 'argument' field");
            return response;
        }

        // Extract ref (reference to tool/prompt)
        auto ref_value = request.params["ref"];
        std::string ref_str;
        if (JsonUtils::isString(ref_value)) {
            ref_str = JsonUtils::extractString(ref_value);
        } else {
            response.error = jsonRpcError(-32602, "Invalid params: 'ref' must be a string");
            return response;
        }

        // Extract argument name
        auto arg_value = request.params["argument"];
        std::string argument_name;
        if (JsonUtils::isString(arg_value)) {
            argument_name = JsonUtils::extractString(arg_value);
        } else {
            response.error = jsonRpcError(-32602, "Invalid params: 'argument' must be a string");
            return response;
        }

        // Extract optional value (prefix) for filtering
        std::string value_prefix;
        if (request.params.count("value") > 0) {
            auto value_val = request.params["value"];
            if (JsonUtils::isString(value_val)) {
                value_prefix = JsonUtils::extractString(value_val);
            }
        }

        CROW_LOG_DEBUG << "Completion request: ref=" << ref_str << ", argument=" << argument_name
                      << ", prefix=" << value_prefix;

        // Find the tool/prompt by reference name
        std::optional<EndpointConfig> endpoint;
        auto endpoints = config_manager_->getEndpoints();
        for (const auto& ep : *endpoints) {
            if ((ep.isMCPTool() && ep.mcp_tool && ep.mcp_tool->name == ref_str) ||
                (ep.isMCPPrompt() && ep.mcp_prompt && ep.mcp_prompt->name == ref_str)) {
                endpoint = ep;
                break;
            }
        }

        if (!endpoint) {
            response.error = jsonRpcError(-32602, "Reference not found: " + clientText(ref_str));
            return response;
        }

        // Find the argument field by name
        const RequestFieldConfig* matching_field = nullptr;
        for (const auto& field : endpoint->request_fields) {
            if (field.fieldName == argument_name) {
                matching_field = &field;
                break;
            }
        }

        if (!matching_field) {
            response.error = jsonRpcError(-32602, "Argument not found: " + clientText(argument_name));
            return response;
        }

        // Build completion suggestions based on validators
        crow::json::wvalue completion;
        crow::json::wvalue values = crow::json::wvalue::list();
        int total_count = 0;
        bool has_more = false;

        // Check for enum validator to provide enum values
        for (const auto& validator : matching_field->validators) {
            if (validator.type == "enum" && validator.allowedValues.size() > 0) {
                // Filter enum values based on prefix
                int added_count = 0;
                for (const auto& enum_val : validator.allowedValues) {
                    if (value_prefix.empty() || enum_val.find(value_prefix) == 0) {
                        if (added_count < 50) {  // Limit results to 50
                            values[added_count] = enum_val;
                            added_count++;
                        } else {
                            has_more = true;
                        }
                        total_count++;
                    }
                }
                break;
            }
        }

        // If no enum validator, return empty completion (client can use its own methods)
        completion["values"] = std::move(values);
        completion["total"] = total_count;
        completion["hasMore"] = has_more;

        // The spec wraps the payload under a "completion" key:
        // { "completion": { "values": [...], "total": N, "hasMore": bool } }.
        crow::json::wvalue result;
        result["completion"] = std::move(completion);
        response.result = result.dump();
        CROW_LOG_DEBUG << "Completion result: " << response.result;

    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "completion/complete error: " << e.what();
        response.error = jsonRpcError(-32603, "Internal error: " + std::string(e.what()));
    }

    return response;
}

bool MCPRouteHandlers::sessionSupportsMcpApp(const MCPRequest& request,
                                             const crow::request& http_req) const {
    if (request.modern_era) {
        return request.meta_supports_mcp_app;
    }
    if (!session_manager_) {
        return false;
    }
    const auto session_id = extractSessionIdFromRequest(http_req);
    if (!session_id) {
        return false;
    }
    return session_manager_->sessionSupportsMcpApp(*session_id);
}

void MCPRouteHandlers::handleDashboardViewTool(const std::string& tool_name,
                                               const crow::json::wvalue& arguments,
                                               const MCPRequest& request,
                                               const crow::request& http_req,
                                               MCPResponse& response) const {
    if (auto* rc = RequestContextScope::current()) {
        rc->mcp_tool = tool_name;
    }
    const std::string raw_args = arguments.dump();
    auto args_r = crow::json::load(raw_args);
    if (!args_r || args_r.t() != crow::json::type::Object || !args_r.has("dashboard") ||
        args_r["dashboard"].t() != crow::json::type::String) {
        response.error = jsonRpcError(-32602, "Missing or invalid 'dashboard' parameter");
        response.http_status = 400;
        return;
    }
    const std::string dash_id(args_r["dashboard"].s());
    const auto dash = config_manager_->getDashboardById(dash_id);
    if (!dash) {
        response.error = jsonRpcError(-32602, "Unknown dashboard '" + dash_id + "'");
        response.http_status = 400;
        return;
    }

    if (auto denial = authorizeMCPEntity(
            http_req, dash->allowed_roles, "Dashboard '" + dash->id + "'")) {
        CROW_LOG_WARNING << "MCP " << tool_name << " denied for dashboard '"
                         << dash->id << "': " << *denial;
        setPermissionDenied(response, http_req, "Permission denied: " + *denial);
        return;
    }

    const bool require_view = (tool_name == "set_dashboard_view");
    const crow::json::rvalue* maybe_view = args_r.has("view") ? &args_r["view"] : nullptr;
    const auto vres = DashboardViewValidator::validateAndNormalize(*dash, maybe_view, require_view);
    if (!vres.valid) {
        response.error = jsonRpcError(vres.error_code, vres.error_message);
        response.http_status = vres.http_status;
        return;
    }

    crow::json::wvalue sc;
    sc["dashboard"] = dash->id;
    sc["view"] = vres.view.toJson();

    if (tool_name == "open_dashboard") {
        std::string title = dash->plan.title;
        if (title.empty() && !dash->plan.tabs.empty()) {
            title = dash->plan.tabs.front().title;
        }
        if (title.empty()) {
            title = dash->id;
        }
        sc["title"] = title;

        crow::json::wvalue tabs = crow::json::wvalue::list();
        for (std::size_t ti = 0; ti < dash->plan.tabs.size(); ++ti) {
            const auto& t = dash->plan.tabs[ti];
            crow::json::wvalue tj;
            tj["id"] = t.id;
            tj["title"] = t.title;
            crow::json::wvalue panels = crow::json::wvalue::list();
            for (std::size_t pi = 0; pi < t.panels.size(); ++pi) {
                const auto& p = t.panels[pi];
                crow::json::wvalue pj;
                pj["name"] = p.name;
                pj["title"] = p.title;
                pj["subtitle"] = p.subtitle;
                panels[pi] = std::move(pj);
            }
            tj["panels"] = std::move(panels);
            tabs[ti] = std::move(tj);
        }
        sc["tabs"] = std::move(tabs);
    }

    const std::string sc_dump = sc.dump();
    mcp::ContentResponse cr;
    cr.addText(sc_dump);
    crow::json::wvalue out = cr.toJson();
    out["structuredContent"] = std::move(sc);
    if (sessionSupportsMcpApp(request, http_req)) {
        out["_meta"]["ui"]["resourceUri"] = dash->uiResourceUri();
    }
    response.result = out.dump();
}

} // namespace flapi
