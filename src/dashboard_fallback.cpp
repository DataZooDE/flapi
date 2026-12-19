#include "dashboard_fallback.hpp"

#include <algorithm>
#include <cctype>
#include <duckdb.h>
#include <set>
#include <sstream>
#include <stdexcept>

#include "dashboard_view.hpp"
#include "database_manager.hpp"
#include "external_access_policy.hpp"
#include "mcp_authorization_policy.hpp"

namespace flapi {

namespace {

std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string localNameOf(const std::string& lower_name) {
    const auto colon = lower_name.rfind(':');
    return (colon == std::string::npos) ? lower_name : lower_name.substr(colon + 1);
}

std::string decodeXmlEntitiesOnce(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    const std::size_t n = raw.size();
    std::size_t i = 0;
    while (i < n) {
        if (raw[i] != '&') {
            out.push_back(raw[i++]);
            continue;
        }
        if (i + 1 < n && raw[i + 1] == '#') {
            std::size_t p = i + 2;
            bool is_hex = false;
            if (p < n && (raw[p] == 'x' || raw[p] == 'X')) {
                is_hex = true;
                ++p;
            }
            const std::size_t d_start = p;
            unsigned long cp = 0;
            std::size_t digits = 0;
            while (p < n && digits < 16) {
                unsigned char ch = static_cast<unsigned char>(raw[p]);
                int val = -1;
                if (is_hex && std::isxdigit(ch)) {
                    if (ch >= '0' && ch <= '9') {
                        val = ch - '0';
                    } else if (ch >= 'a' && ch <= 'f') {
                        val = 10 + (ch - 'a');
                    } else {
                        val = 10 + (ch - 'A');
                    }
                } else if (!is_hex && std::isdigit(ch)) {
                    val = ch - '0';
                } else {
                    break;
                }
                if (cp <= 0x10FFFFUL) {
                    cp = cp * (is_hex ? 16UL : 10UL) + static_cast<unsigned long>(val);
                }
                ++digits;
                ++p;
            }
            if (digits > 0 && d_start < p) {
                if (p < n && raw[p] == ';') {
                    ++p;
                }
                if (cp >= 0x20 && cp <= 0x7E) {
                    out.push_back(static_cast<char>(cp));
                }
                i = p;
                continue;
            }
        } else {
            const auto semi = raw.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 12) {
                const std::string ent = toLowerAscii(raw.substr(i + 1, semi - (i + 1)));
                char decoded = '\0';
                if (ent == "colon") decoded = ':';
                else if (ent == "tab") decoded = '\t';
                else if (ent == "newline") decoded = '\n';
                else if (ent == "amp") decoded = '&';
                else if (ent == "lt") decoded = '<';
                else if (ent == "gt") decoded = '>';
                else if (ent == "quot") decoded = '"';
                else if (ent == "apos") decoded = '\'';
                else if (ent == "nbsp") decoded = ' ';
                if (decoded != '\0') {
                    out.push_back(decoded);
                    i = semi + 1;
                    continue;
                }
            }
        }
        out.push_back(raw[i++]);
    }
    return out;
}

std::string decodeXmlEntities(const std::string& raw) {
    std::string cur = raw;
    for (int pass = 0; pass < 4; ++pass) {
        std::string next = decodeXmlEntitiesOnce(cur);
        if (next == cur) {
            break;
        }
        cur = std::move(next);
    }
    return cur;
}

std::string compactForPolicyCheck(const std::string& raw, bool decode_css_escapes) {
    std::string text = decodeXmlEntities(raw);
    if (decode_css_escapes) {
        // Strip CSS /* ... */ comments and decode CSS \hex escapes.
        std::string css;
        css.reserve(text.size());
        const std::size_t n = text.size();
        for (std::size_t i = 0; i < n;) {
            if (text[i] == '/' && i + 1 < n && text[i + 1] == '*') {
                const auto end = text.find("*/", i + 2);
                i = (end == std::string::npos) ? n : (end + 2);
                continue;
            }
            if (text[i] == '\\' && i + 1 < n) {
                std::size_t p = i + 1;
                unsigned long cp = 0;
                std::size_t digits = 0;
                while (p < n && digits < 6 && std::isxdigit(static_cast<unsigned char>(text[p]))) {
                    unsigned char ch = static_cast<unsigned char>(text[p]);
                    int val = (ch >= '0' && ch <= '9') ? (ch - '0')
                                                       : ((ch >= 'a' && ch <= 'f') ? (10 + ch - 'a') : (10 + ch - 'A'));
                    cp = cp * 16UL + static_cast<unsigned long>(val);
                    ++digits;
                    ++p;
                }
                if (digits > 0) {
                    if (p < n && std::isspace(static_cast<unsigned char>(text[p]))) {
                        ++p;
                    }
                    if (cp >= 0x20 && cp <= 0x7E) {
                        css.push_back(static_cast<char>(cp));
                    }
                    i = p;
                    continue;
                }
                css.push_back(text[i + 1]);
                i += 2;
                continue;
            }
            css.push_back(text[i++]);
        }
        text = std::move(css);
    }

    std::string compact;
    compact.reserve(text.size());
    for (unsigned char c : text) {
        if (c > 0x20 && !std::isspace(c)) {
            compact.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return compact;
}

bool hasDangerousCssPayload(const std::string& css_text) {
    const std::string compact = compactForPolicyCheck(css_text, /*decode_css_escapes=*/true);
    return compact.find("@import") != std::string::npos ||
           compact.find("expression(") != std::string::npos ||
           compact.find("javascript:") != std::string::npos ||
           compact.find("vbscript:") != std::string::npos ||
           compact.find("data:text/html") != std::string::npos ||
           compact.find("data:image/svg+xml") != std::string::npos ||
           compact.find("behavior:") != std::string::npos ||
           compact.find("-moz-binding") != std::string::npos;
}

bool isBlockedTagName(const std::string& lower_local_tag) {
    static const std::set<std::string> kBlockedTags = {
        "script", "iframe", "foreignobject", "object", "embed",
        "applet", "link",   "meta",          "base",   "form",
        "frame",  "frameset", "noscript"
    };
    return kBlockedTags.find(lower_local_tag) != kBlockedTags.end();
}

bool isDangerousUriOrHandler(const std::string& lower_local_name, const std::string& raw_val) {
    if (lower_local_name.rfind("on", 0) == 0 && lower_local_name.size() > 2) {
        return true;
    }
    const std::string compact = compactForPolicyCheck(raw_val, /*decode_css_escapes=*/false);
    if (compact.find("javascript:") != std::string::npos ||
        compact.find("vbscript:") != std::string::npos ||
        compact.find("data:text/html") != std::string::npos ||
        compact.find("data:image/svg+xml") != std::string::npos) {
        return true;
    }
    if (lower_local_name == "style" && hasDangerousCssPayload(raw_val)) {
        return true;
    }
    return false;
}

// Locate closing `</prefix:local_tag>` (or `</local_tag>`), returning {inner_end, after_gt}.
std::pair<std::size_t, std::size_t> findClosingTag(const std::string& input,
                                                   std::size_t start_pos,
                                                   const std::string& lower_local_tag) {
    const std::size_t n = input.size();
    std::size_t pos = start_pos;
    while (pos < n) {
        const auto lt = input.find('<', pos);
        if (lt == std::string::npos || lt + 1 >= n) {
            return {n, n};
        }
        if (input[lt + 1] != '/') {
            pos = lt + 1;
            continue;
        }
        std::size_t q = lt + 2;
        while (q < n && std::isspace(static_cast<unsigned char>(input[q]))) {
            ++q;
        }
        const std::size_t name_start = q;
        while (q < n &&
               (std::isalnum(static_cast<unsigned char>(input[q])) || input[q] == '-' ||
                input[q] == '_' || input[q] == ':')) {
            ++q;
        }
        const std::string close_local = localNameOf(toLowerAscii(input.substr(name_start, q - name_start)));
        if (close_local == lower_local_tag) {
            const auto gt = input.find('>', q);
            return {lt, (gt == std::string::npos) ? n : (gt + 1)};
        }
        pos = lt + 1;
    }
    return {n, n};
}

std::string sanitizeSvgPass(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    const std::size_t n = input.size();
    std::size_t i = 0;

    while (i < n) {
        if (input[i] != '<') {
            out.push_back(input[i++]);
            continue;
        }
        if (i + 1 >= n) {
            out += "&lt;";
            break;
        }
        // Drop XML comments, DOCTYPE/ENTITY, and processing instructions safely.
        if (input[i + 1] == '!') {
            if (i + 3 < n && input[i + 2] == '-' && input[i + 3] == '-') {
                const auto end = input.find("-->", i + 4);
                i = (end == std::string::npos) ? n : (end + 3);
            } else {
                const auto end = input.find('>', i + 2);
                i = (end == std::string::npos) ? n : (end + 1);
            }
            continue;
        }
        if (input[i + 1] == '?') {
            const auto end = input.find("?>", i + 2);
            i = (end == std::string::npos) ? n : (end + 2);
            continue;
        }

        std::size_t p = i + 1;
        bool is_closing = false;
        if (input[p] == '/') {
            is_closing = true;
            ++p;
        }
        while (p < n && std::isspace(static_cast<unsigned char>(input[p]))) {
            ++p;
        }
        const std::size_t name_start = p;
        while (p < n &&
               (std::isalnum(static_cast<unsigned char>(input[p])) || input[p] == '-' ||
                input[p] == '_' || input[p] == ':')) {
            ++p;
        }
        const std::string tag_name = input.substr(name_start, p - name_start);
        const std::string lower_tag = toLowerAscii(tag_name);

        // If a malformed '<' precedes another '<' (e.g. "<scr<script>"), neutralize the stray prefix.
        if (tag_name.empty() || (p < n && input[p] == '<')) {
            out += "&lt;";
            ++i;
            continue;
        }

        // Locate end of tag while respecting quoted attributes so '>' inside quotes doesn't break.
        struct ParsedAttr {
            std::string name;
            std::string raw_token;
            std::string unquoted_value;
        };
        std::vector<ParsedAttr> attrs;
        bool self_closing = false;
        bool hit_nested_lt = false;
        char quote_char = '\0';

        while (p < n) {
            if (quote_char == '\0') {
                while (p < n && std::isspace(static_cast<unsigned char>(input[p]))) {
                    ++p;
                }
                if (p < n && input[p] == '<') {
                    hit_nested_lt = true;
                    break;
                }
                if (p < n && input[p] == '/') {
                    if (p + 1 < n && input[p + 1] == '>') {
                        self_closing = true;
                        p += 2;
                        break;
                    }
                    ++p;
                    continue;
                }
                if (p < n && input[p] == '>') {
                    ++p;
                    break;
                }
                const std::size_t attr_start = p;
                while (p < n && !std::isspace(static_cast<unsigned char>(input[p])) &&
                       input[p] != '=' && input[p] != '>' && input[p] != '/' && input[p] != '<') {
                    ++p;
                }
                if (p < n && input[p] == '<') {
                    hit_nested_lt = true;
                    break;
                }
                const std::string attr_name = input.substr(attr_start, p - attr_start);
                if (attr_name.empty()) {
                    ++p;
                    continue;
                }
                std::size_t eq_p = p;
                while (eq_p < n && std::isspace(static_cast<unsigned char>(input[eq_p]))) {
                    ++eq_p;
                }
                std::string raw_val;
                if (eq_p < n && input[eq_p] == '=') {
                    p = eq_p + 1;
                    while (p < n && std::isspace(static_cast<unsigned char>(input[p]))) {
                        ++p;
                    }
                    if (p < n && (input[p] == '"' || input[p] == '\'')) {
                        quote_char = input[p++];
                        const std::size_t val_start = p;
                        while (p < n && input[p] != quote_char) {
                            ++p;
                        }
                        raw_val = input.substr(val_start, p - val_start);
                        if (p < n && input[p] == quote_char) {
                            ++p;
                        }
                        quote_char = '\0';
                        attrs.push_back({
                            toLowerAscii(attr_name),
                            input.substr(attr_start, p - attr_start),
                            raw_val
                        });
                    } else {
                        const std::size_t val_start = p;
                        while (p < n && !std::isspace(static_cast<unsigned char>(input[p])) &&
                               input[p] != '>' && input[p] != '<') {
                            if (input[p] == '/' && p + 1 < n && input[p + 1] == '>') {
                                break;
                            }
                            ++p;
                        }
                        raw_val = input.substr(val_start, p - val_start);
                        attrs.push_back({
                            toLowerAscii(attr_name),
                            attr_name + "=\"" + raw_val + "\"",
                            raw_val
                        });
                    }
                } else {
                    attrs.push_back({toLowerAscii(attr_name), attr_name, ""});
                }
            } else {
                ++p;
            }
        }

        if (hit_nested_lt) {
            out += "&lt;";
            ++i;
            continue;
        }

        const std::string local_tag = localNameOf(lower_tag);

        if (isBlockedTagName(local_tag)) {
            if (!is_closing && !self_closing) {
                const auto [inner_end, after_gt] = findClosingTag(input, p, local_tag);
                (void)inner_end;
                i = after_gt;
                continue;
            }
            i = p;
            continue;
        }

        if (local_tag == "style" && !is_closing && !self_closing) {
            const auto [inner_end, after_gt] = findClosingTag(input, p, "style");
            const std::string css_body = input.substr(p, inner_end - p);
            if (hasDangerousCssPayload(css_body)) {
                i = after_gt;
                continue;
            }
            out += '<';
            out += tag_name;
            for (const auto& attr : attrs) {
                if (isDangerousUriOrHandler(localNameOf(attr.name), attr.unquoted_value)) {
                    continue;
                }
                out += ' ';
                out += attr.raw_token;
            }
            out += '>';
            out += css_body;
            out += "</";
            out += tag_name;
            out += '>';
            i = after_gt;
            continue;
        }

        // Re-emit safe tag + safe attributes.
        out += '<';
        if (is_closing) {
            out += '/';
        }
        out += tag_name;
        if (!is_closing) {
            for (const auto& attr : attrs) {
                const std::string local_attr = localNameOf(attr.name);
                if (isDangerousUriOrHandler(local_attr, attr.unquoted_value)) {
                    continue;
                }
                if ((local_tag == "set" || local_tag == "animate" ||
                     local_tag == "animatetransform" || local_tag == "animatemotion") &&
                    local_attr == "attributename") {
                    const std::string decoded_target = localNameOf(
                        compactForPolicyCheck(attr.unquoted_value, /*decode_css_escapes=*/false));
                    if (decoded_target.rfind("on", 0) == 0 || decoded_target == "href" ||
                        decoded_target == "src" || decoded_target == "action" ||
                        decoded_target == "formaction") {
                        continue;
                    }
                }
                out += ' ';
                out += attr.raw_token;
            }
            if (self_closing) {
                out += " /";
            }
        }
        out += '>';
        i = p;
    }

    return out;
}

DashboardPanelResult makeFallbackError(int code, int status, const std::string& msg) {
    DashboardPanelResult res;
    res.success = false;
    res.error_code = code;
    res.http_status = status;
    res.error_message = msg;
    return res;
}

}  // namespace

std::string DashboardFallback::sanitizeSvg(const std::string& raw_svg) {
    std::string current = raw_svg;
    for (int pass = 0; pass < 16; ++pass) {
        std::string next = sanitizeSvgPass(current);
        if (next == current) {
            break;
        }
        current = std::move(next);
    }
    return current;
}

bool DashboardFallback::isTablePanel(const DashboardPanelDef& panel) {
    if (toLowerAscii(panel.kind) == "table") {
        return true;
    }
    static const std::set<std::string> kTypeKeys = {
        "type", "kind", "viz", "panel_type", "render"
    };
    for (const auto& [k, v] : panel.roles) {
        const std::string lk = toLowerAscii(k);
        const std::string lv = toLowerAscii(v);
        if (kTypeKeys.find(lk) != kTypeKeys.end() && lv == "table") {
            return true;
        }
        if (lk == "table" && (lv == "true" || lv == "1" || lv == "table")) {
            return true;
        }
        if (lv == "table" || lv == "table_column") {
            return true;
        }
    }
    return false;
}

DashboardPanelResult DashboardFallback::renderView(
    const DashboardConfig& dashboard,
    const crow::json::rvalue& args,
    const std::vector<std::string>& user_roles,
    bool mcp_auth_enabled,
    DatabaseManager& db_manager,
    std::chrono::milliseconds timeout) {
    if (!dashboard.planned) {
        return makeFallbackError(-32603, 500,
                                 "Dashboard '" + dashboard.id + "' has not been planned");
    }

    MCPAuthorizationPolicy policy;
    const auto decision = policy.authorizeRoles(
        dashboard.allowed_roles,
        "Dashboard '" + dashboard.id + "'",
        user_roles,
        mcp_auth_enabled);
    if (!decision.allowed) {
        return makeFallbackError(-32000, 403, decision.reason);
    }

    if (!args || args.t() != crow::json::type::Object) {
        return makeFallbackError(-32602, 400, "Arguments must be a JSON object");
    }
    if (args.has("sql")) {
        return makeFallbackError(-32602, 400, "Raw 'sql' arguments are not permitted");
    }

    const crow::json::rvalue* maybe_view = args.has("view") ? &args["view"] : nullptr;
    const auto vres = DashboardViewValidator::validateAndNormalize(
        dashboard, maybe_view, /*require_view=*/false);
    if (!vres.valid) {
        return makeFallbackError(vres.error_code, vres.http_status, vres.error_message);
    }

    try {
        if (!dashboard.plan.setup_sql.empty()) {
            RefuseRestrictedTemplateStatements(dashboard.plan.setup_sql);
        }
    } catch (const std::exception& e) {
        return makeFallbackError(-32000, 403, e.what());
    }

    std::vector<std::string> var_stmts;
    try {
        var_stmts = DashboardExecutor::buildSetVariableStatements(dashboard, vres.view.vars);
    } catch (const std::invalid_argument& e) {
        return makeFallbackError(-32602, 400, e.what());
    }

    const std::string view_json_str = vres.view.toJson().dump();

    auto svg_res = DashboardExecutor::withConfiguredConnection(
        dashboard,
        var_stmts,
        db_manager,
        timeout,
        [&](duckdb_connection conn, const std::atomic<bool>& timed_out) -> DashboardPanelResult {
            duckdb_prepared_statement stmt = nullptr;
            if (duckdb_prepare(conn,
                               "SELECT anofox_render_dashboard_svg(?, ?, ?) AS svg_out",
                               &stmt) != DuckDBSuccess) {
                const char* err = stmt ? duckdb_prepare_error(stmt) : nullptr;
                std::string msg = err ? err : "Failed to prepare anofox_render_dashboard_svg";
                if (stmt) {
                    duckdb_destroy_prepare(&stmt);
                }
                return makeFallbackError(-32603, 500, msg);
            }
            struct PrepGuard {
                duckdb_prepared_statement s;
                ~PrepGuard() {
                    if (s) {
                        duckdb_destroy_prepare(&s);
                    }
                }
            } prep_guard{stmt};

            if (duckdb_bind_varchar(stmt, 1, dashboard.script_sql.c_str()) != DuckDBSuccess ||
                duckdb_bind_varchar(stmt, 2, vres.view.tab.c_str()) != DuckDBSuccess ||
                duckdb_bind_varchar(stmt, 3, view_json_str.c_str()) != DuckDBSuccess) {
                return makeFallbackError(-32603, 500,
                                         "Failed to bind parameters for anofox_render_dashboard_svg");
            }

            duckdb_result res;
            if (duckdb_execute_prepared(stmt, &res) != DuckDBSuccess) {
                const char* err = duckdb_result_error(&res);
                const bool did_timeout = timed_out.load(std::memory_order_acquire);
                std::string msg = did_timeout
                                      ? "Dashboard SVG render timed out"
                                      : (err ? err : "anofox_render_dashboard_svg execution failed");
                duckdb_destroy_result(&res);
                return makeFallbackError(-32603, did_timeout ? 504 : 500, msg);
            }
            struct ResGuard {
                duckdb_result* r;
                ~ResGuard() { duckdb_destroy_result(r); }
            } res_guard{&res};

            if (duckdb_row_count(&res) == 0 || duckdb_column_count(&res) == 0 ||
                duckdb_value_is_null(&res, 0, 0)) {
                return makeFallbackError(-32603, 500,
                                         "anofox_render_dashboard_svg returned no SVG content");
            }

            char* raw = duckdb_value_varchar(&res, 0, 0);
            std::string raw_svg = raw ? std::string(raw) : std::string();
            if (raw) {
                duckdb_free(raw);
            }

            DashboardPanelResult ok;
            ok.success = true;
            ok.http_status = 200;
            ok.structured_json = sanitizeSvg(raw_svg);
            return ok;
        });

    if (!svg_res.success) {
        return svg_res;
    }

    const DashboardTabDef* active_tab = nullptr;
    for (const auto& t : dashboard.plan.tabs) {
        if (t.id == vres.view.tab) {
            active_tab = &t;
            break;
        }
    }
    if (!active_tab && !dashboard.plan.tabs.empty()) {
        active_tab = &dashboard.plan.tabs.front();
    }

    std::size_t total_table_rows = 0;
    crow::json::wvalue table_panels = crow::json::wvalue::list();
    if (active_tab) {
        std::size_t tp_idx = 0;
        for (const auto& panel : active_tab->panels) {
            if (!isTablePanel(panel)) {
                continue;
            }
            crow::json::wvalue panel_req;
            panel_req["dashboard"] = dashboard.id;
            panel_req["panel"] = panel.name;
            panel_req["view"] = vres.view.toJson();
            auto panel_args_r = crow::json::load(panel_req.dump());
            auto exec_res = DashboardExecutor::execute(
                dashboard, panel_args_r, user_roles, mcp_auth_enabled, db_manager, timeout);
            if (!exec_res.success) {
                return exec_res;
            }
            auto panel_json = crow::json::load(exec_res.structured_json);
            if (!panel_json || panel_json.t() != crow::json::type::Object) {
                return makeFallbackError(-32603, 500,
                                         "Malformed table panel response for '" + panel.name + "'");
            }
            crow::json::wvalue entry(panel_json);
            entry["name"] = panel.name;
            table_panels[tp_idx++] = std::move(entry);
            total_table_rows += exec_res.row_count;
        }
    }

    crow::json::wvalue sc;
    sc["dashboard"] = dashboard.id;
    sc["view"] = vres.view.toJson();
    sc["tab"] = vres.view.tab;
    sc["svg"] = std::move(svg_res.structured_json);
    sc["table_panels"] = std::move(table_panels);

    DashboardPanelResult out;
    out.success = true;
    out.http_status = 200;
    out.structured_json = sc.dump();
    out.row_count = total_table_rows;
    return out;
}

}  // namespace flapi
