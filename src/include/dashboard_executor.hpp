#pragma once

#include <chrono>
#include <crow/json.h>
#include <cstddef>
#include <string>
#include <vector>

#include "dashboard_config.hpp"

namespace flapi {

class DatabaseManager;

struct DashboardPanelResult {
    bool success = false;
    int error_code = 0;
    int http_status = 200;
    std::string error_message;
    std::string structured_json;
    std::size_t row_count = 0;
    bool truncated = false;
};

class DashboardExecutor {
public:
    static DashboardPanelResult execute(
        const DashboardConfig& dashboard,
        const crow::json::rvalue& args,
        const std::vector<std::string>& user_roles,
        bool mcp_auth_enabled,
        DatabaseManager& db_manager,
        std::chrono::milliseconds timeout = std::chrono::seconds(30));
};

}  // namespace flapi
