#pragma once

#include <crow.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_set>
#include <vector>
#include "crow/middlewares/cors.h"
#include "crow/compression.h"

#include "config_manager.hpp"
#include "dashboard_config.hpp"
#include "dashboard_executor.hpp"
#include "dashboard_view.hpp"
#include "dashboard_app_handler.hpp"
#include "cors_middleware.hpp"
#include "flapi_app.hpp"
#include "database_manager.hpp"
#include "mcp_tool_handler.hpp"
#include "mcp_types.hpp"
#include "mcp_call_authorizer.hpp"
#include "mcp_constants.hpp"
#include "mcp_session_manager.hpp"
#include "mcp_client_capabilities.hpp"
#include "mcp_content_types.hpp"
#include "mcp_auth_handler.hpp"
#include "mcp_task_manager.hpp"
#include "rate_limit_middleware.hpp"
#include "auth_middleware.hpp"
#include "config_tool_adapter.hpp"
#include "mcp_response_shaper.hpp"

namespace flapi {

/// The shaping resources/read applies: mcp-resource.response, else the same
/// file's mcp-tool.response, with max-rows defaulting to
/// MCPResourceInfo::kDefaultMaxRows. Never a no-op cap-wise.
ResponseShape resourceResponseShape(const EndpointConfig& endpoint);

/**
 * MCPRouteHandlers provides HTTP route handlers for MCP (Model Context Protocol) endpoints.
 * These handlers can be registered with any Crow application to provide MCP functionality.
 */
class MCPRouteHandlers {
public:
    explicit MCPRouteHandlers(std::shared_ptr<ConfigManager> config_manager,
                             std::shared_ptr<DatabaseManager> db_manager,
                             std::shared_ptr<MCPSessionManager> session_manager,
                             std::shared_ptr<MCPClientCapabilitiesDetector> capabilities_detector,
                             std::unique_ptr<ConfigToolAdapter> config_tool_adapter = nullptr,
                             int port = 8080,
                             bool persist_tasks = true);

    ~MCPRouteHandlers();

    /**
     * Close all active SSE notification streams cleanly before Crow stops its io_contexts.
     */
    void shutdown();

    class SSEStreamBase {
    public:
        virtual ~SSEStreamBase() = default;
        virtual bool requestClose() = 0;
        virtual void closeWithoutIo() = 0;
    };

    using RequestOffloader = std::function<void(
        const crow::request&,
        crow::response&,
        std::function<void(const crow::request&, crow::response&)>)>;

    /**
     * Register all MCP routes with the provided Crow application.
     * @param app The Crow application to register routes with
     * @param port The port number for the MCP server
     * @param service_routes False leaves out /mcp/health (flapi::Embedder::Options::service_routes).
     * @param offload Optional handler-pool offloader for POST/DELETE requests (GET SSE stays on the IO thread).
     */
    void registerRoutes(flapi::FlapiApp& app, int port = 8080, bool service_routes = true,
                        RequestOffloader offload = {});

    /**
     * Refresh MCP entities from the configuration.
     * This can be called after the configuration has been fully loaded.
     */
    void refreshMCPEntities();

    /**
     * Get the server information for MCP protocol
     */
    MCPServerInfo getServerInfo() const { return server_info_; }

    /**
     * Get the server capabilities for MCP protocol
     */
    MCPServerCapabilities getServerCapabilities() const { return capabilities_; }

    /**
     * The embedding host's authorizer (flapi::Embedder::Options::authorize_mcp_call),
     * asked before every tools/call, resources/read and prompts/get. Set once,
     * before the server starts serving. `only_authorization` (with a non-empty
     * authorizer; flapi::Embedder::Options::host_authorizes_mcp_calls): skip
     * flAPI's per-endpoint allowed-roles checks, the authorizer decides alone.
     */
    void setCallAuthorizer(McpCallAuthorizer authorizer, bool only_authorization = false);
    // Embedder::Options::mcp_call_finished. Set once, before the server starts serving.
    void setCallFinished(McpCallFinished callback);
    // Embedder::Options::mcp_auth_failed. Set once, before the server starts serving.
    void setAuthFailed(McpAuthFailed callback);
    // Embedder::Options::public_tool_error, handed to the tool handler.
    void setPublicToolError(std::function<std::string(const std::string&, const std::string&)> publisher);
    // Embedder::Options::mcp_task_hooks. Set once, before the server starts serving.
    void setTaskHooks(McpTaskHooksFactory factory);
    /**
     * The embedding host's per-caller listing filter
     * (flapi::Embedder::Options::mcp_list_filter), asked about every item of
     * tools/list, resources/list, resources/templates/list and prompts/list.
     * Set once, before the server starts serving.
     */
    void setListFilter(McpListFilter filter);
    // Host-provided MCP App (ui://...) listing, resolution, and tool-to-UI mapping.
    // Set once, before the server starts serving.
    void setHostUiHooks(McpUiAppsProvider apps_provider,
                        McpUiResourceProvider resource_provider,
                        McpToolUiUriResolver tool_ui_resolver);

private:
    // HTTP route handlers
    crow::response handleToolsList(const crow::request& req);
    crow::response handleToolsCall(const crow::request& req);
    crow::response handleResourcesList(const crow::request& req);
    crow::response handleResourcesRead(const crow::request& req);
    crow::response handleHealth(const crow::request& req);

    // The host's answer for a call that runs something, or nullopt to go on.
    /// A JSON-RPC error object; `message` is escaped.
    static std::string jsonRpcError(int code, const std::string& message);
    // Owns the parsed params/principal so McpCall stays valid through execution and mcp_call_finished.
    struct PreparedHostCall {
        std::string method;
        std::string name;
        McpPrincipal principal;
        crow::json::rvalue params_storage;
        bool has_arguments = false;
        const EndpointConfig* endpoint = nullptr;

        McpCall view(const crow::request& http_req) const {
            const crow::json::rvalue* args =
                (has_arguments && params_storage && params_storage.t() == crow::json::type::Object &&
                 params_storage.has("arguments"))
                    ? &params_storage["arguments"]
                    : nullptr;
            return McpCall{method, name, http_req, principal, args, endpoint};
        }
    };
    PreparedHostCall prepareHostCall(const MCPRequest& request, const crow::request& http_req) const;
    std::optional<MCPResponse> askHostAboutPreparedCall(const MCPRequest& request,
                                                        const PreparedHostCall& prepared,
                                                        const crow::request& http_req) const;
    void notifyCallFinished(const McpCall& call, const MCPResponse& response, std::int64_t duration_ms) const;
    void notifyAuthFailed(const crow::request& http_req) const;
    // The caller as flAPI's MCP authentication finds it (McpCall::principal).
    McpPrincipal principalOf(const crow::request& http_req) const;
    // The host's listing filter's answer for one item; an exception is false.
    bool hostListsItem(const McpListItem& item) const;

    // JSON-RPC message handling
    MCPResponse handleMessage(const MCPRequest& request, const crow::request& http_req) const;
    MCPResponse handleInitializeRequest(const MCPRequest& request, const crow::request& http_req) const;
    MCPResponse handleToolsListRequest(const MCPRequest& request, const crow::request& http_req) const;
    MCPResponse handleToolsCallRequest(const MCPRequest& request, const crow::request& http_req) const;
    MCPResponse handleResourcesListRequest(const MCPRequest& request, const crow::request& http_req) const;
    MCPResponse handleResourcesReadRequest(const MCPRequest& request, const crow::request& http_req) const;

    // Request parsing and validation
    std::optional<MCPRequest> parseMCPRequest(const crow::request& req,
                                              int& out_error_code,
                                              std::string& out_error_message,
                                              std::string& out_id_raw) const;
    MCPRequest extractRequestFields(const crow::json::wvalue& json_request) const;
    bool validateMCPRequest(const crow::json::rvalue& raw_json,
                            const MCPRequest& request,
                            std::string& out_error_message) const;

    // Response creation
    crow::response createJsonRpcResponse(const MCPRequest& request, const MCPResponse& mcp_response,
                                         const std::optional<std::string>& session_id = std::nullopt) const;
    crow::response createJsonRpcErrorResponse(const std::string& id, int code, const std::string& message,
                                              const std::optional<std::string>& session_id = std::nullopt,
                                              const std::string& id_raw = "") const;

    // Session management
    std::optional<std::string> extractSessionIdFromRequest(const crow::request& req) const;
    void addSessionHeaderToResponse(crow::response& resp, const std::optional<std::string>& session_id) const;

    // Request dispatching
    MCPResponse dispatchMCPRequest(const MCPRequest& request, const crow::request& http_req) const;


    // Tool and resource discovery from unified configuration. A single
    // implementation (discoverMCPEntitiesImpl) populates tool_definitions_ /
    // resource_definitions_; callers read them via the *FromConfig accessors.
    //
    // The definitions are rebuilt whenever the endpoint table changes. Every
    // mutation (create/update/delete over REST or MCP, reload, filesystem
    // reload) publishes a NEW copy-on-write snapshot, so comparing the pinned
    // snapshot against the one the definitions were built from catches all of
    // them without each mutation site having to remember to notify MCP.
    void discoverMCPEntitiesImpl(bool notify_changes = false) const;
    // Rediscover iff the endpoint snapshot changed since the last discovery.
    void ensureEntitiesFresh() const;
    void onEndpointsChanged();
    std::vector<crow::json::wvalue> getToolDefinitionsFromConfig() const;
    std::vector<crow::json::wvalue> getResourceDefinitionsFromConfig() const;
    std::vector<crow::json::wvalue> getToolDefinitionsImpl() const;
    std::vector<crow::json::wvalue> getResourceDefinitionsImpl() const;

    // Helper to convert unified endpoint config to MCP tool/resource definitions
    crow::json::wvalue endpointToMCPToolDefinition(const EndpointConfig& endpoint) const;
    crow::json::wvalue endpointToMCPResourceDefinition(const EndpointConfig& endpoint) const;
    crow::json::wvalue endpointToMCPPromptDefinition(const EndpointConfig& endpoint) const;

    // Resource reading functionality
    MCPResponse handleResourcesTemplatesListRequest(const MCPRequest& request, const crow::request& http_req) const;
    // Resolve a resources/read URI to its endpoint. Tries an exact static match
    // (flapi://<name>) first, then any resource whose uri-template matches,
    // binding the template's {var} path segments into `bound_params`.
    std::optional<EndpointConfig> findResourceByURI(const std::string& uri,
                                                    std::map<std::string, std::string>& bound_params) const;
    crow::json::wvalue readResourceContent(const EndpointConfig& resource_config,
                                           const std::map<std::string, std::string>& params) const;

    // Prompt functionality
    MCPResponse handlePromptsListRequest(const MCPRequest& request, const crow::request& http_req) const;
    MCPResponse handlePromptsGetRequest(const MCPRequest& request, const crow::request& http_req) const;
    std::optional<EndpointConfig> findPromptByName(const std::string& name) const;
    crow::json::wvalue processPromptTemplate(const EndpointConfig& prompt_config, const crow::json::wvalue* arguments) const;

    // Logging functionality (2025-11-25)
    MCPResponse handleLoggingSetLevelRequest(const MCPRequest& request, const crow::request& http_req) const;

    // Completion functionality (2025-11-25)
    MCPResponse handleCompletionCompleteRequest(const MCPRequest& request, const crow::request& http_req) const;

    // Ping functionality
    MCPResponse handlePingRequest(const MCPRequest& request, const crow::request& http_req) const;

    // MCP 2026-07-28 discovery: returns supportedVersions, capabilities,
    // instructions and serverInfo statelessly (the modern replacement for
    // initialize). Must be reachable without a session.
    MCPResponse handleServerDiscoverRequest(const MCPRequest& request, const crow::request& http_req) const;

    // ========== Helper functions for reducing code duplication ==========

    // Initialize an MCPResponse with the request's ID
    static MCPResponse initResponse(const MCPRequest& request);

    // Populate a 403 Permission denied response with WWW-Authenticate insufficient_scope.
    void setPermissionDenied(MCPResponse& response,
                             const crow::request& http_req,
                             const std::string& message) const;

    // Authenticated principal username (or "anonymous") for task ownership.
    std::string taskPrincipalOf(const crow::request& http_req) const;

    // Dashboards the caller is authorized to discover in tools/list and resources/list.
    std::vector<DashboardConfig> getVisibleDashboards(const crow::request& http_req) const;

    // True when plain-HTTP SSE notifications are supported (HTTPS/TLS disables GET SSE).
    bool isSseSupported() const;

    // Derive the external origin from trusted proxy headers (when remote_ip_address
    // matches http.trusted-proxies) or a validated Host header.
    std::string deriveExternalOrigin(const crow::request& http_req) const;

    // Layer-2 per-entity RBAC for resources and prompts (mirrors the per-tool
    // policy applied inside MCPToolHandler). Derives the caller's roles from the
    // HTTP request and applies MCPAuthorizationPolicy against the entity's
    // allowed-roles. Returns std::nullopt when access is allowed, or a
    // human-readable denial reason when it is not. `entity_label` is used only
    // in the reason string (e.g. "Resource 'customer_schema'").
    std::optional<std::string> authorizeMCPEntity(
        const crow::request& http_req,
        const std::optional<std::vector<std::string>>& allowed_roles,
        const std::string& entity_label) const;

    bool sessionSupportsMcpApp(const MCPRequest& request, const crow::request& http_req) const;
    void handleDashboardViewTool(const std::string& tool_name,
                                 const crow::json::wvalue& arguments,
                                 const MCPRequest& request,
                                 const crow::request& http_req,
                                 MCPResponse& response) const;

    // MCP 2026-07-28 mirrored-header validation (modern era only). Checks the
    // MCP-Protocol-Version / Mcp-Method / Mcp-Name headers against the request
    // body (with base64-sentinel decoding and numeric equality). Returns a
    // human-readable mismatch reason, or std::nullopt when all present/required
    // headers agree with the body.
    std::optional<std::string> validateMirroredHeaders(const crow::request& http_req,
                                                       const MCPRequest& request) const;

    // RFC 9728: the absolute URL of this server's protected-resource metadata
    // document, derived from the forwarded/Host headers (or the configured
    // canonical resource URI). Used in the WWW-Authenticate challenge.
    std::string buildResourceMetadataUrl(const crow::request& http_req) const;

    // The `WWW-Authenticate` header value for an auth challenge. When
    // `insufficient_scope` is true it is a 403 authorization failure
    // (`error="insufficient_scope"`); otherwise a 401 authentication challenge.
    // Includes `resource_metadata="<url>"` only when OIDC is configured.
    std::string buildWwwAuthenticate(const crow::request& http_req, bool insufficient_scope) const;

    // Validate a required string parameter exists and extract it
    // Returns true if valid, false if error (sets response.error)
    bool extractRequiredStringParam(const crow::json::wvalue& params,
                                    const std::string& param_name,
                                    std::string& out_value,
                                    MCPResponse& response) const;

    // Applies cursor-based pagination to a list result. When mcp.page-size is 0
    // (default) the whole list is returned and out_next_cursor is left empty —
    // exactly the pre-pagination behaviour. Otherwise it decodes params.cursor
    // (base64 {offset,gen}; a stale generation or malformed cursor sets
    // response.error and returns false), slices one page, and sets
    // out_next_cursor when more items remain. `total` is the full item count.
    bool applyPagination(const MCPRequest& request, size_t total,
                         size_t& out_offset, size_t& out_count,
                         std::string& out_next_cursor, MCPResponse& response) const;

    // Server state
    MCPServerInfo server_info_;
    MCPServerCapabilities capabilities_;
    // Mutable: rebuilt lazily from const request handlers (ensureEntitiesFresh).
    mutable std::vector<crow::json::wvalue> tool_definitions_;
    mutable std::vector<crow::json::wvalue> resource_definitions_;
    mutable std::vector<std::string> tool_signatures_;
    mutable std::vector<std::string> resource_signatures_;
    mutable std::vector<std::string> prompt_signatures_;
    // The endpoint snapshot the definitions above were built from. Held (not
    // just its address) so the vector cannot be freed and a new snapshot
    // allocated at the same address, which would hide a change.
    mutable std::shared_ptr<const std::vector<EndpointConfig>> discovered_snapshot_;
    mutable std::shared_ptr<const std::vector<DashboardConfig>> discovered_dashboards_snapshot_;
    // Bumped on every rediscovery; embedded in pagination cursors so a cursor
    // minted before a config change is rejected rather than silently paging
    // over a changed list.
    mutable std::atomic<uint64_t> entity_generation_{0};
    mutable std::mutex state_mutex_;

    // Per-tool outputSchema learned from successful tools/call results (flAPI
    // cannot know a parameterised query's result columns statically, so the
    // schema is derived from real data and cached, then merged into
    // tools/list). Cleared on refreshMCPEntities().
    struct LearnedOutput {
        struct Column {
            std::set<std::string> types;  // seen or possible, NULL aside; none: only NULLs so far
            bool any = false;             // JSON or VARIANT: the next value may have any type
        };
        std::map<std::string, Column> columns;
        bool capped = false;
    };
    mutable std::mutex output_schema_mu_;
    mutable std::unordered_map<std::string, LearnedOutput> output_schema_cache_;
    // The endpoint table the cached schemas belong to (the one the tool list
    // was last built from); guarded by output_schema_mu_.
    mutable std::shared_ptr<const std::vector<EndpointConfig>> output_schema_snapshot_;
    // Adds the columns and types of the serialized row array `rows_json` to what
    // is known of `tool_name`'s rows. A client may read the schema only once, so
    // a column in `varying` gets all its possible types at once.
    void cacheOutputSchemaFromRows(const std::string& tool_name, const std::string& rows_json,
                                   bool capped = false, const VaryingJsonTypes& varying = {}) const;
    // The learned outputSchema (a JSON Schema string); empty when nothing is learned.
    std::string getCachedOutputSchema(const std::string& tool_name) const;
    // Tests only: runs in cacheOutputSchemaFromRows just before the insert.
    std::function<void()> before_output_schema_insert_for_test_;

    // Dependencies
    std::shared_ptr<ConfigManager> config_manager_;
    std::shared_ptr<DatabaseManager> db_manager_;
    std::shared_ptr<MCPSessionManager> session_manager_;
    std::shared_ptr<MCPClientCapabilitiesDetector> capabilities_detector_;
    std::unique_ptr<MCPToolHandler> tool_handler_;
    std::unique_ptr<MCPAuthHandler> auth_handler_;
    struct SSEStreamRegistry {
        mutable std::mutex mu;
        std::condition_variable cv;
        std::unordered_set<std::shared_ptr<SSEStreamBase>> active_streams;
        bool shutting_down = false;
    };

    std::unique_ptr<ConfigToolAdapter> config_tool_adapter_;
    const flapi::FlapiApp* registered_app_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_flag_;
    std::shared_ptr<SSEStreamRegistry> sse_registry_;
    McpCallAuthorizer call_authorizer_;
    McpCallFinished call_finished_;
    McpAuthFailed auth_failed_;
    // The host's authorizer replaces flAPI's per-endpoint role checks.
    bool host_authorizes_calls_ = false;
    // Which items a listing shows to a caller (Embedder::Options::mcp_list_filter).
    McpListFilter list_filter_;
    McpTaskHooksFactory task_hooks_;
    McpUiAppsProvider ui_apps_provider_;
    McpUiResourceProvider ui_resource_provider_;
    McpToolUiUriResolver tool_ui_uri_resolver_;
    std::optional<std::string> resolveToolUiResourceUri(const EndpointConfig* endpoint) const;
    static std::string attachToolUiMeta(const std::string& result_json, const std::string& ui_uri);
    std::unique_ptr<MCPTaskManager> task_manager_;
    int port_ = 8080;

    // Tasks extension handlers (modern era only).
    MCPResponse handleTasksGetRequest(const MCPRequest& request, const crow::request& http_req) const;
    MCPResponse handleTasksCancelRequest(const MCPRequest& request, const crow::request& http_req) const;
    // True when the modern client declared the io.modelcontextprotocol/tasks
    // extension; a task is never surfaced to a client that cannot poll it.
    static bool clientSupportsTasks(const MCPRequest& request);
    // Serialize a task snapshot into the MCP task result object.
    crow::json::wvalue taskToJson(const MCPTaskManager::Task& task) const;
};

} // namespace flapi
