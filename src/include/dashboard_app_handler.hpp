#pragma once

#include <crow.h>
#include <crow/json.h>
#include <string>

#include "dashboard_config.hpp"
#include "vfs_adapter.hpp"

namespace flapi {

class DatabaseManager;

struct UiAssetsManifest {
    std::string version;
    std::string entry;
};

struct UiAssetResponse {
    bool found = false;
    std::string content_type;
    std::string body;
};

/// Handles MCP App (`ui://flapi/dashboards/<id>`) shells, strict self-origin
/// CSP metadata, `/ui-assets/<version>/...` resolution, and version matching.
class DashboardAppHandler {
public:
    static UiAssetsManifest loadManifest(const std::string& ui_assets_dir, IFileProvider& file_provider);

    static void verifyAssetVersionMatch(const std::string& manifest_version,
                                        const std::string& contract_version,
                                        const std::string& contract_source);

    /// Query `SELECT anofox_visualization_version()` if the function exists in DuckDB;
    /// returns empty string if the extension/macro is not loaded.
    static std::string queryExtensionVersion(DatabaseManager& db_manager);

    static UiAssetResponse resolveAsset(const std::string& ui_assets_dir,
                                        const std::string& expected_version,
                                        const std::string& requested_version,
                                        const std::string& asset_path,
                                        IFileProvider& file_provider);

    static std::string buildSelfOrigin(const std::string& forwarded_proto,
                                       const std::string& host_header,
                                       int http_port,
                                       bool https_enabled);

    static std::string buildSelfOriginFromRequest(const crow::request& req,
                                                  int http_port,
                                                  bool https_enabled);

    static crow::json::wvalue buildUiResourceMeta(const std::string& self_origin);

    static std::string renderUiShellHtml(const DashboardConfig& dashboard,
                                         const std::string& self_origin,
                                         const std::string& assets_version);

    static std::string contentTypeForAsset(const std::string& asset_path);
};

}  // namespace flapi
