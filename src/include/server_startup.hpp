#pragma once

#include <memory>

namespace flapi {

class ConfigManager;
class DatabaseManager;

// Startup steps shared by the `flapi` server and flapi::Embedder.

/// Gives native endpoint caches a database file: without a `duckdb.db_path` it becomes
/// `flapi_cache.db` in the current directory. Nothing changes when `db_path` is set (`:memory:`
/// included), without a cached endpoint, or with DuckLake. Before the database is opened, and only
/// where the caches are used: not to validate or pack a configuration, nor in a host's DuckDB.
void ChooseNativeCacheDatabase(ConfigManager& config_manager);

/// Reads cloud storage credentials (S3, GCS, Azure) from the environment.
void LoadCloudCredentialsFromEnvironment();

/// After DatabaseManager is initialised and before the external access policy:
/// registers embed://, configures the cloud credentials the configuration
/// references, and checks that the configuration and template storage is
/// reachable (warnings only). `configure_cloud_credentials` false creates no
/// secret from the environment's credentials (flapi::Embedder).
void PrepareDatabaseForServing(const std::shared_ptr<ConfigManager>& config_manager, DatabaseManager& db_manager,
                               bool configure_cloud_credentials = true);

}  // namespace flapi
