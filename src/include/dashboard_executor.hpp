#pragma once

#include <atomic>
#include <chrono>
#include <crow/json.h>
#include <cstddef>
#include <duckdb.h>
#include <functional>
#include <map>
#include <optional>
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

    static DashboardPanelResult error(int code, int status, std::string msg) {
        DashboardPanelResult res;
        res.success = false;
        res.error_code = code;
        res.http_status = status;
        res.error_message = std::move(msg);
        return res;
    }
};

class DashboardExecutor {
public:
    static DashboardPanelResult execute(
        const DashboardConfig& dashboard,
        const crow::json::rvalue& args,
        const std::vector<std::string>& user_roles,
        bool mcp_auth_enabled,
        DatabaseManager& db_manager,
        std::chrono::milliseconds timeout = std::chrono::milliseconds(-1));

    /// Execute a single panel query on an already-configured connection (under caller's watchdog).
    static DashboardPanelResult executePanelOnConnection(
        duckdb_connection conn,
        const std::atomic<bool>& timed_out,
        const DashboardConfig& dashboard,
        const DashboardPanelDef& panel,
        std::optional<std::size_t> page_limit,
        std::size_t page_offset);

    /// Build validated `SET VARIABLE` SQL statements for normalized view variables.
    /// Throws `std::invalid_argument` on invalid identifiers or scalar types.
    static std::vector<std::string> buildSetVariableStatements(
        const DashboardConfig& dashboard,
        const std::map<std::string, std::string>& var_values);

    /// Open a fresh DuckDB connection (holding serialised access if configured) with watchdog timeout,
    /// run `dashboard.plan.setup_sql` and `var_stmts`, and invoke `fn(conn, timed_out)` inside the scope.
    static DashboardPanelResult withConfiguredConnection(
        const DashboardConfig& dashboard,
        const std::vector<std::string>& var_stmts,
        DatabaseManager& db_manager,
        std::chrono::milliseconds timeout,
        const std::function<DashboardPanelResult(duckdb_connection, const std::atomic<bool>&)>& fn);

    /// Log raw DuckDB runtime errors internally and return a sanitized caller-safe message
    /// (including `request_id` when ambient).
    static std::string sanitizeRuntimeError(const std::string& context_label,
                                            const std::string& raw_detail);
};

}  // namespace flapi
