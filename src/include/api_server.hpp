#pragma once

#include <cstdint>
#include <functional>
#include <optional>

#include <crow.h>
#include "crow/middlewares/cors.h"
#include "crow/compression.h"

#include "auth_middleware.hpp"
#include "flapi_app.hpp"
#include "handler_pool.hpp"
#include "config_manager.hpp"
#include "cors_middleware.hpp"
#include "database_manager.hpp"
#include "heartbeat_worker.hpp"
#include "open_api_doc_generator.hpp"
#include "rate_limit_middleware.hpp"
#include "request_handler.hpp"
#include "route_translator.hpp"
#include "mcp_route_handlers.hpp"
#include "mcp_session_manager.hpp"
#include "mcp_client_capabilities.hpp"
#include "rest_call_authorizer.hpp"

namespace flapi {


/// What a host program embedding flAPI (flapi::Embedder) adds or turns off.
struct APIServerHostOptions {
    /// The host's own routes, registered before the catch-all endpoint route.
    std::function<void(FlapiApp&)> routes;
    /// Asked about MCP calls (see McpCall).
    McpCallAuthorizer authorize_mcp_call;
    /// Notified after an allowed MCP call finishes (Embedder::Options::mcp_call_finished).
    McpCallFinished mcp_call_finished;
    /// Notified when MCP authentication answers HTTP 401 (Embedder::Options::mcp_auth_failed).
    McpAuthFailed mcp_auth_failed;
    /// true: authorize_mcp_call is the only authorization of MCP calls; flAPI's
    /// per-endpoint allowed-roles checks are skipped. Requires authorize_mcp_call.
    bool host_authorizes_mcp_calls = false;
    /// Which items an MCP listing shows to a caller (Embedder::Options::mcp_list_filter).
    McpListFilter mcp_list_filter;
    /// false: leave out flAPI's own service routes (/, /health, /health/live,
    /// /config, /doc, /doc.yaml, /doc/assets/..., /mcp/health, the config
    /// service's /api/v1/_config/...).
    bool service_routes = true;
    /// false: MCP tasks live in memory only; no flapi_mcp_tasks table.
    bool persist_mcp_tasks = true;
    /// Set: replaces `max-request-body-bytes` (0: no limit).
    std::optional<std::size_t> max_request_body_bytes;
    /// Set: replaces `cors.allow-origins` and turns on
    /// `cors.reject-disallowed-origins`; empty allows no origin.
    std::optional<std::vector<std::string>> cors_allow_origins;
    /// Asked about a failed MCP tool call (Embedder::Options::public_tool_error).
    std::function<std::string(const std::string&, const std::string&)> public_tool_error;
    /// How MCP tasks run (Embedder::Options::mcp_task_hooks).
    McpTaskHooksFactory mcp_task_hooks;
    /// Host-provided MCP App (`ui://...`) resource listing, resolution, and tool mapping.
    McpUiAppsProvider mcp_ui_apps;
    McpUiResourceProvider mcp_ui_resource_provider;
    McpToolUiUriResolver mcp_tool_ui_uri;
    /// REST call authorization, completion notification, and cache refresh hook.
    RestCallAuthorizer authorize_rest_call;
    RestCallFinished rest_call_finished;
    bool host_authorizes_rest_calls = false;
    CacheRefreshHook cache_refresh_hook;
};

class ConfigService;   // forward declaration
class HeartbeatWorker; // forward declaration

class APIServer 
{
public:
    using HostOptions = APIServerHostOptions;

    explicit APIServer(std::shared_ptr<ConfigManager> config_manager,
                      std::shared_ptr<DatabaseManager> db_manager,
                      bool config_service_enabled = false,
                      const std::string& config_service_token = "",
                      HostOptions host = {});
    ~APIServer();

    crow::response getConfig();
    crow::response refreshConfig();
    crow::response getLiveHealth();
    crow::response getHealth();
    
    void run(int port = 8080);

    /// How many threads to hand Crow.
    ///
    /// Crow runs a request handler on the io thread that owns its connection
    /// and dedicates one thread to accepting, so `concurrency` threads give
    /// `concurrency - 1` io threads. On a 1- or 2-vCPU container -
    /// Cloud Run's default - `hardware_concurrency()` therefore leaves a
    /// SINGLE io thread, and one slow synchronous query blocks every other
    /// connection on the instance, `/health` included (#120).
    ///
    /// io threads spend nearly all their time waiting on sockets, so
    /// over-providing them costs thread stacks rather than CPU. The floor
    /// makes head-of-line blocking improbable on a small instance instead of
    /// certain. It does not make it impossible - that needs handlers off the
    /// io threads, which is what #120 tracks.
    static std::uint16_t serverThreadCount(unsigned hardware_concurrency);


    void stop();

    // Getters for heartbeat worker
    std::shared_ptr<CacheManager> getCacheManager() const;
    std::shared_ptr<DatabaseManager> getDatabaseManager() const;

    // Render OpenAPI YAML regardless of service_routes.
    std::string generateOpenAPIDocYaml(bool describe_sql = false) const;

private:
    // warmEndpoint() is the heartbeat's, and nothing else's. Keeping it private
    // with a single friend is the structural half of #141: the public surface
    // no longer offers any way to drive an endpoint without an HTTP request,
    // so there is no second caller to grow the habit back.
    friend class HeartbeatWorker;
    friend struct APIServerTestAccess;

    /// Exercise an endpoint's full serving path - connection, extensions,
    /// template render, query - with no HTTP request behind it.
    ///
    /// Calls RequestHandler directly and NEVER app.handle_full(): see the long
    /// comment on the definition for the two null dereferences that taught us
    /// why a synthesised crow::request must not enter the router (#141).
    void warmEndpoint(const EndpointConfig& endpoint);

    void createApp();
    void setupRoutes(const std::function<void(FlapiApp&)>& host_routes, bool service_routes = true);
    void setupCORS(const std::optional<std::vector<std::string>>& host_allow_origins);
    void setupHeartbeat();
    void offloadToHandlerPool(
        const crow::request& req,
        crow::response& res,
        std::function<void(const crow::request&, crow::response&)> work);
    void handleDynamicRequest(const crow::request& req, crow::response& res);
    crow::response generateOpenAPIDoc();
    
    mutable FlapiApp app;

    // Worker threads that run request handlers off Crow's io threads (#120).
    // Null when the offload is disabled, in which case handlers run inline.
    //
    // DECLARED AFTER `app` deliberately. Members are destroyed in reverse
    // order, so this joins its workers before the io_contexts and connections
    // they post completions into are torn down. Declared before `app`, a
    // worker still mid-query when the process is stopping would post to a
    // destroyed io_service and then drop a keepalive holding a connection
    // whose socket belonged to it.
    std::unique_ptr<HandlerPool> handlerPool;
    /// stop() is reachable from the signal supervisor and from main.
    std::mutex stop_mutex_;
    /// Set by stop() and never cleared; run() refuses to start when it is set.
    std::atomic<bool> stop_requested_{false};
    /// The drain happens once; app.stop() is re-issued on every stop() call.
    bool drained_ = false;
    std::shared_ptr<ConfigManager> configManager;
    std::shared_ptr<ConfigService> configService;
    std::shared_ptr<DatabaseManager> dbManager;
    std::shared_ptr<OpenAPIDocGenerator> openAPIDocGenerator;
    std::shared_ptr<HeartbeatWorker> heartbeatWorker;
    std::unique_ptr<MCPRouteHandlers> mcpRouteHandlers;
    std::shared_ptr<MCPSessionManager> mcpSessionManager;
    std::shared_ptr<MCPClientCapabilitiesDetector> mcpCapabilitiesDetector;
    RequestHandler requestHandler;
    std::chrono::steady_clock::time_point startedAt;
    /// Handed to Crow in run(): a larger request body is refused with 413. 0: no limit.
    std::size_t maxRequestBodyBytes = 0;
    RestCallAuthorizer authorizeRestCall_;
    RestCallFinished restCallFinished_;
};

} // namespace flapi
