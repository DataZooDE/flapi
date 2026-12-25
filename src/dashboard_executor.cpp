#include "dashboard_executor.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <crow/logging.h>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>

#include "config_manager.hpp"
#include "dashboard_duckdb_raii.hpp"
#include "dashboard_view.hpp"
#include "database_manager.hpp"
#include "external_access_policy.hpp"
#include "mcp_authorization_policy.hpp"
#include "mcp_response_shaper.hpp"
#include "query_executor.hpp"
#include "request_context.hpp"
#include "sql_utils.hpp"
#include "vfs_adapter.hpp"

namespace flapi {

namespace {

void appendJsonString(const std::string& s, std::string& out) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    static constexpr char kHex[] = "0123456789abcdef";
                    out += "\\u00";
                    out += kHex[(c >> 4) & 0x0f];
                    out += kHex[c & 0x0f];
                } else {
                    out += static_cast<char>(c);
                }
                break;
        }
    }
    out += '"';
}

std::string stripTrailingSemicolons(std::string sql) {
    while (!sql.empty() && (std::isspace(static_cast<unsigned char>(sql.back())) || sql.back() == ';')) {
        sql.pop_back();
    }
    return sql;
}

std::string normalizeDecimalLiteral(const std::string& raw) {
    if (raw.empty()) {
        return raw;
    }
    if (raw[0] == '.') {
        return "0" + raw;
    }
    if (raw.size() >= 2 && (raw[0] == '+' || raw[0] == '-') && raw[1] == '.') {
        return std::string(1, raw[0]) + "0" + raw.substr(1);
    }
    return raw;
}

std::string formatSetVariableSql(const std::string& var_name,
                                 const std::string& type,
                                 const std::string& val_str) {
    if (!isValidDashboardSqlIdentifier(var_name)) {
        throw std::invalid_argument("Invalid variable identifier '" + var_name + "'");
    }
    const std::string qname = sql::QuoteIdentifier(var_name);
    if (type == "integer") {
        std::int64_t parsed = 0;
        if (!DashboardViewValidator::parseStrictInteger(val_str, parsed)) {
            throw std::invalid_argument("Variable '" + var_name + "' must be an integer");
        }
        return "SET VARIABLE " + qname + " = " + std::to_string(parsed) + ";";
    }
    if (type == "number") {
        double parsed = 0.0;
        if (!DashboardViewValidator::parseStrictDouble(val_str, parsed)) {
            throw std::invalid_argument("Variable '" + var_name + "' must be a number");
        }
        return "SET VARIABLE " + qname + " = " + normalizeDecimalLiteral(val_str) + ";";
    }
    if (type == "boolean") {
        if (val_str != "true" && val_str != "false") {
            throw std::invalid_argument("Variable '" + var_name + "' must be a boolean");
        }
        return "SET VARIABLE " + qname + " = " + val_str + ";";
    }
    return "SET VARIABLE " + qname + " = '" + sql::EscapeSqlLiteral(val_str) + "';";
}

void execStatementNoResult(duckdb_connection conn, const std::string& sql) {
    DuckDBResult res;
    if (duckdb_query(conn, sql.c_str(), res.get()) != DuckDBSuccess) {
        const char* err = duckdb_result_error(res.get());
        throw std::runtime_error(err ? err : "query execution failed");
    }
}

}  // namespace

std::string DashboardExecutor::sanitizeRuntimeError(const std::string& context_label,
                                                    const std::string& raw_detail) {
    std::string req_id;
    if (const auto* rc = RequestContextScope::current()) {
        const auto view = rc->requestIdView();
        if (!view.empty()) {
            req_id.assign(view.data(), view.size());
        }
    }
    CROW_LOG_ERROR << context_label << " failed"
                   << (req_id.empty() ? "" : (" (request_id=" + req_id + ")"))
                   << ": " << RedactUrlsInText(raw_detail);
    std::string safe = context_label + " failed";
    if (!req_id.empty()) {
        safe += " (request_id: " + req_id + ")";
    }
    return safe;
}

namespace {

// Role keys starting with "__" are between the planner and the renderer: the
// page reads them once from the describing resource, and repeating them in every
// panel result would only fill the model's context.
std::string rolesForResult(const std::string& roles_json) {
    if (roles_json.empty()) {
        return "{}";
    }
    if (roles_json.find("\"__") == std::string::npos) {
        return roles_json;
    }
    const auto roles = crow::json::load(roles_json);
    if (!roles || roles.t() != crow::json::type::Object) {
        return "{}";
    }
    crow::json::wvalue out = crow::json::wvalue::object();
    for (const auto& role : roles) {
        const std::string key = role.key();
        if (key.rfind("__", 0) != 0) {
            out[key] = crow::json::wvalue(role);
        }
    }
    return out.dump();
}

}  // namespace

DashboardPanelResult DashboardExecutor::executePanelOnConnection(
    duckdb_connection conn,
    const std::atomic<bool>& timed_out,
    const DashboardConfig& dashboard,
    const DashboardPanelDef& panel,
    std::optional<std::size_t> page_limit,
    std::size_t page_offset) {
    static constexpr std::size_t kDefaultDashboardMaxRows = 1000;
    const std::size_t base_cap = dashboard.max_rows.value_or(kDefaultDashboardMaxRows);
    const std::size_t effective_cap = page_limit.has_value()
                                          ? std::min(base_cap, *page_limit)
                                          : base_cap;

    const std::string inner_sql = stripTrailingSemicolons(panel.sql);
    std::string wrapped_sql =
        "SELECT * FROM (\n" + inner_sql + "\n) AS _flapi_panel LIMIT " +
        std::to_string(effective_cap + 1);
    if (page_offset > 0) {
        wrapped_sql += " OFFSET " + std::to_string(page_offset);
    }

    DuckDBResult duck_res;
    if (duckdb_query(conn, wrapped_sql.c_str(), duck_res.get()) != DuckDBSuccess) {
        const char* err = duckdb_result_error(duck_res.get());
        const bool did_timeout = timed_out.load(std::memory_order_acquire);
        if (did_timeout) {
            return DashboardPanelResult::error(-32603, 504, "Panel query timed out");
        }
        return DashboardPanelResult::error(
            -32603, 500, sanitizeRuntimeError("Panel query execution", err ? err : "unknown DuckDB error"));
    }

    const idx_t col_count = duckdb_column_count(duck_res.get());
    std::vector<std::string> columns;
    columns.reserve(col_count);
    for (idx_t i = 0; i < col_count; ++i) {
        const char* cname = duckdb_column_name(duck_res.get(), i);
        columns.emplace_back(cname ? cname : "");
    }

    const idx_t cap_arg = static_cast<idx_t>(effective_cap);
    std::string rows_body;
    bool more = false;
    const idx_t emitted_rows =
        QueryResult::streamResultAsJsonText(*duck_res.get(), columns, cap_arg, rows_body, &more);

    std::string rows_array_json = "[" + rows_body + "]";
    if (!dashboard.redact_columns.empty()) {
        ResponseShape shape_cfg;
        shape_cfg.redact_columns = dashboard.redact_columns;
        rows_array_json = MCPResponseShaper().shape(rows_array_json, shape_cfg);
    }

    std::string out = "{\"columns\":[";
    for (std::size_t i = 0; i < columns.size(); ++i) {
        if (i > 0) {
            out += ',';
        }
        appendJsonString(columns[i], out);
    }
    out += "],\"rows\":";
    out += rows_array_json;
    out += ",\"roles\":";
    out += rolesForResult(panel.roles_json);
    out += ",\"title\":";
    appendJsonString(panel.title, out);
    out += ",\"subtitle\":";
    appendJsonString(panel.subtitle, out);
    out += ",\"row_count\":";
    out += std::to_string(emitted_rows);
    out += ",\"truncated\":";
    out += (more ? "true" : "false");
    out += '}';

    DashboardPanelResult ok;
    ok.success = true;
    ok.http_status = 200;
    ok.structured_json = std::move(out);
    ok.row_count = static_cast<std::size_t>(emitted_rows);
    ok.truncated = more;
    return ok;
}

DashboardPanelResult DashboardExecutor::execute(
    const DashboardConfig& dashboard,
    const crow::json::rvalue& args,
    const std::vector<std::string>& user_roles,
    bool mcp_auth_enabled,
    DatabaseManager& db_manager,
    std::chrono::milliseconds timeout) {
    if (!dashboard.planned) {
        return DashboardPanelResult::error(
            -32603, 500, "Dashboard '" + dashboard.id + "' has not been planned");
    }

    MCPAuthorizationPolicy policy;
    auto decision = policy.authorizeRoles(
        dashboard.allowed_roles,
        "Dashboard '" + dashboard.id + "'",
        user_roles,
        mcp_auth_enabled);
    if (!decision.allowed) {
        return DashboardPanelResult::error(-32000, 403, decision.reason);
    }

    if (!args || args.t() != crow::json::type::Object) {
        return DashboardPanelResult::error(-32602, 400, "Arguments must be a JSON object");
    }
    if (args.has("sql")) {
        return DashboardPanelResult::error(-32602, 400, "Raw 'sql' arguments are not permitted");
    }
    if (!args.has("panel") || args["panel"].t() != crow::json::type::String) {
        return DashboardPanelResult::error(-32602, 400, "Missing or invalid 'panel' parameter");
    }
    const std::string panel_name(args["panel"].s());
    const DashboardPanelDef* panel_def = dashboard.plan.findPanel(panel_name);
    if (!panel_def) {
        return DashboardPanelResult::error(
            -32602, 400,
            "Unknown panel '" + panel_name + "' in dashboard '" + dashboard.id + "'");
    }

    const crow::json::rvalue* maybe_view = args.has("view") ? &args["view"] : nullptr;
    const auto vres = DashboardViewValidator::validateAndNormalize(
        dashboard, maybe_view, /*require_view=*/false);
    if (!vres.valid) {
        return DashboardPanelResult::error(vres.error_code, vres.http_status, vres.error_message);
    }

    std::optional<std::size_t> page_limit;
    std::size_t page_offset = 0;
    if (args.has("page") && args["page"].t() != crow::json::type::Null) {
        const auto& page = args["page"];
        if (page.t() != crow::json::type::Object) {
            return DashboardPanelResult::error(-32602, 400, "Parameter 'page' must be an object");
        }
        for (const auto& child : page) {
            const std::string key(child.key());
            if (key != "limit" && key != "offset") {
                return DashboardPanelResult::error(
                    -32602, 400, "Unknown 'page' field '" + key + "'");
            }
        }
        if (page.has("limit") && page["limit"].t() != crow::json::type::Null) {
            std::int64_t parsed = 0;
            if (page["limit"].t() != crow::json::type::Number ||
                !DashboardViewValidator::parseStrictInteger(static_cast<std::string>(page["limit"]), parsed) ||
                parsed < 1) {
                return DashboardPanelResult::error(
                    -32602, 400, "Parameter 'page.limit' must be an integer >= 1");
            }
            page_limit = static_cast<std::size_t>(parsed);
        }
        if (page.has("offset") && page["offset"].t() != crow::json::type::Null) {
            std::int64_t parsed = 0;
            if (page["offset"].t() != crow::json::type::Number ||
                !DashboardViewValidator::parseStrictInteger(static_cast<std::string>(page["offset"]), parsed) ||
                parsed < 0) {
                return DashboardPanelResult::error(
                    -32602, 400, "Parameter 'page.offset' must be an integer >= 0");
            }
            page_offset = static_cast<std::size_t>(parsed);
        }
    }

    // Build all SET VARIABLE statements before opening the connection.
    std::vector<std::string> var_stmts;
    try {
        var_stmts = buildSetVariableStatements(dashboard, vres.view.vars);
    } catch (const std::invalid_argument& e) {
        return DashboardPanelResult::error(-32602, 400, e.what());
    }

    try {
        if (!dashboard.plan.setup_sql.empty()) {
            RefuseRestrictedTemplateStatements(dashboard.plan.setup_sql);
        }
        RefuseRestrictedTemplateStatements(panel_def->sql);
    } catch (const std::exception& e) {
        return DashboardPanelResult::error(-32603, 500, e.what());
    }

    return withConfiguredConnection(
        dashboard,
        var_stmts,
        db_manager,
        timeout,
        [&](duckdb_connection conn, const std::atomic<bool>& timed_out) -> DashboardPanelResult {
            return executePanelOnConnection(
                conn, timed_out, dashboard, *panel_def, page_limit, page_offset);
        });
}

std::vector<std::string> DashboardExecutor::buildSetVariableStatements(
    const DashboardConfig& dashboard,
    const std::map<std::string, std::string>& var_values) {
    const auto allowed_vars = dashboard.effectiveVars();
    std::map<std::string, std::string> var_types;
    for (const auto& v : allowed_vars) {
        var_types.emplace(v.name, v.type);
    }
    std::vector<std::string> stmts;
    stmts.reserve(var_values.size());
    for (const auto& [vname, vval] : var_values) {
        auto it = var_types.find(vname);
        const std::string vtype = (it != var_types.end()) ? it->second : "string";
        stmts.push_back(formatSetVariableSql(vname, vtype, vval));
    }
    return stmts;
}

DashboardPanelResult DashboardExecutor::withConfiguredConnection(
    const DashboardConfig& dashboard,
    const std::vector<std::string>& var_stmts,
    DatabaseManager& db_manager,
    std::chrono::milliseconds timeout,
    const std::function<DashboardPanelResult(duckdb_connection, const std::atomic<bool>&)>& fn) {
    EndpointConfig synthetic_ep;
    synthetic_ep.connection = dashboard.connections;
    std::shared_ptr<void> serialised_guard = db_manager.holdSerialisedAccess(synthetic_ep);

    DashboardDuckConnection conn;
    try {
        conn = DashboardDuckConnection(db_manager.getConnection());
    } catch (const std::exception& e) {
        return DashboardPanelResult::error(
            -32603, 500, sanitizeRuntimeError("Database connection acquisition", e.what()));
    }

    const std::chrono::milliseconds effective_timeout =
        (timeout.count() < 0)
            ? dashboard.timeout.value_or(std::chrono::seconds(30))
            : timeout;

    // Timeout watchdog: interrupts DuckDB execution on this fresh connection if it exceeds budget.
    std::mutex watchdog_mu;
    std::condition_variable watchdog_cv;
    bool query_done = false;
    std::atomic<bool> timed_out{false};
    std::thread watchdog;
    if (effective_timeout > std::chrono::milliseconds::zero()) {
        duckdb_connection raw_conn = conn.get();
        watchdog = std::thread([&, raw_conn] {
            std::unique_lock<std::mutex> lock(watchdog_mu);
            if (!watchdog_cv.wait_for(lock, effective_timeout, [&] { return query_done; })) {
                timed_out.store(true, std::memory_order_release);
                duckdb_interrupt(raw_conn);
            }
        });
    }
    struct WatchdogJoiner {
        std::mutex& mu;
        std::condition_variable& cv;
        bool& done;
        std::thread& t;
        ~WatchdogJoiner() {
            {
                std::lock_guard<std::mutex> lock(mu);
                done = true;
            }
            cv.notify_all();
            if (t.joinable()) {
                t.join();
            }
        }
    } watchdog_joiner{watchdog_mu, watchdog_cv, query_done, watchdog};

    try {
        if (!dashboard.plan.setup_sql.empty()) {
            execStatementNoResult(conn.get(), dashboard.plan.setup_sql);
        }
        for (const auto& stmt : var_stmts) {
            execStatementNoResult(conn.get(), stmt);
        }
        return fn(conn.get(), timed_out);
    } catch (const std::exception& e) {
        const bool did_timeout = timed_out.load(std::memory_order_acquire);
        if (did_timeout) {
            return DashboardPanelResult::error(-32603, 504, "Dashboard query timed out");
        }
        return DashboardPanelResult::error(
            -32603, 500, sanitizeRuntimeError("Dashboard connection setup", e.what()));
    }
}

}  // namespace flapi
