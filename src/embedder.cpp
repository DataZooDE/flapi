#include "embedder.hpp"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "api_server.hpp"
#include "config_manager.hpp"
#include "database_manager.hpp"
#include "flapi_telemetry.hpp"
#include "flapi_tracing.hpp"
#include "server_startup.hpp"
#include "vfs_adapter.hpp"

namespace flapi {

namespace {

// flAPI's process-wide state (logging, tracing, credentials, the VFS database,
// the connection pool generation) has room for one Embedder.
std::atomic<bool> g_embedder_live{false};

std::string McpOnlyProblem() {
    return "this host serves MCP only (Embedder::Options::mcp_only); remove its url-path and method";
}

// Whether serve() is running. Shared with serve(), which may still be returning
// while the Embedder is destroyed.
struct ServeState {
    std::mutex mutex;
    std::condition_variable done;
    bool serving = false;
};

}  // namespace

struct Embedder::Impl {
    // Declared first, destroyed last: spans are flushed after the server is gone.
    TracingGuard tracing_guard;
    std::shared_ptr<ConfigManager> config_manager;
    std::shared_ptr<DatabaseManager> db_manager;
    std::shared_ptr<APIServer> server;
    std::shared_ptr<JobEngine> job_engine;
    std::atomic<bool> serve_called{false};
    std::shared_ptr<ServeState> serve_state = std::make_shared<ServeState>();
    /// Options::mcp_only as an admission check: applied at build and on every reload.
    ConfigManager::EndpointAdmissionCheck admission;

    void build(duckdb::DuckDB& db, const Options& options);
};

void Embedder::Impl::build(duckdb::DuckDB& db, const Options& options) {
    GlobalTelemetry().setEnabled(false);

    auto config = std::make_shared<ConfigManager>(std::filesystem::path(options.config_file));
    for (const auto& key : options.endpoint_extension_keys) {
        config->registerEndpointExtensionKey(key);
    }
    if (!options.host_ducklake_alias.empty()) {
        config->setHostDuckLakeAlias(options.host_ducklake_alias);
    }
    try {
        config->loadConfig();
    } catch (const std::exception& e) {
        throw std::runtime_error("Error while loading configuration, Details: " + std::string(e.what()));
    }
    if (options.mcp_only) {
        admission = [](const EndpointConfig& endpoint) {
            return endpoint.isRESTEndpoint() ? "REST endpoint " + endpoint.urlPath + ": " + McpOnlyProblem()
                                             : std::string();
        };
        const auto endpoints = config->getEndpoints();
        for (const auto& endpoint : *endpoints) {
            if (const auto problem = admission(endpoint); !problem.empty()) {
                throw std::runtime_error("Error while loading configuration, Details: " + problem + " (in " +
                                         endpoint.config_file_path + ")");
            }
        }
    }
    if (options.port > 0) {
        config->setHttpPort(options.port);
    }
    if (!options.host.empty()) {
        config->setHttpHost(options.host);
    }
    Tracing().configure(config->getTracingConfig());
    if (options.load_cloud_credentials) {
        LoadCloudCredentialsFromEnvironment();
    }

    // The same database startup as the `flapi` server, on the host's instance.
    auto database = std::make_shared<DatabaseManager>();
    if (options.internal_sql_scope_hook) {
        database->setInternalSqlScopeHook(options.internal_sql_scope_hook);
    }
    try {
        database->initializeDBManagerFromHostDatabase(config, db);
    } catch (const std::exception& e) {
        throw std::runtime_error("Error creating database, Details: " + std::string(e.what()));
    }
    if (auto cache_manager = database->getCacheManager()) {
        // Install BEFORE APIServer starts HeartbeatWorker (addendum #1050).
        if (options.host_catalog_write_mutex) {
            cache_manager->setCatalogWriteMutex(options.host_catalog_write_mutex);
        }
        if (options.cache_refresh_hook) {
            cache_manager->setRefreshHook(options.cache_refresh_hook);
        }
    }
    try {
        PrepareDatabaseForServing(config, *database, options.load_cloud_credentials);
        try {
            database->applyExternalAccessPolicy(options.harden_host_database);
        } catch (const std::exception& e) {
            // e.what() starts with "external access policy:"; a statement in it may carry a signed URL.
            throw std::runtime_error("duckdb-hardening: " + RedactUrlsInText(e.what()));
        }
        try {
            APIServer::HostOptions host;
            host.routes = options.register_routes;
            host.authorize_mcp_call = options.authorize_mcp_call;
            host.mcp_call_finished = options.mcp_call_finished;
            host.mcp_auth_failed = options.mcp_auth_failed;
            host.host_authorizes_mcp_calls = options.host_authorizes_mcp_calls;
            host.mcp_list_filter = options.mcp_list_filter;
            host.service_routes = options.service_routes;
            host.persist_mcp_tasks = options.persist_mcp_tasks;
            host.max_request_body_bytes = options.max_request_body_bytes;
            host.cors_allow_origins = options.cors_allow_origins;
            host.public_tool_error = options.public_tool_error;
            host.mcp_task_hooks = options.mcp_task_hooks;
            host.mcp_ui_apps = options.mcp_ui_apps;
            host.mcp_ui_resource_provider = options.mcp_ui_resource_provider;
            host.mcp_tool_ui_uri = options.mcp_tool_ui_uri;
            host.authorize_rest_call = options.authorize_rest_call;
            host.rest_call_finished = options.rest_call_finished;
            host.host_authorizes_rest_calls = options.host_authorizes_rest_calls;
            // cache_refresh_hook was already installed on CacheManager above (before APIServer ctor).
            server = std::make_shared<APIServer>(config, database, false, "", std::move(host));
        } catch (const std::exception& e) {
            throw std::runtime_error("Error while setting up the server, Details: " + std::string(e.what()));
        }
        // Build JobEngine inside the rollback guard so invalid initial_jobs or
        // runner registration errors cleanly detach catalogs via database->reset().
        job_engine = std::make_shared<JobEngine>(
            options.job_engine_options,
            options.job_store_sql_exec,
            config,
            database,
            database->getCacheManager(),
            options.sql_transform_executor,
            options.job_pre_attempt_guard);
        for (const auto& [type, runner] : options.job_runners) {
            job_engine->registerRunner(type, runner);
        }
        for (const auto& job_cfg : options.initial_jobs) {
            job_engine->upsertJob(job_cfg);
        }
        if (auto cache_manager = database->getCacheManager()) {
            std::weak_ptr<JobEngine> weak_engine = job_engine;
            cache_manager->setRefreshCompletedCallback(
                [weak_engine](const std::string& catalog,
                              const std::string& schema,
                              const std::string& table,
                              bool /*full*/,
                              std::optional<std::int64_t> /*rows_affected*/,
                              const std::string& chain_id,
                              int chain_depth) {
                    if (auto je = weak_engine.lock()) {
                        je->notifyDataEvent(catalog + "." + schema + "." + table,
                                            "cache_refreshed",
                                            chain_id,
                                            chain_depth + 1);
                    }
                });
        }
    } catch (...) {
        // The host keeps its instance: take back what flAPI attached to it. reset()
        // also drops the CacheManager, whose back-reference keeps the manager alive.
        if (auto cache_manager = database->getCacheManager()) {
            cache_manager->setRefreshCompletedCallback(nullptr);
        }
        if (job_engine) {
            job_engine->stop();
            job_engine.reset();
        }
        server.reset();
        database->reset();
        throw;
    }
    config_manager = config;
    db_manager = database;
}

Embedder::Embedder(duckdb::DuckDB& db, Options options) {
    if (options.host_authorizes_mcp_calls && !options.authorize_mcp_call) {
        // Skipping flAPI's role checks with no host to ask would leave MCP calls
        // with no authorization at all.
        throw std::invalid_argument(
            "flapi::Embedder::Options::host_authorizes_mcp_calls is set but authorize_mcp_call is empty: "
            "set an authorizer, or leave host_authorizes_mcp_calls false to keep flAPI's role checks");
    }
    if (options.host_authorizes_rest_calls && !options.authorize_rest_call) {
        throw std::invalid_argument(
            "flapi::Embedder::Options::host_authorizes_rest_calls is set but authorize_rest_call is empty: "
            "set an authorizer, or leave host_authorizes_rest_calls false to keep flAPI's role checks");
    }
    bool expected = false;
    if (!g_embedder_live.compare_exchange_strong(expected, true)) {
        throw std::logic_error(
            "only one flapi::Embedder can exist in a process at a time; destroy the first one before creating "
            "another");
    }
    try {
        impl_ = std::make_unique<Impl>();
        impl_->build(db, options);
    } catch (...) {
        impl_.reset();
        g_embedder_live.store(false);
        throw;
    }
}

Embedder::~Embedder() {
    // Strict teardown order:
    // 1. Close job admission immediately
    // 2. Stop HTTP/MCP server
    // 3. Unhook cache refresh completed callback
    // 4. Cancel & join job workers
    // 5. Detach catalogs via db_manager->reset()
    if (impl_->job_engine) {
        impl_->job_engine->closeAdmission();
    }
    stop();
    {
        auto state = impl_->serve_state;
        std::unique_lock<std::mutex> lock(state->mutex);
        state->done.wait(lock, [&] { return !state->serving; });
    }
    if (auto cache_manager = impl_->db_manager ? impl_->db_manager->getCacheManager() : nullptr) {
        cache_manager->setRefreshCompletedCallback(nullptr);
    }
    bool all_joined = true;
    if (impl_->job_engine) {
        all_joined = impl_->job_engine->stop();
        impl_->job_engine.reset();
    }
    impl_->server.reset();
    // Safe overrun guard: ONLY call db_manager->reset() when every job worker
    // thread joined cleanly; otherwise a hung custom runner could still touch
    // the shared DuckDB instance.
    if (all_joined) {
        impl_->db_manager->reset();
        impl_.reset();
        g_embedder_live.store(false);
    } else {
        // Keep g_embedder_live set while detached job worker(s) may still touch
        // the shared DuckDB instance / process-wide flAPI state.
        CROW_LOG_ERROR << "Embedder: JobEngine worker(s) overran shutdown_timeout; skipping db_manager->reset()";
        impl_.reset();
    }
}

void Embedder::serve() {
    if (impl_->serve_called.exchange(true)) {
        throw std::logic_error("flapi::Embedder::serve() was already called; an Embedder serves once");
    }
    // Local references: once `serving` is false again, the Embedder may be gone.
    auto state = impl_->serve_state;
    auto server = impl_->server;
    auto config = impl_->config_manager;
    auto database = impl_->db_manager;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->serving = true;
    }

    std::thread warmup;
    if (auto cache_manager = database->getCacheManager()) {
        warmup = cache_manager->warmUpCachesAsync(config);
    }
    if (auto je = impl_->job_engine) {
        je->start();
    }
    std::string failure;
    try {
        server->run(config->getHttpPort());
    } catch (const std::exception& e) {
        failure = e.what();
    }
    // Drains the handler pool and interrupts cache refreshes, so the warm-up ends.
    if (auto je = impl_->job_engine) {
        je->closeAdmission();
    }
    server->stop();
    if (warmup.joinable()) {
        warmup.join();
    }
    if (auto cache_manager = database->getCacheManager()) {
        cache_manager->setRefreshCompletedCallback(nullptr);
    }
    if (auto je = impl_->job_engine) {
        je->stop();
    }
    server.reset();
    config.reset();
    database.reset();
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->serving = false;
        state->done.notify_all();
    }
    if (!failure.empty()) {
        throw std::runtime_error("the server could not start: " + failure);
    }
}

void Embedder::stop() {
    if (impl_->job_engine) {
        impl_->job_engine->closeAdmission();
    }
    impl_->server->stop();
}

EndpointsReloadResult Embedder::reloadEndpoints() {
    return impl_->config_manager->reloadEndpoints(impl_->admission);
}

std::string Embedder::generateOpenAPIDoc(bool describe_sql) const {
    return impl_->server->generateOpenAPIDocYaml(describe_sql);
}

std::vector<CacheTableStatus> Embedder::listCacheTablesStatus() const {
    if (auto cache_manager = impl_->db_manager ? impl_->db_manager->getCacheManager() : nullptr) {
        return cache_manager->listCacheTablesStatus(impl_->config_manager);
    }
    return {};
}

CacheRefreshTriggerResult Embedder::triggerCacheRefresh(const std::string& schema,
                                                         const std::string& table,
                                                         bool full) {
    if (auto cache_manager = impl_->db_manager ? impl_->db_manager->getCacheManager() : nullptr) {
        CacheRefreshRequest req;
        req.full = full;
        return cache_manager->triggerCacheRefresh(impl_->config_manager, schema, table, req);
    }
    CacheRefreshTriggerResult res;
    res.schema = schema;
    res.table = table;
    res.full = full;
    res.status = "error";
    res.message = "cache manager is not initialized";
    return res;
}

CacheManager::CompactionResult Embedder::triggerCompaction(const std::string& schema,
                                                           const std::string& table) {
    if (auto cache_manager = impl_->db_manager ? impl_->db_manager->getCacheManager() : nullptr) {
        return cache_manager->triggerCompaction(impl_->config_manager, schema, table);
    }
    CacheManager::CompactionResult res;
    res.status = "error";
    res.message = "cache manager is not initialized";
    return res;
}

CacheManager::GarbageCollectionResult Embedder::triggerGc(const std::string& schema,
                                                          const std::string& table) {
    if (auto cache_manager = impl_->db_manager ? impl_->db_manager->getCacheManager() : nullptr) {
        return cache_manager->triggerGc(impl_->config_manager, schema, table);
    }
    CacheManager::GarbageCollectionResult res;
    res.status = "error";
    res.message = "cache manager is not initialized";
    return res;
}

std::shared_ptr<JobEngine> Embedder::jobEngine() const {
    return impl_->job_engine;
}

}  // namespace flapi
