#include "server_startup.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>

#include <crow/logging.h>

#include "credential_manager.hpp"
#include "database_manager.hpp"
#include "duckdb_embed_fs.hpp"
#include "vfs_adapter.hpp"
#include "vfs_health_checker.hpp"

namespace flapi {

void ChooseNativeCacheDatabase(ConfigManager& config_manager) {
    if (!config_manager.getDuckDBConfig().db_path.empty() || config_manager.usesDuckLake()) {
        return;
    }
    const auto path = (std::filesystem::current_path() / kDefaultCacheDatabase).string();
    if (!config_manager.hasNativeCaches()) {
        config_manager.setNextStartCacheDatabase(path);
        return;
    }
    config_manager.setDuckDBPath(path);
    CROW_LOG_INFO << "Endpoint caches are kept in " << path
                  << " (set `duckdb.db_path` to another file, or to ':memory:' to rebuild them on every start)";
}

void LoadCloudCredentialsFromEnvironment() {
    CROW_LOG_INFO << "Initializing cloud storage credentials...";
    auto& cred_manager = flapi::getGlobalCredentialManager();
    cred_manager.loadFromEnvironment();
    cred_manager.logCredentialStatus();
}

void PrepareDatabaseForServing(const std::shared_ptr<ConfigManager>& config_manager, DatabaseManager& db_manager,
                               bool configure_cloud_credentials) {
    // If a bundle was detected at startup, register the embed:// FS
    // on the DuckDB instance so `read_csv('embed://...')` and similar
    // calls inside SQL templates can resolve to the in-memory archive.
    const std::string embed_base =
        (config_manager->getBasePath().empty() || flapi::PathSchemeUtils::IsRemotePath(config_manager->getBasePath()))
            ? std::string(".")
            : config_manager->getBasePath();
    if (RegisterEmbeddedFileSystem(db_manager, std::filesystem::absolute(embed_base).string())) {
        CROW_LOG_INFO << "Registered embed:// DuckDB filesystem";
    }

    // Configure cloud credentials in DuckDB after database is initialized.
    // The GCS caveat is logged only when something here reads gs:// or GCS.
    {
        const auto mentions_gcs = [](std::string text) {
            std::transform(text.begin(), text.end(), text.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text.find("gs://") != std::string::npos || text.find("gcs") != std::string::npos;
        };
        bool referenced = mentions_gcs(config_manager->getTemplatePath()) ||
                          mentions_gcs(config_manager->getDuckLakeConfig().metadata_path) ||
                          mentions_gcs(config_manager->getDuckLakeConfig().data_path);
        for (const auto& [name, connection] : config_manager->getConnections()) {
            referenced = referenced || mentions_gcs(connection.getInit());
            for (const auto& [key, value] : connection.properties) {
                referenced = referenced || mentions_gcs(value);
            }
        }
        flapi::getGlobalCredentialManager().setGcsReferenced(referenced);

        const auto mentions_azure = [](std::string text) {
            std::transform(text.begin(), text.end(), text.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            // The URL schemes only: a hostname or a file called `azure_costs` must not trigger a download.
            return text.find("az://") != std::string::npos || text.find("azure://") != std::string::npos ||
                   text.find("abfss://") != std::string::npos || text.find("abfs://") != std::string::npos;
        };
        bool azure_referenced = mentions_azure(config_manager->getTemplatePath()) ||
                                mentions_azure(config_manager->getBasePath()) ||
                                mentions_azure(config_manager->getDuckLakeConfig().metadata_path) ||
                                mentions_azure(config_manager->getDuckLakeConfig().data_path);
        for (const auto& [name, connection] : config_manager->getConnections()) {
            azure_referenced = azure_referenced || mentions_azure(connection.getInit());
            for (const auto& [key, value] : connection.properties) {
                azure_referenced = azure_referenced || mentions_azure(value);
            }
        }
        flapi::getGlobalCredentialManager().setAzureReferenced(azure_referenced);
    }
    auto& cred_manager = flapi::getGlobalCredentialManager();
    if (configure_cloud_credentials &&
        (cred_manager.hasS3Credentials() || cred_manager.hasGCSCredentials() || cred_manager.hasAzureCredentials())) {
        CROW_LOG_INFO << "Configuring cloud credentials in DuckDB...";
        if (cred_manager.configureDuckDB(db_manager)) {
            CROW_LOG_INFO << "Cloud credentials configured successfully";
        } else {
            CROW_LOG_WARNING << "Failed to configure some cloud credentials in DuckDB";
        }
    }

    // Verify storage health at startup
    flapi::VFSHealthChecker health_checker;
    std::string config_path = config_manager->getBasePath();
    // A remote --config was just read successfully; its parent "directory" is not a
    // listable object, so probing it only produces a false warning.
    if (flapi::PathSchemeUtils::IsRemotePath(config_path)) {
        config_path.clear();
    }
    health_checker.verifyStartupHealth(config_path, config_manager->getTemplatePath());
}

}  // namespace flapi
