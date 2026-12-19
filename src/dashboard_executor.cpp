#include "dashboard_executor.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>

#include "database_manager.hpp"
#include "external_access_policy.hpp"
#include "mcp_authorization_policy.hpp"
#include "mcp_response_shaper.hpp"
#include "query_executor.hpp"
#include "sql_utils.hpp"

namespace flapi {

namespace {

bool isValidIdentifier(const std::string& name) {
    if (name.empty()) {
        return false;
    }
    if (!(std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_')) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '_';
    });
}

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

DashboardPanelResult makeError(int code, int status, const std::string& msg) {
    DashboardPanelResult res;
    res.success = false;
    res.error_code = code;
    res.http_status = status;
    res.error_message = msg;
    return res;
}

std::string stripTrailingSemicolons(std::string sql) {
    while (!sql.empty() && (std::isspace(static_cast<unsigned char>(sql.back())) || sql.back() == ';')) {
        sql.pop_back();
    }
    return sql;
}

bool parseStrictInteger(const std::string& s, std::int64_t& out) {
    if (s.empty()) {
        return false;
    }
    std::size_t idx = 0;
    try {
        out = std::stoll(s, &idx, 10);
        return idx == s.size();
    } catch (...) {
        return false;
    }
}

bool parseStrictDouble(const std::string& s, double& out) {
    if (s.empty()) {
        return false;
    }
    std::size_t idx = 0;
    try {
        out = std::stod(s, &idx);
        return idx == s.size() && std::isfinite(out);
    } catch (...) {
        return false;
    }
}

std::string scalarValueToString(const crow::json::rvalue& val, bool& ok) {
    ok = true;
    switch (val.t()) {
        case crow::json::type::String:
            return std::string(val.s());
        case crow::json::type::Number:
            return static_cast<std::string>(val);
        case crow::json::type::True:
            return "true";
        case crow::json::type::False:
            return "false";
        default:
            ok = false;
            return "";
    }
}

std::string formatSetVariableSql(const std::string& var_name,
                                 const std::string& type,
                                 const std::string& val_str) {
    if (!isValidIdentifier(var_name)) {
        throw std::invalid_argument("Invalid variable identifier '" + var_name + "'");
    }
    const std::string qname = sql::QuoteIdentifier(var_name);
    if (type == "integer") {
        std::int64_t parsed = 0;
        if (!parseStrictInteger(val_str, parsed)) {
            throw std::invalid_argument("Variable '" + var_name + "' must be an integer");
        }
        return "SET VARIABLE " + qname + " = " + std::to_string(parsed) + ";";
    }
    if (type == "number") {
        double parsed = 0.0;
        if (!parseStrictDouble(val_str, parsed)) {
            throw std::invalid_argument("Variable '" + var_name + "' must be a number");
        }
        return "SET VARIABLE " + qname + " = " + val_str + ";";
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
    duckdb_result res;
    if (duckdb_query(conn, sql.c_str(), &res) != DuckDBSuccess) {
        const char* err = duckdb_result_error(&res);
        std::string msg = err ? err : "query execution failed";
        duckdb_destroy_result(&res);
        throw std::runtime_error(msg);
    }
    duckdb_destroy_result(&res);
}

}  // namespace

DashboardPanelResult DashboardExecutor::execute(
    const DashboardConfig& dashboard,
    const crow::json::rvalue& args,
    const std::vector<std::string>& user_roles,
    bool mcp_auth_enabled,
    DatabaseManager& db_manager,
    std::chrono::milliseconds timeout) {
    if (!dashboard.planned) {
        return makeError(-32603, 500, "Dashboard '" + dashboard.id + "' has not been planned");
    }

    MCPAuthorizationPolicy policy;
    auto decision = policy.authorizeRoles(
        dashboard.allowed_roles,
        "Dashboard '" + dashboard.id + "'",
        user_roles,
        mcp_auth_enabled);
    if (!decision.allowed) {
        return makeError(-32000, 403, decision.reason);
    }

    if (!args || args.t() != crow::json::type::Object) {
        return makeError(-32602, 400, "Arguments must be a JSON object");
    }
    if (args.has("sql")) {
        return makeError(-32602, 400, "Raw 'sql' arguments are not permitted");
    }
    if (!args.has("panel") || args["panel"].t() != crow::json::type::String) {
        return makeError(-32602, 400, "Missing or invalid 'panel' parameter");
    }
    const std::string panel_name(args["panel"].s());
    const DashboardPanelDef* panel_def = dashboard.plan.findPanel(panel_name);
    if (!panel_def) {
        return makeError(-32602, 400,
                         "Unknown panel '" + panel_name + "' in dashboard '" + dashboard.id + "'");
    }

    const auto allowed_vars = dashboard.effectiveVars();
    std::map<std::string, DashboardVarDef> var_defs;
    std::map<std::string, std::string> effective_var_values;
    for (const auto& v : allowed_vars) {
        var_defs.emplace(v.name, v);
        if (v.has_default) {
            effective_var_values[v.name] = v.default_value;
        }
    }

    if (args.has("view")) {
        const auto& view = args["view"];
        if (view.t() != crow::json::type::Object) {
            return makeError(-32602, 400, "Parameter 'view' must be an object");
        }
        if (view.has("sql")) {
            return makeError(-32602, 400, "Raw 'sql' arguments are not permitted in 'view'");
        }
        static const std::set<std::string> kAllowedViewKeys = {"tab", "vars", "selection"};
        for (const auto& child : view) {
            const std::string key(child.key());
            if (kAllowedViewKeys.find(key) == kAllowedViewKeys.end()) {
                return makeError(-32602, 400, "Unknown 'view' field '" + key + "'");
            }
        }
        if (view.has("tab") && view["tab"].t() != crow::json::type::Null) {
            if (view["tab"].t() != crow::json::type::String) {
                return makeError(-32602, 400, "Parameter 'view.tab' must be a string");
            }
            const std::string tab_id(view["tab"].s());
            if (!tab_id.empty() && !dashboard.plan.hasTab(tab_id)) {
                return makeError(-32602, 400,
                                 "Unknown tab '" + tab_id + "' in dashboard '" + dashboard.id + "'");
            }
        }
        if (view.has("selection") && view["selection"].t() != crow::json::type::Null &&
            view["selection"].t() != crow::json::type::Object) {
            return makeError(-32602, 400, "Parameter 'view.selection' must be an object");
        }
        if (view.has("vars") && view["vars"].t() != crow::json::type::Null) {
            const auto& vars_obj = view["vars"];
            if (vars_obj.t() != crow::json::type::Object) {
                return makeError(-32602, 400, "Parameter 'view.vars' must be an object");
            }
            for (const auto& child : vars_obj) {
                const std::string vname(child.key());
                auto def_it = var_defs.find(vname);
                if (def_it == var_defs.end()) {
                    return makeError(-32602, 400,
                                     "Unknown or disallowed variable '" + vname + "' for dashboard '" +
                                         dashboard.id + "'");
                }
                bool scalar_ok = false;
                const std::string vstr = scalarValueToString(child, scalar_ok);
                if (!scalar_ok) {
                    return makeError(-32602, 400,
                                     "Variable '" + vname + "' value must be a scalar");
                }
                const auto& def = def_it->second;
                if (!def.options.empty()) {
                    if (std::find(def.options.begin(), def.options.end(), vstr) == def.options.end()) {
                        return makeError(-32602, 400,
                                         "Invalid value for variable '" + vname + "': not in declared options");
                    }
                } else {
                    if (def.type == "integer") {
                        std::int64_t parsed = 0;
                        if (!parseStrictInteger(vstr, parsed)) {
                            return makeError(-32602, 400, "Variable '" + vname + "' must be an integer");
                        }
                    } else if (def.type == "number") {
                        double parsed = 0.0;
                        if (!parseStrictDouble(vstr, parsed)) {
                            return makeError(-32602, 400, "Variable '" + vname + "' must be a number");
                        }
                    } else if (def.type == "boolean" && vstr != "true" && vstr != "false") {
                        return makeError(-32602, 400, "Variable '" + vname + "' must be a boolean");
                    }
                }
                effective_var_values[vname] = vstr;
            }
        }
    }

    std::optional<std::size_t> page_limit;
    std::size_t page_offset = 0;
    if (args.has("page") && args["page"].t() != crow::json::type::Null) {
        const auto& page = args["page"];
        if (page.t() != crow::json::type::Object) {
            return makeError(-32602, 400, "Parameter 'page' must be an object");
        }
        if (page.has("limit") && page["limit"].t() != crow::json::type::Null) {
            if (page["limit"].t() != crow::json::type::Number || page["limit"].i() < 1) {
                return makeError(-32602, 400, "Parameter 'page.limit' must be an integer >= 1");
            }
            page_limit = static_cast<std::size_t>(page["limit"].i());
        }
        if (page.has("offset") && page["offset"].t() != crow::json::type::Null) {
            if (page["offset"].t() != crow::json::type::Number || page["offset"].i() < 0) {
                return makeError(-32602, 400, "Parameter 'page.offset' must be an integer >= 0");
            }
            page_offset = static_cast<std::size_t>(page["offset"].i());
        }
    }

    // Build all SET VARIABLE statements before opening the connection.
    std::vector<std::string> var_stmts;
    try {
        var_stmts = buildSetVariableStatements(dashboard, effective_var_values);
    } catch (const std::invalid_argument& e) {
        return makeError(-32602, 400, e.what());
    }

    try {
        if (!dashboard.plan.setup_sql.empty()) {
            RefuseRestrictedTemplateStatements(dashboard.plan.setup_sql);
        }
        RefuseRestrictedTemplateStatements(panel_def->sql);
    } catch (const std::exception& e) {
        return makeError(-32603, 500, e.what());
    }

    static constexpr std::size_t kDefaultDashboardMaxRows = 1000;
    const std::size_t base_cap = dashboard.max_rows.value_or(kDefaultDashboardMaxRows);
    const std::size_t effective_cap = page_limit.has_value()
                                          ? std::min(base_cap, *page_limit)
                                          : base_cap;

    const std::string inner_sql = stripTrailingSemicolons(panel_def->sql);
    std::string wrapped_sql =
        "SELECT * FROM (\n" + inner_sql + "\n) AS _flapi_panel LIMIT " +
        std::to_string(effective_cap + 1);
    if (page_offset > 0) {
        wrapped_sql += " OFFSET " + std::to_string(page_offset);
    }

    return withConfiguredConnection(
        dashboard,
        var_stmts,
        db_manager,
        timeout,
        [&](duckdb_connection conn, const std::atomic<bool>& timed_out) -> DashboardPanelResult {
            duckdb_result duck_res;
            if (duckdb_query(conn, wrapped_sql.c_str(), &duck_res) != DuckDBSuccess) {
                const char* err = duckdb_result_error(&duck_res);
                const bool did_timeout = timed_out.load(std::memory_order_acquire);
                std::string msg = did_timeout
                                      ? "Panel query timed out"
                                      : (err ? err : "Panel query execution failed");
                duckdb_destroy_result(&duck_res);
                return makeError(-32603, did_timeout ? 504 : 500, msg);
            }
            struct ResGuard {
                duckdb_result* r;
                ~ResGuard() { duckdb_destroy_result(r); }
            } res_guard{&duck_res};

            const idx_t col_count = duckdb_column_count(&duck_res);
            std::vector<std::string> columns;
            columns.reserve(col_count);
            for (idx_t i = 0; i < col_count; ++i) {
                const char* cname = duckdb_column_name(&duck_res, i);
                columns.emplace_back(cname ? cname : "");
            }

            const idx_t cap_arg = static_cast<idx_t>(effective_cap);
            std::string rows_body;
            bool more = false;
            const idx_t emitted_rows =
                QueryResult::streamResultAsJsonText(duck_res, columns, cap_arg, rows_body, &more);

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
            out += (panel_def->roles_json.empty() ? "{}" : panel_def->roles_json);
            out += ",\"title\":";
            appendJsonString(panel_def->title, out);
            out += ",\"subtitle\":";
            appendJsonString(panel_def->subtitle, out);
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
    duckdb_connection conn = nullptr;
    try {
        conn = db_manager.getConnection();
    } catch (const std::exception& e) {
        return makeError(-32603, 500, std::string("Failed to open database connection: ") + e.what());
    }

    struct ConnGuard {
        duckdb_connection c;
        ~ConnGuard() {
            if (c) {
                duckdb_disconnect(&c);
            }
        }
    } conn_guard{conn};

    // Timeout watchdog: interrupts DuckDB execution on this fresh connection if it exceeds budget.
    std::mutex watchdog_mu;
    std::condition_variable watchdog_cv;
    bool query_done = false;
    std::atomic<bool> timed_out{false};
    std::thread watchdog;
    if (timeout > std::chrono::milliseconds::zero()) {
        watchdog = std::thread([&] {
            std::unique_lock<std::mutex> lock(watchdog_mu);
            if (!watchdog_cv.wait_for(lock, timeout, [&] { return query_done; })) {
                timed_out.store(true, std::memory_order_release);
                duckdb_interrupt(conn);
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
            execStatementNoResult(conn, dashboard.plan.setup_sql);
        }
        for (const auto& stmt : var_stmts) {
            execStatementNoResult(conn, stmt);
        }
        return fn(conn, timed_out);
    } catch (const std::exception& e) {
        const bool did_timeout = timed_out.load(std::memory_order_acquire);
        return makeError(-32603, did_timeout ? 504 : 500, e.what());
    }
}

}  // namespace flapi
