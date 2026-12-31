#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <string>
#include <thread>
#include <vector>
#include <yaml-cpp/yaml.h>

#include "api_server.hpp"
#include "mcp_constants.hpp"
#include <limits>
#include "usable_cpus.hpp"
#include "database_health.hpp"
#include "runtime_metrics.hpp"
#include "handler_pool.hpp"
#include "in_flight_registry.hpp"
#include "request_context.hpp"
#include "auth_middleware.hpp"
#include "database_manager.hpp"
#include "flapi_telemetry.hpp"

#include <chrono>
#include "config_service.hpp"
#include "config_tool_adapter.hpp"
#include "open_api_doc_generator.hpp"
#include "open_api_page.hpp"
#include "swagger_ui_assets.hpp"
#include "dashboard_app_handler.hpp"
#include "rate_limit_middleware.hpp"
#include "mcp_session_manager.hpp"
#include "mcp_client_capabilities.hpp"

namespace flapi {

APIServer::APIServer(std::shared_ptr<ConfigManager> cm, 
                     std::shared_ptr<DatabaseManager> db_manager, 
                     bool config_service_enabled,
                     const std::string& config_service_token,
                     HostOptions host)
    : configManager(cm), dbManager(db_manager), openAPIDocGenerator(std::make_shared<OpenAPIDocGenerator>(cm, db_manager)), requestHandler(dbManager, cm), startedAt(std::chrono::steady_clock::now())
{
    // MCP sessions are minted before any host authorizer runs: bounded in
    // number, and idle ones expire on a timer rather than only when touched.
    mcpSessionManager = std::make_shared<MCPSessionManager>();
    {
        const auto& mcp_cfg = cm->getMCPConfig();
        const auto idle = std::chrono::milliseconds(std::chrono::seconds(mcp_cfg.sessions_idle_timeout_s));
        mcpSessionManager->setMaxSessions(static_cast<std::size_t>(mcp_cfg.sessions_max_count));
        mcpSessionManager->setSessionTimeout(idle);
        mcpSessionManager->startExpiryTimer(
            std::clamp<std::chrono::milliseconds>(idle / 2, std::chrono::milliseconds(100), std::chrono::seconds(60)));
    }
    maxRequestBodyBytes = host.max_request_body_bytes
                              ? *host.max_request_body_bytes
                              : static_cast<std::size_t>(cm->getMaxRequestBodyBytes());

    // Handlers run off the io threads by default (#120). Sized from the
    // hardware, with a floor so a small instance still has somewhere to put
    // concurrent work, and a bounded queue so a slow backend sheds load
    // instead of growing without limit.
    //
    // FLAPI_DISABLE_HANDLER_OFFLOAD=1 restores the inline path, as an escape
    // hatch for a deployment that hits something this change did not
    // anticipate.
    {
        const char* disabled = std::getenv("FLAPI_DISABLE_HANDLER_OFFLOAD");
        if (disabled != nullptr && std::string(disabled) == "1") {
            CROW_LOG_WARNING << "handler offload disabled; a slow query will block "
                                "other connections on its io thread (#120)";
        } else {
            const unsigned hw = UsableCpus();
            const std::size_t pool_threads = hw > 4 ? hw : 4;
            handlerPool = std::make_unique<HandlerPool>(pool_threads, pool_threads * 32);
            CROW_LOG_INFO << "handler offload enabled with " << pool_threads
                          << " worker threads";
        }
    }

    // Initialize MCP client capabilities detector
    mcpCapabilitiesDetector = std::make_shared<MCPClientCapabilitiesDetector>();

    // Create ConfigToolAdapter for configuration management tools
    // Only initialize if config-service is enabled
    std::unique_ptr<ConfigToolAdapter> config_tool_adapter;
    if (config_service_enabled) {
        try {
            config_tool_adapter = std::make_unique<ConfigToolAdapter>(cm, db_manager, config_service_token);
            CROW_LOG_INFO << "ConfigToolAdapter initialized - config MCP tools available";
        } catch (const std::exception& e) {
            CROW_LOG_WARNING << "Failed to initialize ConfigToolAdapter: " << e.what();
            config_tool_adapter = nullptr;
        }
    } else {
        CROW_LOG_DEBUG << "Config service disabled - config MCP tools will not be available";
        config_tool_adapter = nullptr;
    }

    // Initialize MCP route handlers (always enabled in unified configuration)
    // Port will be passed when registering routes
    CROW_LOG_INFO << "Initializing MCP Route Handlers...";
    try {
        mcpRouteHandlers = std::make_unique<MCPRouteHandlers>(cm, db_manager, mcpSessionManager,
                                                               mcpCapabilitiesDetector,
                                                               std::move(config_tool_adapter),
                                                               cm->getHttpPort(), host.persist_mcp_tasks);
        CROW_LOG_DEBUG << "MCP Route Handlers initialized successfully";
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Failed to initialize MCP Route Handlers: " << e.what();
        mcpRouteHandlers = nullptr;
    }

    if (host.host_authorizes_mcp_calls && !host.authorize_mcp_call) {
        // Never skip flAPI's role checks without a host authorizer to replace them.
        throw std::invalid_argument("host_authorizes_mcp_calls requires an MCP call authorizer");
    }
    if (host.host_authorizes_rest_calls && !host.authorize_rest_call) {
        // Never skip flAPI's role checks without a host authorizer to replace them.
        throw std::invalid_argument("host_authorizes_rest_calls requires a REST call authorizer");
    }
    authorizeRestCall_ = std::move(host.authorize_rest_call);
    restCallFinished_ = std::move(host.rest_call_finished);
    if (mcpRouteHandlers) {
        mcpRouteHandlers->setCallAuthorizer(std::move(host.authorize_mcp_call), host.host_authorizes_mcp_calls);
        mcpRouteHandlers->setCallFinished(std::move(host.mcp_call_finished));
        mcpRouteHandlers->setAuthFailed(std::move(host.mcp_auth_failed));
        mcpRouteHandlers->setPublicToolError(std::move(host.public_tool_error));
        mcpRouteHandlers->setTaskHooks(std::move(host.mcp_task_hooks));
        mcpRouteHandlers->setListFilter(std::move(host.mcp_list_filter));
        mcpRouteHandlers->setHostUiHooks(std::move(host.mcp_ui_apps),
                                         std::move(host.mcp_ui_resource_provider),
                                         std::move(host.mcp_tool_ui_uri));
    } else if (host.authorize_mcp_call || host.mcp_list_filter || host.mcp_call_finished || host.mcp_auth_failed ||
               host.mcp_ui_apps || host.mcp_ui_resource_provider || host.mcp_tool_ui_uri) {
        // The host asked to decide or audit MCP calls or listings; without the handlers there are none.
        throw std::runtime_error(std::string("the MCP route handlers did not initialize, so the host's MCP ")
                                 + (host.authorize_mcp_call ? "call authorizer"
                                    : host.mcp_list_filter ? "list filter"
                                    : "audit hook")
                                 + " cannot be installed");
    }

    CROW_LOG_INFO << "APIServer MCP Route Handlers status: " << (mcpRouteHandlers ? "initialized" : "failed to initialize");

    // Initialize ConfigService with token authentication
    configService = std::make_shared<ConfigService>(configManager, dbManager, config_service_enabled, config_service_token);

    if (host.cache_refresh_hook && dbManager) {
        if (auto cache_manager = dbManager->getCacheManager()) {
            cache_manager->setRefreshHook(std::move(host.cache_refresh_hook));
        }
    }

    createApp();
    app.get_middleware<AuthMiddleware>().setSkipRoleChecks(host.host_authorizes_rest_calls);
    setupRoutes(host.routes, host.service_routes);
    setupCORS(host.cors_allow_origins);
    setupHeartbeat();

    CROW_LOG_INFO << "APIServer initialized with MCP support";
}

APIServer::~APIServer() {
    heartbeatWorker->stop();
}

void APIServer::createApp() 
{
    // Configure middlewares
    app.get_middleware<RequestContextMiddleware>().setConfigManager(configManager);
    app.get_middleware<RateLimitMiddleware>().setConfig(configManager);
    app.get_middleware<AuthMiddleware>().initialize(configManager, dbManager);
    app.get_middleware<AuthMiddleware>().setRateLimiter(&app.get_middleware<RateLimitMiddleware>());
    if (configService) {
        configService->setAuthSecretsRefreshCallback([this]() {
            const SecretsRefreshReport report = app.get_middleware<AuthMiddleware>().refreshSecretsNow();
            crow::json::wvalue body;
            body["success"] = (report.failed == 0);
            body["refreshed"] = static_cast<std::uint64_t>(report.refreshed);
            body["updated"] = static_cast<std::uint64_t>(report.updated);
            body["failed"] = static_cast<std::uint64_t>(report.failed);
            auto secrets_list = crow::json::wvalue::list();
            for (const auto& s : report.secrets) {
                secrets_list.push_back(s);
            }
            body["secrets"] = std::move(secrets_list);
            auto failed_list = crow::json::wvalue::list();
            for (const auto& s : report.failed_secrets) {
                failed_list.push_back(s);
            }
            body["failed_secrets"] = std::move(failed_list);
            return body;
        });
    }
}

void APIServer::setupRoutes(const std::function<void(FlapiApp&)>& host_routes, bool service_routes) {
    CROW_LOG_INFO << "Setting up routes...";
    CROW_LOG_INFO << "APIServer setupRoutes called - MCP Route Handlers available: " << (mcpRouteHandlers ? "yes" : "no");

    // flAPI's own service routes; a host program may serve its own instead.
    if (service_routes) {
    CROW_ROUTE(app, "/")([](){
        CROW_LOG_INFO << "Root route accessed";
        std::string logo = R"(
         ___
     ___( o)>   Welcome to
     \ <_. )    flAPI
      `---'    

    Fast and Flexible API Framework
        powered by DuckDB
    )";
        return crow::response(200, "text/plain", logo);
    });

    CROW_ROUTE(app, "/health/live")
        .methods("GET"_method)
        ([this]() {
            return getLiveHealth();
        });

    CROW_ROUTE(app, "/health")
        .methods("GET"_method)
        ([this]() {
            return getHealth();
        });

    configService->setDocGenerator(openAPIDocGenerator);
    configService->registerRoutes(app);

    // /config returns the whole configuration: every endpoint, and every
    // connection's `init` SQL and properties. It was served to anyone who
    // could reach the port - no token, and registered even when the config
    // service was switched off - so a default deployment disclosed its own
    // credentials on request. Verified against a running server: a password in
    // connections.*.properties came back in the body of an unauthenticated GET.
    //
    // It now requires the same token as every other configuration route.
    // Properties are redacted at the source as well (config_manager.cpp), but
    // redaction alone is not enough here: a credential can sit inside the
    // `init` SQL - the shipped SAP example puts a PASSWD literal there - and
    // no key-name predicate can find it.
    CROW_ROUTE(app, "/config")
        .methods("GET"_method)
        ([this](const crow::request& req, crow::response& res) {
            if (!configService || !configService->validateToken(req)) {
                res = crow::response(401, "Unauthorized: configuration access requires the config-service token");
                res.end();
                return;
            }
            res = getConfig();
            res.end();
        });

    CROW_ROUTE(app, "/config")
        .methods("DELETE"_method)
        ([this](const crow::request& req, crow::response& res) {
            // The token is still checked first, like every /config access.
            if (!configService || !configService->validateToken(req)) {
                res = crow::response(401, "Unauthorized: configuration access requires the config-service token");
                res.end();
                return;
            }
            // A whole-config refresh does not exist (ConfigManager::refreshConfig
            // throws "Not implemented"), so this answered 500 - a server fault -
            // for a request that simply is not supported. 405 says so, and Allow
            // names what is. Reload one endpoint with
            // POST /api/v1/_config/endpoints/<slug>/reload instead.
            res = crow::response(405, "Method Not Allowed: /config supports GET only; reload an endpoint with "
                                      "POST /api/v1/_config/endpoints/<slug>/reload");
            res.set_header("Allow", "GET");
            res.end();
        });

    CROW_ROUTE(app, "/doc")
        .methods("GET"_method)
        ([this]() {
            return generateOpenAPIPage(configManager);
        });

    // The Swagger UI's own files (swagger-ui-dist 5.18.2, built into the binary):
    // /doc must work with no route to unpkg.com. An exact match against a fixed
    // list - the name never reaches the file system.
    CROW_ROUTE(app, "/doc/assets/<string>")
        .methods("GET"_method)
        ([](const std::string& name) {
            const auto* asset = FindSwaggerUiAsset(name);
            if (asset == nullptr) {
                return crow::response(404);
            }
            crow::response res(200);
            res.set_header("Content-Type", asset->content_type);
            // Immutable for this binary: the content only changes with a release.
            res.set_header("Cache-Control", "public, max-age=86400");
            res.body.assign(reinterpret_cast<const char*>(asset->data), asset->size);
            return res;
        });

    CROW_ROUTE(app, "/doc.yaml")
        .methods("GET"_method)
        ([this]() {
            return generateOpenAPIDoc();
        });

    }

    // Dashboard MCP App static assets (/ui-assets/<version>/<asset_path>), registered
    // BEFORE the catch-all /<path> route so assets always resolve safely.
    CROW_ROUTE(app, "/ui-assets/<path>")
        .methods("GET"_method)
        ([this](const std::string& rel_path) {
            const auto slash = rel_path.find('/');
            if (slash == std::string::npos || slash == 0 || slash + 1 >= rel_path.size()) {
                return crow::response(404);
            }
            const std::string req_version = rel_path.substr(0, slash);
            const std::string asset_path = rel_path.substr(slash + 1);
            const auto& dash_cfg = configManager->getDashboardsGlobalConfig();
            if (dash_cfg.ui_assets_dir.empty() || dash_cfg.ui_assets_version.empty()) {
                return crow::response(404);
            }
            auto provider = FileProviderFactory::CreateProvider(dash_cfg.ui_assets_dir);
            const auto asset = DashboardAppHandler::resolveAsset(
                dash_cfg.ui_assets_dir, dash_cfg.ui_assets_version, req_version, asset_path, *provider);
            if (!asset.found) {
                return crow::response(404);
            }
            crow::response res(200);
            res.set_header("Content-Type", asset.content_type);
            res.set_header("Cache-Control", "public, max-age=31536000, immutable");
            res.set_header("X-Content-Type-Options", "nosniff");
            res.set_header("Content-Security-Policy", "default-src 'none'; sandbox");
            res.body = std::move(asset.body);
            return res;
        });

    // Register MCP routes BEFORE the catch-all route
    // This ensures /mcp/jsonrpc matches before the catch-all /<path> route
    if (mcpRouteHandlers) {
        mcpRouteHandlers->registerRoutes(
            app,
            configManager->getHttpPort(),
            service_routes,
            [this](const crow::request& req,
                   crow::response& res,
                   std::function<void(const crow::request&, crow::response&)> work) {
                offloadToHandlerPool(req, res, std::move(work));
            });
    } else {
        CROW_LOG_WARNING << "MCP Route Handlers not initialized, skipping MCP route registration";
    }

    // A host program's own routes (flapi::Embedder), before the catch-all.
    if (host_routes) {
        host_routes(app);
    }

    // Endpoint route (supports GET, POST, PUT, PATCH, DELETE)
    // Must be registered LAST so specific routes (like /mcp/jsonrpc) match first
    CROW_ROUTE(app, "/<path>")
        .methods("GET"_method, "POST"_method, "PUT"_method, "PATCH"_method, "DELETE"_method)
        ([this](const crow::request& req, crow::response& res, std::string path) {
            offloadToHandlerPool(req, res, [this](const crow::request& r, crow::response& out) {
                handleDynamicRequest(r, out);
            });
        });

    CROW_LOG_INFO << "Routes set up completed";
}

void APIServer::offloadToHandlerPool(
    const crow::request& req,
    crow::response& res,
    std::function<void(const crow::request&, crow::response&)> work) {
    // Crow runs handlers on the io thread that owns the connection, so a slow
    // synchronous query holds that thread for the whole query and every other
    // connection assigned to it waits - GET /health included, which is how a
    // stalled instance is supposed to report itself. Measured on one ~5s query
    // with 40 concurrent probes and a single io thread: 40/40 blocked, 0/40
    // reported the stall (#120).
    //
    // The work therefore moves to a pool thread and only the completion is
    // posted back to the owning io_service, which is the thread Crow expects to
    // touch the connection's buffers.
    //
    // Every request arriving here came off a socket, so `io_service` and
    // `middleware_context` are both non-null. That is a property of the code
    // now rather than a hope: the one non-HTTP caller - the heartbeat - no
    // longer enters the router at all. See warmEndpoint() for the two crashes
    // that cost, and scripts/check_no_synthetic_router_entry.sh for what stops
    // a future caller reintroducing it.
    if (!handlerPool || !req.io_context || !res.connection_keepalive) {
        work(req, res);
        res.end();
        return;
    }

    // Everything the worker needs to reconstitute this request's ambient state.
    // Both are thread-local by design - see SpanScope::Activation and
    // RequestContextScope - so neither survives the hop on its own.
    auto* rc = RequestContextScope::current();
    auto& mw = app.get_context<RequestContextMiddleware>(req);
    // Holds the connection open across the offload. Without it,
    // prepare_buffers() clears the connection's only remaining owners and
    // destroys it before it finishes using itself.
    auto keepalive = res.connection_keepalive;

    // The response must be completed EXACTLY once, on every exit path. Making
    // that a property of the code - remembering to post a completion in each
    // branch - is how a non-std::exception escape left the connection hung: the
    // read loop is paused and the deadline timer cancelled, so nothing else
    // would ever finish it, finish() would never run, and the in-flight slot
    // would never clear, leaving readiness stuck at 503 for the life of the
    // process.
    //
    // So it is a property of the TYPE instead. Whatever happens to the job,
    // this posts something.
    struct Completer {
        crow::response* res;
        const crow::request* req;
        std::shared_ptr<void> keepalive;
        // Made ambient again on the io thread while the response is completed,
        // so Crow's "Response:" line for it - written there - carries the
        // request id like every other line of the request.
        RequestContext* rc = nullptr;
        int code = 500;
        std::string body = "Internal Server Error";
        crow::ci_map headers;
        // EVERY field of crow::response a handler can set has to make the hop,
        // not just the obvious three.
        //
        // These were dropped, and dropping `compressed` silently corrupted
        // Arrow IPC responses: the Arrow path sets `compressed = false` (its
        // payload has its own LZ4/ZSTD framing) and an explicit Content-Length.
        // The flag stayed true on the real response, so Crow gzipped the body
        // while the length header described the uncompressed size, and every
        // client got a truncated stream -
        // "IncompleteRead(826858 bytes read, 1851846 more expected)".
        // 15 of 18 Arrow integration tests went red on the offload branch and
        // green on main.
        //
        // Anything added to crow::response in a future version has to be added
        // here too; check_crow_response_fields.sh fails the build if the struct
        // grows a field this does not carry.
#ifdef CROW_ENABLE_COMPRESSION
        bool compressed = true;
#endif
        bool skip_body = false;
        bool manual_length_header = false;
        // crow::response::file_info is deliberately NOT carried - see
        // scripts/check_crow_response_fields.py's NOT_CARRIED.
        bool armed = true;

        void take(crow::response& from) {
            code = from.code;
            body = std::move(from.body);
            headers = std::move(from.headers);
#ifdef CROW_ENABLE_COMPRESSION
            compressed = from.compressed;
#endif
            skip_body = from.skip_body;
            manual_length_header = from.manual_length_header;
        }

        ~Completer() {
            if (!armed) {
                return;
            }
            asio::post(*req->io_context,
                       [res = res, keepalive = keepalive, rc = rc, code = code,
                        body = std::move(body),
                        headers = std::move(headers),
#ifdef CROW_ENABLE_COMPRESSION
                        compressed = compressed,
#endif
                        skip_body = skip_body,
                        manual_length_header = manual_length_header]() mutable {
                           res->code = code;
                           res->body = std::move(body);
                           for (auto& header : headers) {
                               res->set_header(header.first, header.second);
                           }
#ifdef CROW_ENABLE_COMPRESSION
                           res->compressed = compressed;
#endif
                           res->skip_body = skip_body;
                           res->manual_length_header = manual_length_header;
                           RequestContextScope::activate(rc);
                           res->end();
                           // finish() normally released it already; never leave
                           // it set on the io thread.
                           RequestContextScope::clearIf(rc);
                       });
        }
    };

    // The io thread must stop claiming this request the moment the work leaves
    // it. Crow logs "Request:" for the NEXT connection on this thread before
    // that request's before_handle runs, so leaving t_current set here stamps
    // the offloaded request's id and trace id onto another request's log lines
    // - the exact correlation the release advertises.
    const bool queued = handlerPool->submit(
        [&req, &res, rc, &mw, keepalive, work = std::move(work)]() mutable {
            Completer completer{&res, &req, keepalive, rc};

            RequestContextScope::activate(rc);
            const auto span_activation = mw.span.activateOnThisThread();

            crow::response local;
            try {
                work(req, local);
                completer.take(local);
            } catch (const std::exception& e) {
                CROW_LOG_ERROR << "handler threw off the io thread: " << e.what();
            } catch (...) {
                CROW_LOG_ERROR << "handler threw a non-standard exception off the io thread";
            }

            RequestContextScope::clearIf(rc);
            // ~Completer posts the completion, whichever way we leave.
        });

    if (queued) {
        RequestContextScope::clearIf(rc);
        // Release the span's activation on THIS thread while it is still the
        // innermost one, so the context stack detaches in LIFO order. The
        // worker re-activates on its own thread; the span itself stays live and
        // is ended in finish() as before.
        mw.span.suspendActivation();
    }

    if (!queued) {
        // The queue is full. Answering 503 here is the honest reply to more
        // work than this instance can take; silently queueing it would
        // eventually serve a client that stopped waiting.
        CROW_LOG_WARNING << "handler pool is saturated; shedding a request";
        res.code = 503;
        res.set_header("Content-Type", "text/plain");
        res.set_header("Retry-After", "1");
        res.body = "Server is at capacity. Try again shortly.";
        res.end();
    }
}

void APIServer::setupCORS(const std::optional<std::vector<std::string>>& host_allow_origins) {
    const auto& cors_cfg = configManager->getCorsConfig();

    auto& cors = app.get_middleware<crow::CORSHandler>();
    auto& rules = cors.global();

    // Crow's built-in CORSHandler covers methods + headers. Origin handling
    // is intentionally left as the wildcard default here so it doesn't
    // conflict with FlapiCorsMiddleware, which sets ACAO per request based
    // on the configured allowlist (see cors_middleware.cpp).
    if (cors_cfg.allow_headers.empty()) {
        rules.headers("*");
    } else {
        for (const auto& h : cors_cfg.allow_headers) {
            rules.headers(h);
        }
    }

    if (cors_cfg.allow_methods.empty()) {
        rules.methods("GET"_method, "POST"_method, "PUT"_method,
                      "PATCH"_method, "DELETE"_method);
    } else {
        for (const auto& m : cors_cfg.allow_methods) {
            if (m == "GET") {
                rules.methods("GET"_method);
            } else if (m == "POST") {
                rules.methods("POST"_method);
            } else if (m == "PUT") {
                rules.methods("PUT"_method);
            } else if (m == "PATCH") {
                rules.methods("PATCH"_method);
            } else if (m == "DELETE") {
                rules.methods("DELETE"_method);
            } else if (m == "OPTIONS") {
                rules.methods("OPTIONS"_method);
            } else if (m == "HEAD") {
                rules.methods("HEAD"_method);
            }
        }
    }

    // Hand the allowlist to the flapi-owned middleware so it can resolve
    // the per-request `Access-Control-Allow-Origin` value.
    auto& flapi_cors = app.get_middleware<FlapiCorsMiddleware>();
    flapi_cors.initialize(configManager);
    if (host_allow_origins) {
        flapi_cors.rejectOriginsExcept(*host_allow_origins);
    }
}

void APIServer::setupHeartbeat() {
    heartbeatWorker = std::make_shared<HeartbeatWorker>(configManager, *this);
    heartbeatWorker->start();
}

void APIServer::handleDynamicRequest(const crow::request& req, crow::response& res)
{
    // Latency is measured from the START of the request (the first
    // middleware), not from here. Starting the clock in the handler left out
    // everything before it - Basic auth's PBKDF2 alone is ~165 ms - so the
    // metrics reported 1.5 ms while clients waited 200 ms.
    const auto* request_ctx = RequestContextScope::current();
    const auto t0 = request_ctx != nullptr ? request_ctx->t0 : std::chrono::steady_clock::now();
    std::string path = req.url;
    // Match endpoint by both path and HTTP method
    std::string method = crow::method_name(req.method);
    const auto endpoint = configManager->getEndpointForRequest(path, method);

    // The middleware deliberately does not resolve routes (that would be a third
    // O(N) scan per request, and would tax /health, which resolves nothing
    // today). The handler already knows the template, so it writes it back.
    if (auto* rc = RequestContextScope::current(); rc != nullptr && endpoint != nullptr) {
        // Copy, not a view: `endpoint` is pinned only for this function, while
        // route_template is read later in after_handle.
        rc->route_template_storage = endpoint->urlPath;
        rc->route_template = rc->route_template_storage;

        // Per-endpoint capture override, so the middleware can resolve the
        // effective tier. A global `capture: off` still wins over it.
        if (endpoint->mcp_tool) {
            rc->endpoint_capture = endpoint->mcp_tool->response.tracing_capture;
        }

        // Declared request fields only - never the raw query string. A field the
        // endpoint declares is part of its contract; an arbitrary query parameter
        // is not, and exporting one would leak whatever a caller appended.
        // Values are still redacted and clamped downstream, and are emitted ONLY
        // at the payload tier.
        for (const auto& field : endpoint->request_fields) {
            // Query fields only. A field declared as `field-in: body` or
            // `header` is not in the query string, and reading it from there
            // would attribute an unrelated caller-supplied value to its name.
            if (!field.fieldIn.empty() && field.fieldIn != "query") {
                continue;
            }
            const auto value = req.url_params.get(field.fieldName);
            if (value != nullptr) {
                rc->audit_params.emplace_back(field.fieldName, value);
            }
        }
    }

    // Emit one rest_endpoint_served with the ROUTE TEMPLATE (never the filled
    // path), status class, duration, and whether the endpoint is cache-backed.
    // Errors are emitted with an enumerated class only (no message/SQL/body).
    auto emit_telemetry = [&](const std::string& route_template, bool cache_hit) {
        const double duration_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
        RuntimeMetrics::instance().recordRest(
            method, route_template, res.code,
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0),
            RuntimeMetrics::isCacheUnavailableResponse(res.code, res.body));
        auto& telemetry = flapi::GlobalTelemetry();
        telemetry.restEndpointServed(method, route_template, res.code, duration_ms, cache_hit);
        if (res.code >= 500) {
            telemetry.error("server_error", "rest_endpoint_served", route_template);
        } else if (res.code == 400) {
            telemetry.error("bad_request", "rest_endpoint_served", route_template);
        }
    };

    if (!endpoint) {
        res.code = 404;
        res.body = "Not Found";
        res.end();
        emit_telemetry("<unmatched>", false);
        return;
    }

    std::vector<std::string> paramNames;
    std::map<std::string, std::string> pathParams;

    bool matched = RouteTranslator::matchAndExtractParams(endpoint->urlPath, path, paramNames, pathParams);

    if (!matched) {
        res.code = 404;
        res.body = "Not Found";
        res.end();
        emit_telemetry("<unmatched>", false);
        return;
    }

    // The route was matched on the RAW path, so an encoded "%2F" stayed inside
    // its segment. Decode each captured value once, here, before anything
    // validates or renders it (#220): `/customers/%37` is id 7, and
    // `/names/John%20Doe` is "John Doe". A malformed escape is the client's
    // mistake, not a missing route.
    for (auto& [name, value] : pathParams) {
        std::string decoded;
        if (!RouteTranslator::percentDecodePathValue(value, decoded)) {
            res.code = 400;
            res.set_header("Content-Type", "application/json");
            crow::json::wvalue body;
            body["error"] = "Invalid percent-encoding in path parameter '" + name + "'";
            res.write(body.dump());
            res.end();
            emit_telemetry(endpoint->urlPath, false);
            return;
        }
        value = std::move(decoded);
    }

    // Build auth params from middleware context for template variable injection.
    //
    // Unguarded: this function is reachable only from the router, so `req`
    // came off a socket and `middleware_context` is non-null. It was guarded
    // for a while because the heartbeat synthesised a bare crow::request and
    // fed it to app.handle_full(), which reached this dereference four hundred
    // lines from the offload guard added for the same reason. That caller is
    // gone - see warmEndpoint().
    std::map<std::string, std::string> auth_params;
    auto& auth_ctx = app.get_context<AuthMiddleware>(req);
    if (auth_ctx.authenticated) {
        auth_params["__auth_username"] = auth_ctx.username;
        auth_params["__auth_email"]    = auth_ctx.email;
        auth_params["__auth_type"]     = auth_ctx.auth_type;
        auth_params["__auth_authenticated"] = "true";
        std::string roles;
        for (const auto& r : auth_ctx.roles) {
            if (!roles.empty()) {
                roles += ",";
            }
            roles += r;
        }
        auth_params["__auth_roles"] = roles;
    }

    // A database invalidated by an internal error fails every query until the
    // process restarts; say so (503) instead of a 500 per request. Checked
    // after the request too: the request that hit the invalidation answers the
    // same way.
    const auto fatal_response = [&res]() {
        res.code = 503;
        res.set_header("Content-Type", "application/json");
        res.set_header("Retry-After", "30");
        res.body = DatabaseHealth::FatalResponseJson();
    };
    if (DatabaseHealth::IsFatal()) {
        fatal_response();
        res.end();
        emit_telemetry(endpoint->urlPath, false);
        return;
    }

    RestPrincipal rest_principal;
    rest_principal.authenticated = auth_ctx.authenticated;
    rest_principal.subject = auth_ctx.username;
    rest_principal.email = auth_ctx.email;
    rest_principal.roles = auth_ctx.roles;
    rest_principal.auth_type = auth_ctx.auth_type;
    const RestCall rest_call{method, path, endpoint->urlPath, req, rest_principal, pathParams, endpoint.get(), false};

    if (authorizeRestCall_) {
        std::optional<RestCallRefusal> refusal;
        try {
            refusal = authorizeRestCall_(rest_call);
        } catch (const std::exception& e) {
            CROW_LOG_ERROR << "REST authorizer threw for " << method << " " << endpoint->urlPath << ": " << e.what();
            res.code = 500;
            res.set_header("Content-Type", "application/json");
            res.body = R"({"error":"Internal Server Error","message":"The host could not authorize this request."})";
            res.end();
            emit_telemetry(endpoint->urlPath, false);
            return;
        } catch (...) {
            CROW_LOG_ERROR << "REST authorizer threw a non-standard exception for " << method << " " << endpoint->urlPath;
            res.code = 500;
            res.set_header("Content-Type", "application/json");
            res.body = R"({"error":"Internal Server Error","message":"The host could not authorize this request."})";
            res.end();
            emit_telemetry(endpoint->urlPath, false);
            return;
        }
        if (refusal) {
            res.code = refusal->status_code > 0 ? refusal->status_code : 403;
            res.set_header("Content-Type", refusal->content_type.empty() ? "application/json" : refusal->content_type);
            res.body = refusal->body;
            res.end();
            emit_telemetry(endpoint->urlPath, false);
            return;
        }
    }

    {
        const auto rest_started = std::chrono::steady_clock::now();
        struct RestFinishedGuard {
            const RestCallFinished& cb;
            const RestCall& call;
            const crow::response& res;
            std::chrono::steady_clock::time_point started;
            ~RestFinishedGuard() {
                if (!cb) {
                    return;
                }
                const auto* rc = RequestContextScope::current();
                const std::int64_t rows = (rc && rc->row_count >= 0) ? rc->row_count : 0;
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count();
                const std::int64_t duration_ms = elapsed >= 0 ? elapsed : 0;
                try {
                    cb(call, res.code, rows, duration_ms);
                } catch (const std::exception& e) {
                    CROW_LOG_ERROR << "rest_call_finished callback threw: " << e.what();
                } catch (...) {
                    CROW_LOG_ERROR << "rest_call_finished callback threw a non-standard exception";
                }
            }
        } finished_guard{restCallFinished_, rest_call, res, rest_started};

        requestHandler.handleRequest(req, res, *endpoint, pathParams, auth_params);
        if (res.code >= 500 && DatabaseHealth::IsFatal()) {
            fatal_response();
        }
    }

    // flapi has no per-request cache hit/miss signal (the "cache" is a
    // materialized DuckLake table the template queries); the honest bounded
    // value is whether this endpoint is cache-backed. See TELEMETRY.md.
    emit_telemetry(endpoint->urlPath, dbManager->isCacheEnabled(*endpoint));
}

crow::response APIServer::getConfig() {
    try {
        crow::json::wvalue config;
        config["flapi"] = configManager->getFlapiConfig();
        config["endpoints"] = configManager->getEndpointsConfig();
        return crow::response(200, config.dump(2));
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Error in getConfig: " << e.what();
        return crow::response(500, std::string("Internal Server Error: ") + e.what());
    }
}

crow::response APIServer::refreshConfig() {
    try {
        configManager->refreshConfig();
        return crow::response(200, "Configuration refreshed successfully");
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Failed to refresh configuration: " << e.what();
        return crow::response(500, std::string("Failed to refresh configuration: ") + e.what());
    }
}

namespace {
// An invalidated DuckDB never recovers in-process (DatabaseHealth), so even
// LIVENESS fails: a supervisor that only probes /health/live must restart it.
std::optional<crow::response> fatalHealthResponse() {
    const auto reason = DatabaseHealth::FatalReason();
    if (!reason) {
        return std::nullopt;
    }
    crow::json::wvalue health;
    health["status"] = "fatal";
    health["reason"] = *reason;
    health["message"] = DatabaseHealth::FatalMessage();
    return crow::response(503, health);
}
}  // namespace

crow::response APIServer::getLiveHealth() {
    if (auto fatal = fatalHealthResponse()) {
        return std::move(*fatal);
    }
    crow::json::wvalue health;
    health["status"] = "live";
    return crow::response(200, health);
}

crow::response APIServer::getHealth() {
    if (auto fatal = fatalHealthResponse()) {
        return std::move(*fatal);
    }
    crow::json::wvalue health;
    const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - startedAt);
    health["uptime_s"] = static_cast<int64_t>(uptime.count());

    CacheManager::CacheReadinessSummary summary;
    auto cache_manager = getCacheManager();
    if (cache_manager) {
        summary = cache_manager->getReadinessSummary();
    }

    health["caches"]["total"] = summary.total;
    // `ready` excludes `stale` (serving the last snapshot while refreshes
    // fail): a stale cache was counted as ready, so the numbers said all was
    // well while `status` said degraded.
    health["caches"]["ready"] = summary.ready - summary.stale;
    health["caches"]["stale"] = summary.stale;
    health["caches"]["failed"] = summary.failed;
    health["caches"]["unbuilt"] = summary.unbuilt;

    // A stalled request is checked BEFORE cache state, because it is the more
    // serious condition: caches degrade loudly, a wedged backend does not.
    //
    // This measures the symptom rather than probing the resource. A probe would
    // have to touch each connection, and a probe against a wedged one blocks
    // forever - leaking a thread per health check. Request age costs nothing
    // and catches any stall, whatever caused it.
    const int stall_timeout_s = configManager ? configManager->getStallTimeoutSeconds() : 0;
    const auto oldest = InFlightRegistry::oldestAge(std::chrono::steady_clock::now());
    health["mcp"]["sessions"] = static_cast<int64_t>(mcpSessionManager ? mcpSessionManager->getActiveSessionCount() : 0);
    health["requests"]["in_flight"] = static_cast<int64_t>(InFlightRegistry::inFlight());
    health["requests"]["oldest_ms"] = static_cast<int64_t>(oldest.count());

    if (stall_timeout_s > 0 && oldest >= std::chrono::seconds(stall_timeout_s)) {
        health["status"] = "stalled";
        health["stalled_after_s"] = stall_timeout_s;
        // Deliberately blunt: a request outliving this budget means something
        // downstream stopped answering, and the instance should be taken out of
        // rotation rather than handed more traffic it cannot serve.
        return crow::response(503, health);
    }

    if (summary.failed > 0) {
        health["status"] = "degraded";
        std::vector<crow::json::wvalue> failed;
        for (const auto& cache : summary.failed_caches) {
            crow::json::wvalue item;
            item["table"] = cache.table;
            item["schema"] = cache.schema;
            // The error text (SQL, file paths) stays in the server log; /health is
            // unauthenticated.
            item["state"] = "failed";
            failed.push_back(std::move(item));
        }
        health["failed"] = std::move(failed);
        return crow::response(503, health);
    }

    // Unbuilt caches are a decision (warm-up skipped), not a start in progress.
    if (summary.ready + summary.unbuilt < summary.total) {
        health["status"] = "starting";
        std::vector<crow::json::wvalue> pending;
        for (const auto& cache : summary.pending_caches) {
            crow::json::wvalue item;
            item["table"] = cache.table;
            item["schema"] = cache.schema;
            pending.push_back(std::move(item));
        }
        health["pending"] = std::move(pending);
        return crow::response(503, health);
    }

    if (summary.stale > 0 || summary.unbuilt > 0) {
        // Serving, but not everything: a refresh is failing (the last snapshot is returned),
        // or warm-up was skipped and a cache table does not exist yet. 200 so a load balancer
        // or startup probe keeps going; "degraded" so a monitor can alert.
        health["status"] = "degraded";
        auto list = [](const std::vector<CacheManager::CacheReadiness>& caches, const char* state) {
            std::vector<crow::json::wvalue> items;
            for (const auto& cache : caches) {
                crow::json::wvalue item;
                item["table"] = cache.table;
                item["schema"] = cache.schema;
                item["state"] = state;
                items.push_back(std::move(item));
            }
            return items;
        };
        if (summary.stale > 0) {
            health["stale"] = list(summary.stale_caches, "stale");
        }
        if (summary.unbuilt > 0) {
            health["unbuilt"] = list(summary.unbuilt_caches, "unbuilt");
        }
        return crow::response(200, health);
    }

    health["status"] = "ready";
    return crow::response(200, health);
}

crow::response APIServer::generateOpenAPIDoc() {
    YAML::Node doc = openAPIDocGenerator->generateDoc(app);
    
    // Convert YAML::Node to string
    std::stringstream ss;
    ss << doc;
    
    return crow::response(200, ss.str());
}

std::string APIServer::generateOpenAPIDocYaml(bool describe_sql) const {
    YAML::Node doc = openAPIDocGenerator->generateDoc(app, describe_sql);
    std::stringstream ss;
    ss << doc;
    return ss.str();
}

std::uint16_t APIServer::serverThreadCount(unsigned hardware_concurrency) {
    // Test seam. A test for #120 has to be able to produce the condition the
    // issue is about - a slow query monopolising the io thread a probe needs -
    // and on a many-core machine the floor makes that vanishingly unlikely.
    // Without this the test passes against the un-offloaded server too, which
    // is exactly the trap the first version of it fell into.
    if (const char* override_threads = std::getenv("FLAPI_IO_THREADS")) {
        const int parsed = std::atoi(override_threads);
        if (parsed >= 2 && parsed <= 64) {
            return static_cast<std::uint16_t>(parsed);
        }
    }

    // 8 total -> 7 io threads. Enough that a single stuck query leaves the
    // instance answering, small enough to be unremarkable on a 1-vCPU
    // container. Crow clamps anything below 2 itself.
    constexpr unsigned kFloor = 8;
    const unsigned threads = hardware_concurrency > kFloor ? hardware_concurrency : kFloor;
    // Crow takes a uint16_t; a machine reporting more cores than that is not
    // a reason to wrap around to nothing.
    constexpr unsigned kMax = 64;
    return static_cast<std::uint16_t>(threads < kMax ? threads : kMax);
}

void APIServer::run(int port) {
    // A shutdown requested before we ever bind must not be overtaken by the
    // bind. stop() can run during startup - the signal supervisor is alive
    // before the server is - and Crow's app.stop() is a no-op until run() has
    // assigned its server, so without this check the process would go on to
    // serve with an already-drained handler pool: 503 for every request, for
    // the life of a process that no longer answers SIGTERM.
    if (stop_requested_.load(std::memory_order_acquire)) {
        CROW_LOG_INFO << "shutdown was requested during startup; not starting the server";
        return;
    }

    if (port > 0) {
        configManager->setHttpPort(port);
    }

    const auto& https = configManager->getHttpsConfig();
    const std::string bind_host = configManager->getHttpHost();
    // Crow installs its own asio signal_set for SIGINT/SIGTERM by default,
    // and asio's signal_set REPLACES the sigaction main() installed. So on
    // SIGTERM crow stopped its own io_services, run() returned, and main
    // walked out through exit() - while flapi's handler never ran, the
    // handler pool was never drained, and ~APIServer joined a worker during
    // STATIC DESTRUCTION. That worker was still inside a query and reached
    // QueryExecutor's function-local statics after they had been destroyed:
    //
    //   #0 flapi::unregisterActiveExecutor(std::thread::id)
    //   #1 flapi::QueryExecutor::execute(...)
    //   #8 flapi::HandlerPool::run()
    //   -- main thread: exit() -> ~APIServer -> ~HandlerPool -> join()
    //
    // i.e. SIGTERM during any in-flight query segfaulted. Measured on a plain
    // `kill -TERM` with one slow request running.
    //
    // flapi handles these signals itself, so crow must not: shutdown is
    // ordered (pool drained, then io_services stopped) and happens while the
    // process is still alive.
    app.signal_clear();

    // Announce the server only once it is actually listening. Crow runs the
    // tick function on its io loop, which starts after the acceptor is bound,
    // and by then app.port() is the bound port. main used to log "server
    // started on port N" right after launching this thread - before the bind -
    // so an EADDRINUSE printed "started" followed by the error, and the MCP
    // "ready at" line was printed from a constructor with a hard-coded
    // localhost:8080 whatever -p said.
    auto announced = std::make_shared<std::atomic<bool>>(false);
    {
        const std::string scheme = https.enabled ? "https" : "http";
        const std::string mcp_path = configManager->getMCPConfig().path;
        app.tick(std::chrono::milliseconds(50), [this, announced, scheme, bind_host, mcp_path]() {
            if (announced->exchange(true)) {
                return;
            }
            // A stop() within the first tick closes the acceptor before this
            // runs, and app.port() then throws on Crow's io thread, which
            // terminated the process (an Embedder stopped right after it
            // started took its host down). Nothing to announce then.
            unsigned short port = 0;
            try {
                port = app.port();
            } catch (const std::exception&) {
                return;
            }
            const std::string base = scheme + "://" + bind_host + ":" + std::to_string(port);
            CROW_LOG_INFO << "flAPI server listening on " << base
                          << " (REST API; MCP at " << base << mcp_path
                          << (mcp_path == mcp::constants::MCP_LEGACY_PATH ? std::string()
                                                                          : " and " + base + mcp::constants::MCP_LEGACY_PATH)
                          << ")";
        });
    }

    // Test-only seam (#143). Holds the process at a NAMED startup point, so a
    // test can signal it there instead of guessing.
    //
    // It sits exactly here on purpose: past the stop_requested_ check above and
    // before the bind. That is the window three consecutive reviews kept losing
    // a signal in - flapi's handler is installed, but crow has no server yet,
    // so app.stop() is still a no-op. The test that covered it swept six delays
    // from 0 to 350ms hoping to land inside a window about a millisecond wide,
    // and therefore did not reliably go red against any of the three defects it
    // was meant to catch. Pausing here makes "the signal arrived while crow was
    // not yet stoppable" a fact rather than a coincidence.
    //
    // Capped, and logged at WARNING: this must be impossible to leave switched
    // on in production without it being obvious in the log, and a mistyped
    // value must not be able to hold a container closed.
    if (const char* pause_ms = std::getenv("FLAPI_TEST_PAUSE_BEFORE_BIND")) {
        long requested = 0;
        try {
            requested = std::stol(pause_ms);
        } catch (const std::exception&) {
            requested = 0;
        }
        constexpr long kMaxPauseMs = 10000;
        if (requested > 0) {
            const long capped = std::min(requested, kMaxPauseMs);
            CROW_LOG_WARNING << "FLAPI_TEST_PAUSE_BEFORE_BIND is set: holding for "
                             << capped << "ms before binding. This is a TEST seam "
                                          "and must not be set in production.";
            // The marker a test waits for. Emitted AFTER the sleep starts being
            // committed to but BEFORE it elapses, so observing it proves the
            // process is inside the window rather than approaching it.
            CROW_LOG_WARNING << "startup paused before bind";
            std::this_thread::sleep_for(std::chrono::milliseconds(capped));
            CROW_LOG_WARNING << "startup pause elapsed; binding now";
        }
    }

    // run_async + wait_for_server_start, NOT run().
    //
    // The flag check at the top of this function is necessary but not
    // sufficient: signal_clear(), the bind and Crow's own setup all happen
    // after it and before Crow publishes `server_`, and app.stop() is a
    // no-op until it does. A SIGTERM inside that window therefore drained the
    // handler pool, stopped nothing, and left a process that served 503 for
    // the rest of its life and needed SIGKILL - three consecutive reviews
    // found this sequence still losable.
    //
    // Waiting until Crow is actually stoppable and re-checking closes it: by
    // then either stop() has already run (and we stop immediately) or it has
    // not, and any later stop() finds a server to stop.
    std::future<void> serving;
    if (https.enabled) {
        CROW_LOG_INFO << "HTTPS enabled: serving TLS on " << bind_host << ":" << configManager->getHttpPort();
        CROW_LOG_DEBUG << "  cert: " << https.ssl_cert_file;
        CROW_LOG_DEBUG << "  key:  " << https.ssl_key_file;
        serving = app.bindaddr(bind_host)
           .port(configManager->getHttpPort())
           .server_name("flAPI")
           .concurrency(serverThreadCount(UsableCpus()))
           .use_compression(crow::compression::GZIP)
           // Crow 1.3 sets TCP_NODELAY on every accepted socket (all platforms). Without it every
           // keep-alive response after the first waited ~40 ms for Nagle + delayed ACK.
           .tcp_nodelay(true)
           // Crow writes a body above stream_threshold (default 1 MiB) synchronously on the io
           // thread in 16 KiB pieces and then never reads the connection again: the next
           // keep-alive request on it is reset. Every body takes the async write instead.
           .stream_threshold(std::numeric_limits<std::size_t>::max())
           // Refused with 413 while it is read: nothing buffers a body over the limit (Crow
           // overlay, ports/crow/request-body-limit.patch).
           .max_request_body_size(maxRequestBodyBytes)
           .ssl_file(https.ssl_cert_file, https.ssl_key_file)
           .run_async();
    } else {
        CROW_LOG_INFO << "Server starting on " << bind_host << ":" << configManager->getHttpPort() << "...";
        serving = app.bindaddr(bind_host)
           .port(configManager->getHttpPort())
           .server_name("flAPI")
           .concurrency(serverThreadCount(UsableCpus()))
           .use_compression(crow::compression::GZIP)
           // Crow 1.3 sets TCP_NODELAY on every accepted socket (all platforms). Without it every
           // keep-alive response after the first waited ~40 ms for Nagle + delayed ACK.
           .tcp_nodelay(true)
           // Crow writes a body above stream_threshold (default 1 MiB) synchronously on the io
           // thread in 16 KiB pieces and then never reads the connection again: the next
           // keep-alive request on it is reset. Every body takes the async write instead.
           .stream_threshold(std::numeric_limits<std::size_t>::max())
           // Refused with 413 while it is read: nothing buffers a body over the limit (Crow
           // overlay, ports/crow/request-body-limit.patch).
           .max_request_body_size(maxRequestBodyBytes)
           .run_async();
    }

    // No waiter thread, and no unbounded wait.
    //
    // Two things can happen while crow starts, and both were mishandled:
    //
    //  - it FAILS. Crow constructs its Server - which binds in its member
    //    initialiser list - and only then publishes it, so EADDRINUSE throws
    //    before wait_for_server_start() can ever return. Waiting on that
    //    blocked forever on a condition variable nothing would signal;
    //    app.stop() is a no-op with no server, so not even SIGTERM recovered.
    //
    //  - a STOP is requested first. app.stop() before crow publishes its
    //    server does nothing, so the process went on to serve with an already
    //    drained handler pool: 503 for every request, for the life of a
    //    process that no longer answered SIGTERM.
    //
    // Watching wait_for_server_start() on a helper thread answered both and
    // introduced a third: on the failure path that helper can never be woken
    // (notify_server_start() is private to crow), so it was detached and left
    // blocked on a condition variable that ~Crow then destroyed.
    //
    // Polling the future answers both with no extra thread. Re-issuing
    // app.stop() each tick is harmless before crow publishes its server and
    // effective from the moment it does, so a stop requested at any point
    // during startup takes effect without anyone having to detect WHEN crow
    // became stoppable.
    //
    // Under stop_mutex_, never bare (#249). stop() sets stop_requested_ BEFORE it drains and
    // calls app.stop() itself, so a bare call here ran Crow's Server::stop() on two threads at
    // once - it is not thread-safe: both saw the acceptor open and closed the same socket, and a
    // SIGTERM with an MCP task in flight died with SIGSEGV. try_lock: while stop() holds the
    // mutex it will issue app.stop() itself, and the next tick retries.
    while (serving.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lock(stop_mutex_, std::try_to_lock);
            if (lock.owns_lock()) {
                app.stop();
            }
        }
    }

    // .get(), not .wait(): a startup failure is an exception, and discarding
    // it would turn "port already in use" into a silent, serverless process
    // that answers nothing and cannot be stopped. main catches it, logs, and
    // shuts down cleanly.
    serving.get();

    // Crow 1.3 no longer throws when the bind fails: it logs "Failed to bind" and returns from
    // run() normally. A server that never got to serve and was not asked to stop did not start,
    // and main must exit non-zero (a supervisor cannot tell an exit 0 from a clean shutdown).
    if (!announced->load() && !stop_requested_.load(std::memory_order_acquire)) {
        throw std::runtime_error("the HTTP listener did not start (see the error above, e.g. the port is in use)");
    }
}

void APIServer::warmEndpoint(const EndpointConfig& endpoint)
{
    // The heartbeat's warm-up: the ONLY non-HTTP entry into the serving path,
    // and deliberately not an HTTP one.
    //
    // Its predecessor, requestForEndpoint(), synthesised a bare crow::request
    // and handed it to app.handle_full() - i.e. it entered the router as if it
    // had come off a socket. A default-constructed crow::request has
    // `io_service == nullptr` and `middleware_context == nullptr`, and that
    // cost the same null dereference twice in one release:
    //
    //   1. The #120 handler offload posted its completion to `*req.io_service`
    //      and read `app.get_context<RequestContextMiddleware>(req)`. Both
    //      dereferenced null on every heartbeat tick, and the offload is ON by
    //      default - so every deployment with a heartbeat-enabled endpoint was
    //      hitting it.
    //   2. The fix guarded the offload and routed such requests INLINE to
    //      handleDynamicRequest() - which builds its auth params from
    //      `app.get_context<AuthMiddleware>(req)`, four hundred lines from the
    //      guard. The crash moved rather than went:
    //
    //        #0 flapi::APIServer::handleDynamicRequest(...)
    //        #4 flapi::APIServer::requestForEndpoint(...)
    //        #5 flapi::HeartbeatWorker::performHeartbeat(...)
    //
    // Both were then guarded on `req.middleware_context != nullptr`, which is
    // the wrong shape: the router was being defended from a caller with no
    // business being there, and every future line that reasonably assumes "a
    // request here came off a socket" was another latent instance (#141).
    //
    // So the heartbeat now calls the handler directly. Nothing synthetic
    // reaches the router, both guards are gone, and
    // scripts/check_no_synthetic_router_entry.sh fails the build if a
    // handle_full() call reappears anywhere in src/.
    //
    // RequestHandler::handleRequest takes its auth context as an EXPLICIT
    // argument and reads only req.method, req.url, req.url_params, req.body and
    // req.get_header_value() - never middleware_context, never io_service. A
    // synthesised request is therefore safe here, and only here, which is why
    // it is a function-local that nothing else can get hold of.
    crow::request req;

    // GET unconditionally, even for a POST/PUT/DELETE endpoint. Warming must
    // not mutate anything; the point is to pay the connection, extension,
    // template-render and query-plan costs once so the first real caller does
    // not. (This matches what requestForEndpoint() did, which forced Get too.)
    req.method = crow::HTTPMethod::Get;
    // Read by createNextUrl() and isCacheDetailsRequest(). The route template
    // is the honest value here - there is no filled path.
    req.url = endpoint.urlPath;

    // `heartbeat.params` was parsed from day one (config_manager.cpp,
    // parseEndpointHeartbeat) and never read: requestForEndpoint() was only
    // ever called with its defaulted empty map, so a documented knob silently
    // did nothing. They are passed as pathParams because that is the slot
    // combineParameters() folds into the template context as `params.*` - the
    // same place a path or query parameter lands.
    std::map<std::string, std::string> params(endpoint.heartbeat.params.begin(),
                                              endpoint.heartbeat.params.end());

    // No auth params. A warm-up has no authenticated principal by
    // construction, so the empty auth context is the CORRECT one, not merely
    // the available one - the same conclusion the deleted guard had reached.
    crow::response res;
    RestPrincipal rest_principal;
    const RestCall rest_call{"GET", endpoint.urlPath, endpoint.urlPath, req, rest_principal, params, &endpoint, true};
    if (authorizeRestCall_) {
        std::optional<RestCallRefusal> refusal;
        try {
            refusal = authorizeRestCall_(rest_call);
        } catch (const std::exception& e) {
            CROW_LOG_ERROR << "REST authorizer threw during heartbeat warm-up of " << endpoint.urlPath << ": " << e.what();
            return;
        } catch (...) {
            CROW_LOG_ERROR << "REST authorizer threw a non-standard exception during heartbeat warm-up of " << endpoint.urlPath;
            return;
        }
        if (refusal) {
            CROW_LOG_DEBUG << "heartbeat warm-up of " << endpoint.urlPath << " refused by host authorizer";
            return;
        }
    }
    const auto rest_started = std::chrono::steady_clock::now();
    struct HeartbeatFinishedGuard {
        const RestCallFinished& cb;
        const RestCall& call;
        const crow::response& res;
        std::chrono::steady_clock::time_point started;
        ~HeartbeatFinishedGuard() {
            if (!cb) {
                return;
            }
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count();
            const std::int64_t duration_ms = elapsed >= 0 ? elapsed : 0;
            try {
                cb(call, res.code, 0, duration_ms);
            } catch (const std::exception& e) {
                CROW_LOG_ERROR << "rest_call_finished callback threw during heartbeat: " << e.what();
            } catch (...) {
                CROW_LOG_ERROR << "rest_call_finished callback threw a non-standard exception during heartbeat";
            }
        }
    } finished_guard{restCallFinished_, rest_call, res, rest_started};
    requestHandler.handleRequest(req, res, endpoint, params);

    // Nothing consumes the response, so a failure would otherwise be silent.
    // No telemetry is emitted either: a warm-up is not a request anybody made,
    // and counting it as rest_endpoint_served would inflate the endpoint's
    // traffic with a tick of the worker interval.
    if (res.code >= 400) {
        CROW_LOG_WARNING << "heartbeat warm-up of " << endpoint.urlPath
                         << " returned " << res.code;
    }
}

void APIServer::stop() {
    // Reachable from the signal supervisor and from main. Serialised so the
    // two cannot interleave, and so the second caller does not return while
    // the first is still draining.
    std::lock_guard<std::mutex> lock(stop_mutex_);

    // Recorded BEFORE anything else, and never cleared: run() checks it and
    // refuses to start.
    //
    // A latch that returned early here was worse than useless. Crow's
    // app.stop() is a no-op until run() has assigned its server, so a SIGTERM
    // arriving in the startup window drained the pool, set the latch, and did
    // NOT stop anything - and then run() went on to serve with a shut-down
    // handler pool, so every request got 503 forever while a second SIGTERM
    // returned at the latch. The supervisor loop added for exactly this case
    // could not help.
    stop_requested_.store(true, std::memory_order_release);

    if (!drained_) {
        drained_ = true;
        // Interrupt running cache refreshes FIRST. The heartbeat join below, the
        // handler-pool drain (a config-service refresh) and main's warm-up join all
        // wait for them, and a warm-up populate query held SIGTERM for ~80 s.
        if (dbManager) {
            if (auto cache_manager = dbManager->getCacheManager()) {
                cache_manager->interruptRefreshesForShutdown();
            }
        }
        heartbeatWorker->stop();
        if (mcpRouteHandlers) {
            mcpRouteHandlers->shutdown();
        }
        app.get_middleware<AuthMiddleware>().stop();

    // Before app.stop(), not after. The pool's shutdown drains rather than
    // drops, and that promise is only worth anything while the io_services
    // those jobs post their completions into are still alive - after
    // app.stop() no posted completion can run, so a "drained" job would
    // finish its query and then have nowhere to deliver the response.
    //
    // submit() already refuses while stopping, so a request arriving during
    // shutdown gets 503 rather than being queued into a closing server.
        if (handlerPool) {
            handlerPool->shutdown();
        }
    }

    // Issued on EVERY call, not just the first: the first may have run before
    // Crow had a server to stop.
    app.stop();
}

std::shared_ptr<CacheManager> APIServer::getCacheManager() const {
    return dbManager->getCacheManager();
}

std::shared_ptr<DatabaseManager> APIServer::getDatabaseManager() const {
    return dbManager;
}

} // namespace flapi
