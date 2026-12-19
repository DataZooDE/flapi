#pragma once

#include <atomic>
#include <chrono>
#include <crow/json.h>
#include <cstddef>
#include <duckdb.h>
#include <functional>
#include <map>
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

    /// Build validated `SET VARIABLE` SQL statements for normalized view variables.
    /// Throws `std::invalid_argument` on invalid identifiers or scalar types.
    static std::vector<std::string> buildSetVariableStatements(
        const DashboardConfig& dashboard,
        const std::map<std::string, std::string>& var_values);

    /// Open a fresh DuckDB connection with watchdog timeout, run `dashboard.plan.setup_sql`
    /// and `var_stmts`, and invoke `fn(conn, timed_out)` inside the guarded scope.
    static DashboardPanelResult withConfiguredConnection(
        const DashboardConfig& dashboard,
        const std::vector<std::string>& var_stmts,
        DatabaseManager& db_manager,
        std::chrono::milliseconds timeout,
        const std::function<DashboardPanelResult(duckdb_connection, const std::atomic<bool>&)>& fn);
};

}  // namespace flapi
