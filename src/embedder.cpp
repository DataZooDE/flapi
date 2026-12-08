#include "embedder.hpp"

#include <filesystem>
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

struct Embedder::Impl {
    // Declared first, destroyed last: spans are flushed after the server is gone.
    TracingGuard tracing_guard;
    std::shared_ptr<ConfigManager> config_manager;
    std::shared_ptr<DatabaseManager> db_manager;
    std::shared_ptr<APIServer> server;
};

Embedder::Embedder(duckdb::DuckDB& db, Options options) : impl_(std::make_unique<Impl>()) {
    // The host owns telemetry consent.
    GlobalTelemetry().setEnabled(false);

    auto config_manager = std::make_shared<ConfigManager>(std::filesystem::path(options.config_file));
    try {
        config_manager->loadConfig();
    } catch (const std::exception& e) {
        throw std::runtime_error("Error while loading configuration, Details: " + std::string(e.what()));
    }
    if (options.port > 0) {
        config_manager->setHttpPort(options.port);
    }
    if (!options.host.empty()) {
        config_manager->setHttpHost(options.host);
    }
    Tracing().configure(config_manager->getTracingConfig());
    LoadCloudCredentialsFromEnvironment();

    // The same database startup as the `flapi` server, on the host's instance.
    auto db_manager = std::make_shared<DatabaseManager>();
    try {
        db_manager->initializeDBManagerFromHostDatabase(config_manager, db);
    } catch (const std::exception& e) {
        throw std::runtime_error("Error creating database, Details: " + std::string(e.what()));
    }
    PrepareDatabaseForServing(config_manager, *db_manager);
    try {
        db_manager->applyExternalAccessPolicy();
    } catch (const std::exception& e) {
        db_manager->shutdown();
        // e.what() starts with "external access policy:"; a statement in it may carry a signed URL.
        throw std::runtime_error("duckdb-hardening: " + RedactUrlsInText(e.what()));
    }

    impl_->config_manager = config_manager;
    impl_->db_manager = db_manager;
    impl_->server = std::make_shared<APIServer>(config_manager, db_manager);
}

Embedder::~Embedder() {
    stop();
    // Release flAPI's share of the instance: DETACH what flAPI attached. The host's
    // database stays open.
    impl_->server.reset();
    impl_->db_manager->shutdown();
}

void Embedder::serve() {
    std::thread warmup;
    if (auto cache_manager = impl_->db_manager->getCacheManager()) {
        warmup = cache_manager->warmUpCachesAsync(impl_->config_manager);
    }
    std::string failure;
    try {
        impl_->server->run(impl_->config_manager->getHttpPort());
    } catch (const std::exception& e) {
        failure = e.what();
    }
    // Drains the handler pool and interrupts cache refreshes, so the warm-up ends.
    impl_->server->stop();
    if (warmup.joinable()) {
        warmup.join();
    }
    if (!failure.empty()) {
        throw std::runtime_error("the server could not start: " + failure);
    }
}

void Embedder::stop() {
    impl_->server->stop();
}

}  // namespace flapi
