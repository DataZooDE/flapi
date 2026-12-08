#pragma once

#include <memory>
#include <string>
#include <vector>

namespace duckdb {
class DuckDB;
}

namespace flapi {

/// Runs flAPI's REST and MCP server inside a host process, on a DuckDB
/// instance the host opened and owns.
///
///     duckdb::DuckDB db(nullptr);
///     flapi::Embedder flapi(db, {.config_file = "flapi.yaml", .port = 8080});
///     flapi.serve();          // blocks until flapi.stop() (from another thread)
///
/// flAPI shares the host's DatabaseInstance: the endpoints' SQL sees the host's
/// tables, secrets and extensions. flAPI never opens a database of its own, so
/// `duckdb.db_path` and the `duckdb` settings in flapi.yaml do not apply (a
/// warning names them); it never changes the instance's TimeZone or extension
/// directory, and does not CHECKPOINT it on shutdown. Everything else in the
/// configuration does apply - connection `init` SQL, default extensions,
/// DuckLake, duckdb-hardening - and runs on the host's instance.
///
/// flAPI's telemetry is off in an embedded server: the host owns that consent.
///
/// One Embedder per process: logging, tracing, credentials and the file
/// providers flAPI reads its configuration through are process-wide.
class Embedder {
public:
    struct Options {
        /// Path to flapi.yaml.
        std::string config_file;
        /// > 0 overrides the configuration's http-port.
        int port = 0;
        /// Non-empty overrides the configuration's bind host.
        std::string host;
        /// Top-level endpoint-file keys the host reads from the same files;
        /// flAPI ignores them (ConfigManager::registerEndpointExtensionKey),
        /// registered before the configuration is loaded.
        std::vector<std::string> endpoint_extension_keys;
        /// Let duckdb-hardening lock the host's instance when it resolves to
        /// restricted. Off: flAPI leaves the instance's settings to the host.
        bool harden_host_database = false;
    };

    /// Loads the configuration and prepares flAPI on `db`: connection inits,
    /// DuckLake, credentials, the HTTP routes. Nothing listens yet.
    /// Throws std::runtime_error naming what failed.
    Embedder(duckdb::DuckDB& db, Options options);

    /// stop(), then releases flAPI's hold on the instance. The host's database
    /// stays open.
    ~Embedder();

    Embedder(const Embedder&) = delete;
    Embedder& operator=(const Embedder&) = delete;

    /// Serves HTTP until stop(). Throws std::runtime_error when the server
    /// cannot start (the port is in use, the host does not resolve).
    void serve();

    /// Stops serving: in-flight requests finish, then serve() returns.
    /// Thread-safe and idempotent; may be called before serve().
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace flapi
