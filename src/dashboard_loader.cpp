#include "dashboard_loader.hpp"

#include <crow/logging.h>
#include <algorithm>
#include <cctype>
#include <set>
#include <sstream>
#include <stdexcept>

#include "config_manager.hpp"
#include "dashboard_duckdb_raii.hpp"
#include "dashboard_view.hpp"
#include "database_manager.hpp"
#include "external_access_policy.hpp"
#include "path_utils.hpp"

namespace flapi {

std::string stripEmbedPrefix(std::string path) {
    static constexpr const char kEmbedPrefix[] = "embed://";
    if (path.rfind(kEmbedPrefix, 0) == 0) {
        path.erase(0, sizeof(kEmbedPrefix) - 1);
    }
    return path;
}

std::string normalizeBundleKey(std::string path) {
    path = stripEmbedPrefix(std::move(path));
    while (path.size() >= 2 && path[0] == '.' && path[1] == '/') {
        path.erase(0, 2);
    }
    if (!path.empty() && path.front() == '/') {
        path.erase(0, 1);
    }
    while (!path.empty() && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

bool isValidDashboardSqlIdentifier(const std::string& name) {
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

namespace {

std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool isValidDashboardId(const std::string& id) {
    if (id.empty()) {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '-' || c == '_';
    });
}

bool isPathWithinBase(const std::filesystem::path& candidate, const std::filesystem::path& base_dir) {
    if (base_dir.empty()) {
        return true;
    }
    std::error_code ec;
    const std::filesystem::path canonical_base = std::filesystem::weakly_canonical(base_dir, ec);
    if (ec) {
        return false;
    }
    const std::filesystem::path canonical_target = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) {
        return false;
    }
    const std::filesystem::path rel = canonical_target.lexically_relative(canonical_base);
    return !rel.empty() && *rel.begin() != "..";
}

std::string resolveScriptPath(const std::string& dashboard_id,
                              const std::string& source,
                              const std::filesystem::path& yaml_dir,
                              const std::filesystem::path& project_base_dir,
                              IFileProvider& file_provider) {
    if (PathSchemeUtils::IsRemotePath(source)) {
        return source;
    }
    if (source.rfind("embed://", 0) == 0) {
        return stripEmbedPrefix(source);
    }

    const bool bundled = FileProviderFactory::GetBundleContents() != nullptr;
    const std::filesystem::path src_path(source);
    auto verify_containment = [&](const std::filesystem::path& p) {
        if (!bundled && !project_base_dir.empty() && !PathSchemeUtils::IsRemotePath(project_base_dir.string())) {
            if (!isPathWithinBase(p, project_base_dir)) {
                throw std::runtime_error("Dashboard '" + dashboard_id +
                                         "' source path escapes project base directory: " + source);
            }
        }
    };

    if (src_path.is_absolute()) {
        verify_containment(src_path);
        return src_path.string();
    }

    auto try_base = [&](const std::filesystem::path& base) -> std::optional<std::string> {
        if (base.empty() && !bundled) {
            return std::nullopt;
        }
        const std::string base_str = base.string();
        if (PathSchemeUtils::IsRemotePath(base_str)) {
            std::string combined = base_str;
            if (!combined.empty() && combined.back() != '/') {
                combined += '/';
            }
            combined += source;
            return combined;
        }
        std::filesystem::path candidate = base.empty() ? src_path : (base / src_path);
        std::string candidate_str;
        if (bundled) {
            candidate_str = candidate.lexically_normal().generic_string();
        } else {
            std::error_code ec;
            auto canonical_candidate = std::filesystem::weakly_canonical(candidate, ec);
            candidate_str = ec ? candidate.string() : canonical_candidate.string();
        }
        if (file_provider.FileExists(candidate_str)) {
            verify_containment(candidate);
            return candidate_str;
        }
        return std::nullopt;
    };

    if (auto hit = try_base(yaml_dir)) {
        return *hit;
    }
    if (auto hit = try_base(project_base_dir)) {
        return *hit;
    }
    const std::filesystem::path fallback =
        (!yaml_dir.empty() ? (yaml_dir / src_path) : (project_base_dir / src_path)).lexically_normal();
    verify_containment(fallback);
    return fallback.generic_string();
}

crow::json::wvalue typedScalarJson(const std::string& type, const std::string& val_str) {
    if (type == "integer") {
        std::int64_t parsed = 0;
        if (DashboardViewValidator::parseStrictInteger(val_str, parsed)) {
            return crow::json::wvalue(parsed);
        }
    } else if (type == "number") {
        double parsed = 0.0;
        if (DashboardViewValidator::parseStrictDouble(val_str, parsed)) {
            return crow::json::wvalue(parsed);
        }
    } else if (type == "boolean") {
        if (val_str == "true" || val_str == "false") {
            return crow::json::wvalue(val_str == "true");
        }
    }
    return crow::json::wvalue(val_str);
}

bool isSupportedContractVersion(const std::string& version) {
    if (version.empty()) {
        return false;
    }
    return version == "1" || version.rfind("1.", 0) == 0;
}

std::string executeDuckDBScalar(DatabaseManager& db_manager,
                                const std::vector<std::string>& connections,
                                const std::string& sql,
                                const std::string& script_arg) {
    EndpointConfig synthetic_ep;
    synthetic_ep.connection = connections;
    std::shared_ptr<void> serialised_guard = db_manager.holdSerialisedAccess(synthetic_ep);

    DashboardDuckConnection conn(db_manager.getConnection());
    DashboardDuckPrepared stmt;
    if (duckdb_prepare(conn.get(), sql.c_str(), stmt.out()) != DuckDBSuccess) {
        const char* err = stmt ? duckdb_prepare_error(stmt.get()) : nullptr;
        throw std::runtime_error(err ? err : "failed to prepare dashboard contract query");
    }

    if (duckdb_bind_varchar_length(stmt.get(), 1, script_arg.data(), script_arg.size()) != DuckDBSuccess) {
        throw std::runtime_error("failed to bind dashboard SQL script argument");
    }

    DuckDBResult res;
    if (duckdb_execute_prepared(stmt.get(), res.get()) != DuckDBSuccess) {
        const char* err = duckdb_result_error(res.get());
        throw std::runtime_error(err ? err : "dashboard contract query failed");
    }

    if (duckdb_row_count(res.get()) == 0 || duckdb_column_count(res.get()) == 0) {
        throw std::runtime_error("dashboard contract query returned no rows");
    }
    if (duckdb_value_is_null(res.get(), 0, 0)) {
        return "";
    }
    DuckDBString raw(duckdb_value_varchar(res.get(), 0, 0));
    return raw.to_string();
}

std::string inferNormalizedPanelKind(const std::string& explicit_kind,
                                     const std::map<std::string, std::string>& roles) {
    if (!explicit_kind.empty()) {
        return toLowerAscii(explicit_kind);
    }
    static const std::set<std::string> kTypeKeys = {
        "type", "kind", "viz", "panel_type", "render"
    };
    for (const auto& [k, v] : roles) {
        const std::string lk = toLowerAscii(k);
        const std::string lv = toLowerAscii(v);
        if (kTypeKeys.find(lk) != kTypeKeys.end() && !lv.empty()) {
            return lv;
        }
        if (lk == "table" && (lv == "true" || lv == "1" || lv == "table")) {
            return "table";
        }
        if (lv == "table" || lv == "table_column") {
            return "table";
        }
    }
    return "";
}

}  // namespace

const DashboardPanelDef* DashboardPlan::findPanel(const std::string& panel_name) const {
    for (const auto& tab : tabs) {
        for (const auto& panel : tab.panels) {
            if (panel.name == panel_name) {
                return &panel;
            }
        }
    }
    return nullptr;
}

bool DashboardPlan::hasTab(const std::string& tab_id) const {
    for (const auto& tab : tabs) {
        if (tab.id == tab_id) {
            return true;
        }
    }
    return false;
}

std::vector<DashboardVarDef> DashboardConfig::effectiveVars() const {
    if (vars_allowlist.empty()) {
        return plan.vars;
    }
    std::vector<DashboardVarDef> filtered;
    for (const auto& allowed : vars_allowlist) {
        for (const auto& v : plan.vars) {
            if (v.name == allowed) {
                filtered.push_back(v);
                break;
            }
        }
    }
    return filtered;
}

crow::json::wvalue buildDashboardViewSchema(const DashboardConfig& dashboard) {
    crow::json::wvalue schema;
    schema["type"] = "object";
    schema["additionalProperties"] = false;

    crow::json::wvalue props;
    if (!dashboard.plan.tabs.empty()) {
        crow::json::wvalue tab_schema;
        tab_schema["type"] = "string";
        crow::json::wvalue tab_enum = crow::json::wvalue::list();
        for (std::size_t i = 0; i < dashboard.plan.tabs.size(); ++i) {
            tab_enum[i] = dashboard.plan.tabs[i].id;
        }
        tab_schema["enum"] = std::move(tab_enum);
        props["tab"] = std::move(tab_schema);
    }

    crow::json::wvalue vars_schema;
    vars_schema["type"] = "object";
    vars_schema["additionalProperties"] = false;
    crow::json::wvalue var_props = crow::json::wvalue::object();
    for (const auto& v : dashboard.effectiveVars()) {
        const std::string vtype = v.type.empty() ? "string" : v.type;
        crow::json::wvalue vp;
        vp["type"] = vtype;
        if (v.has_default) {
            vp["default"] = typedScalarJson(vtype, v.default_value);
        }
        if (!v.options.empty()) {
            crow::json::wvalue opts = crow::json::wvalue::list();
            for (std::size_t i = 0; i < v.options.size(); ++i) {
                opts[i] = typedScalarJson(vtype, v.options[i]);
            }
            vp["enum"] = std::move(opts);
        }
        var_props[v.name] = std::move(vp);
    }
    vars_schema["properties"] = std::move(var_props);
    props["vars"] = std::move(vars_schema);

    crow::json::wvalue sel_schema;
    sel_schema["type"] = "object";
    sel_schema["additionalProperties"] = false;
    crow::json::wvalue sel_props;
    sel_props["panel"]["type"] = "string";
    sel_props["column"]["type"] = "string";
    sel_props["values"]["type"] = "array";

    crow::json::wvalue range_obj;
    range_obj["type"] = "object";
    range_obj["additionalProperties"] = false;
    crow::json::wvalue range_obj_props;
    range_obj_props["min"] = crow::json::wvalue::object();
    range_obj_props["max"] = crow::json::wvalue::object();
    range_obj["properties"] = std::move(range_obj_props);

    crow::json::wvalue range_arr;
    range_arr["type"] = "array";
    range_arr["minItems"] = 2;
    range_arr["maxItems"] = 2;

    crow::json::wvalue range_one_of = crow::json::wvalue::list();
    range_one_of[0] = std::move(range_obj);
    range_one_of[1] = std::move(range_arr);
    sel_props["range"]["oneOf"] = std::move(range_one_of);

    sel_schema["properties"] = std::move(sel_props);
    props["selection"] = std::move(sel_schema);

    schema["properties"] = std::move(props);
    return schema;
}

crow::json::wvalue buildDashboardModelContextSchema(const DashboardConfig& dashboard) {
    crow::json::wvalue schema;
    schema["max_bytes"] = static_cast<std::int64_t>(kMaxModelContextBytes);
    schema["type"] = "object";
    schema["additionalProperties"] = false;

    crow::json::wvalue req = crow::json::wvalue::list();
    req[0] = "dashboard";
    req[1] = "view";
    req[2] = "visible_panels";
    schema["required"] = std::move(req);

    crow::json::wvalue props;
    props["dashboard"]["type"] = "string";
    props["dashboard"]["const"] = dashboard.id;
    props["view"] = buildDashboardViewSchema(dashboard);

    crow::json::wvalue vp_item_props;
    vp_item_props["name"]["type"] = "string";
    vp_item_props["title"]["type"] = "string";
    vp_item_props["headline"]["type"] = "string";
    vp_item_props["headline"]["maxLength"] = 240;

    crow::json::wvalue vp_item_req = crow::json::wvalue::list();
    vp_item_req[0] = "name";
    vp_item_req[1] = "title";

    crow::json::wvalue vp_items;
    vp_items["type"] = "object";
    vp_items["additionalProperties"] = false;
    vp_items["required"] = std::move(vp_item_req);
    vp_items["properties"] = std::move(vp_item_props);

    crow::json::wvalue vp;
    vp["type"] = "array";
    vp["items"] = std::move(vp_items);
    props["visible_panels"] = std::move(vp);

    schema["properties"] = std::move(props);
    return schema;
}

std::string serializeDescribingResourceJson(const DashboardConfig& dashboard) {
    crow::json::wvalue doc;
    doc["id"] = dashboard.id;

    crow::json::wvalue tabs = crow::json::wvalue::list();
    for (std::size_t ti = 0; ti < dashboard.plan.tabs.size(); ++ti) {
        const auto& tab = dashboard.plan.tabs[ti];
        crow::json::wvalue tab_json;
        tab_json["id"] = tab.id;
        tab_json["title"] = tab.title;
        crow::json::wvalue panels = crow::json::wvalue::list();
        for (std::size_t pi = 0; pi < tab.panels.size(); ++pi) {
            const auto& panel = tab.panels[pi];
            crow::json::wvalue pj;
            pj["name"] = panel.name;
            pj["title"] = panel.title;
            pj["subtitle"] = panel.subtitle;
            if (!panel.kind.empty()) {
                pj["kind"] = panel.kind;
            }
            auto roles_r = crow::json::load(panel.roles_json);
            pj["roles"] = (roles_r && roles_r.t() == crow::json::type::Object)
                              ? crow::json::wvalue(roles_r)
                              : crow::json::wvalue::object();
            panels[pi] = std::move(pj);
        }
        tab_json["panels"] = std::move(panels);
        tabs[ti] = std::move(tab_json);
    }
    doc["tabs"] = std::move(tabs);

    const auto vars_list = dashboard.effectiveVars();
    crow::json::wvalue vars_json = crow::json::wvalue::list();
    for (std::size_t vi = 0; vi < vars_list.size(); ++vi) {
        const auto& v = vars_list[vi];
        const std::string vtype = v.type.empty() ? "string" : v.type;
        crow::json::wvalue vj;
        vj["name"] = v.name;
        vj["type"] = vtype;
        if (v.has_default) {
            vj["default"] = typedScalarJson(vtype, v.default_value);
        }
        crow::json::wvalue opts = crow::json::wvalue::list();
        for (std::size_t oi = 0; oi < v.options.size(); ++oi) {
            opts[oi] = typedScalarJson(vtype, v.options[oi]);
        }
        vj["options"] = std::move(opts);
        vars_json[vi] = std::move(vj);
    }
    doc["vars"] = std::move(vars_json);
    doc["view_schema"] = buildDashboardViewSchema(dashboard);
    doc["model_context_schema"] = buildDashboardModelContextSchema(dashboard);
    return doc.dump();
}

namespace {

std::string buildDashboardListSuffix(const std::vector<DashboardConfig>& dashboards) {
    std::ostringstream oss;
    oss << "Available dashboards: ";
    for (std::size_t i = 0; i < dashboards.size(); ++i) {
        if (i > 0) {
            oss << "; ";
        }
        const auto& d = dashboards[i];
        oss << d.id << " (tabs: ";
        for (std::size_t ti = 0; ti < d.plan.tabs.size(); ++ti) {
            if (ti > 0) {
                oss << ", ";
            }
            oss << d.plan.tabs[ti].id;
        }
        if (d.plan.tabs.empty()) {
            oss << "none";
        }
        oss << "; panels: ";
        bool first_panel = true;
        for (const auto& tab : d.plan.tabs) {
            for (const auto& p : tab.panels) {
                if (!first_panel) {
                    oss << ", ";
                }
                first_panel = false;
                oss << p.name;
                if (!p.title.empty() && p.title != p.name) {
                    oss << " [" << p.title << "]";
                }
            }
        }
        if (first_panel) {
            oss << "none";
        }
        const auto vars = d.effectiveVars();
        if (!vars.empty()) {
            oss << "; vars: ";
            for (std::size_t vi = 0; vi < vars.size(); ++vi) {
                if (vi > 0) {
                    oss << ", ";
                }
                oss << vars[vi].name;
            }
        }
        oss << ")";
    }
    oss << ". Read flapi://dashboards/<id> for full tab/panel/variable/model-context schemas.";
    return oss.str();
}

std::string buildCompactDashboardIdSuffix(const std::vector<DashboardConfig>& dashboards) {
    std::ostringstream oss;
    oss << "Dashboards: ";
    for (std::size_t i = 0; i < dashboards.size(); ++i) {
        if (i > 0) {
            oss << ", ";
        }
        oss << dashboards[i].id;
    }
    oss << ". See dashboard_panel or flapi://dashboards/<id> for tabs, panels, and variable schemas.";
    return oss.str();
}

crow::json::wvalue buildSharedViewPropSchema() {
    crow::json::wvalue view_prop;
    view_prop["type"] = "object";
    view_prop["additionalProperties"] = false;
    view_prop["description"] = "Shared dashboard view state (tab, vars, selection)";
    crow::json::wvalue view_props;
    view_props["tab"]["type"] = "string";
    view_props["vars"]["type"] = "object";
    view_props["selection"]["type"] = "object";
    view_prop["properties"] = std::move(view_props);
    return view_prop;
}

}  // namespace

std::string buildDashboardToolDescription(const std::vector<DashboardConfig>& dashboards) {
    return "Read data rows and column role metadata from a configured dashboard panel. " +
           buildDashboardListSuffix(dashboards);
}

std::string buildOpenDashboardToolDescription(const std::vector<DashboardConfig>& dashboards) {
    return "Open an interactive dashboard with normalized view state (attached ui:// resource when supported). " +
           buildCompactDashboardIdSuffix(dashboards);
}

std::string buildSetDashboardViewToolDescription(const std::vector<DashboardConfig>& dashboards) {
    return "Validate and apply a stateless dashboard view update (tab, vars, selection). " +
           buildCompactDashboardIdSuffix(dashboards);
}

std::string buildRenderDashboardViewToolDescription(const std::vector<DashboardConfig>& dashboards) {
    return "Render a server-side sanitized SVG chart view and table panels for Wasm-blocked hosts. " +
           buildCompactDashboardIdSuffix(dashboards);
}

crow::json::wvalue buildDashboardPanelInputSchema() {
    crow::json::wvalue schema;
    schema["type"] = "object";
    schema["additionalProperties"] = false;

    crow::json::wvalue props;
    crow::json::wvalue dash_prop;
    dash_prop["type"] = "string";
    dash_prop["description"] = "Configured dashboard id";
    props["dashboard"] = std::move(dash_prop);

    crow::json::wvalue panel_prop;
    panel_prop["type"] = "string";
    panel_prop["description"] = "Panel name within the dashboard";
    props["panel"] = std::move(panel_prop);

    props["view"] = buildSharedViewPropSchema();

    crow::json::wvalue page_prop;
    page_prop["type"] = "object";
    page_prop["additionalProperties"] = false;
    page_prop["description"] = "Optional pagination (limit, offset)";
    crow::json::wvalue page_props;
    page_props["limit"]["type"] = "integer";
    page_props["limit"]["minimum"] = 1;
    page_props["offset"]["type"] = "integer";
    page_props["offset"]["minimum"] = 0;
    page_prop["properties"] = std::move(page_props);
    props["page"] = std::move(page_prop);

    schema["properties"] = std::move(props);
    crow::json::wvalue req = crow::json::wvalue::list();
    req[0] = "dashboard";
    req[1] = "panel";
    schema["required"] = std::move(req);
    return schema;
}

crow::json::wvalue buildOpenDashboardInputSchema() {
    crow::json::wvalue schema;
    schema["type"] = "object";
    schema["additionalProperties"] = false;
    crow::json::wvalue props;
    props["dashboard"]["type"] = "string";
    props["dashboard"]["description"] = "Configured dashboard id";
    props["view"] = buildSharedViewPropSchema();
    schema["properties"] = std::move(props);
    crow::json::wvalue req = crow::json::wvalue::list();
    req[0] = "dashboard";
    schema["required"] = std::move(req);
    return schema;
}

crow::json::wvalue buildSetDashboardViewInputSchema() {
    crow::json::wvalue schema;
    schema["type"] = "object";
    schema["additionalProperties"] = false;
    crow::json::wvalue props;
    props["dashboard"]["type"] = "string";
    props["dashboard"]["description"] = "Configured dashboard id";
    props["view"] = buildSharedViewPropSchema();
    schema["properties"] = std::move(props);
    crow::json::wvalue req = crow::json::wvalue::list();
    req[0] = "dashboard";
    req[1] = "view";
    schema["required"] = std::move(req);
    return schema;
}

crow::json::wvalue buildRenderDashboardViewInputSchema() {
    return buildOpenDashboardInputSchema();
}

bool DashboardLoader::isDashboardYaml(const YAML::Node& node) {
    return node && node.IsMap() && node["dashboard"] && node["dashboard"].IsDefined();
}

DashboardConfig DashboardLoader::parseFromFile(const std::string& yaml_file_path,
                                               const std::filesystem::path& project_base_dir,
                                               ExtendedYamlParser& yaml_parser,
                                               IFileProvider& file_provider) {
    auto parse_result = yaml_parser.parseFile(yaml_file_path);
    if (!parse_result.success) {
        throw std::runtime_error("Failed to parse dashboard YAML '" + yaml_file_path + "': " +
                                 parse_result.error_message);
    }
    std::filesystem::path yaml_dir = std::filesystem::path(yaml_file_path).parent_path();
    if (PathSchemeUtils::IsRemotePath(yaml_file_path)) {
        const std::string no_query = PathSchemeUtils::StripQuery(yaml_file_path);
        const auto slash = no_query.find_last_of('/');
        yaml_dir = no_query.substr(0, slash == std::string::npos ? 0 : slash) +
                   yaml_file_path.substr(no_query.size());
    }
    return parseFromYaml(parse_result.node, yaml_dir, project_base_dir, yaml_file_path, file_provider);
}

DashboardConfig DashboardLoader::parseFromYaml(const YAML::Node& root,
                                               const std::filesystem::path& yaml_dir,
                                               const std::filesystem::path& project_base_dir,
                                               const std::string& config_file_path,
                                               IFileProvider& file_provider) {
    if (!isDashboardYaml(root)) {
        throw std::runtime_error("Missing top-level 'dashboard' block in '" + config_file_path + "'");
    }

    static const std::set<std::string> kKnownTopKeys = {"dashboard"};
    for (const auto& entry : root) {
        const std::string k = entry.first.IsScalar() ? entry.first.Scalar() : "<non-scalar>";
        if (kKnownTopKeys.find(k) == kKnownTopKeys.end()) {
            throw std::runtime_error("Unknown top-level key '" + k + "' in dashboard config '" +
                                     config_file_path + "'");
        }
    }

    const YAML::Node d = root["dashboard"];
    if (!d.IsMap()) {
        throw std::runtime_error("'dashboard' block must be a map in '" + config_file_path + "'");
    }

    static const std::set<std::string> kKnownDashKeys = {
        "id", "source", "connection", "allowed-roles", "vars", "max-rows", "timeout-s", "redact-columns"
    };
    for (const auto& entry : d) {
        const std::string k = entry.first.IsScalar() ? entry.first.Scalar() : "<non-scalar>";
        if (kKnownDashKeys.find(k) == kKnownDashKeys.end()) {
            throw std::runtime_error("Unknown key 'dashboard." + k + "' in '" + config_file_path + "'");
        }
    }

    DashboardConfig cfg;
    cfg.config_file_path = config_file_path;

    if (!d["id"] || !d["id"].IsScalar()) {
        throw std::runtime_error("Dashboard config '" + config_file_path + "' must define scalar 'dashboard.id'");
    }
    cfg.id = d["id"].as<std::string>();
    if (!isValidDashboardId(cfg.id)) {
        throw std::runtime_error("Invalid dashboard.id '" + cfg.id + "' in '" + config_file_path +
                                 "' (use letters, digits, '-' or '_')");
    }

    if (!d["source"] || !d["source"].IsScalar()) {
        throw std::runtime_error("Dashboard '" + cfg.id + "' must define scalar 'dashboard.source'");
    }
    cfg.source = d["source"].as<std::string>();
    if (cfg.source.empty()) {
        throw std::runtime_error("Dashboard '" + cfg.id + "' has empty 'dashboard.source'");
    }

    if (!d["connection"]) {
        throw std::runtime_error("Dashboard '" + cfg.id + "' must define 'dashboard.connection'");
    }
    if (d["connection"].IsScalar()) {
        cfg.connections.push_back(d["connection"].as<std::string>());
    } else if (d["connection"].IsSequence()) {
        for (const auto& c : d["connection"]) {
            if (!c.IsScalar()) {
                throw std::runtime_error("Dashboard '" + cfg.id + "' connection entry must be a string");
            }
            cfg.connections.push_back(c.as<std::string>());
        }
    } else {
        throw std::runtime_error("Dashboard '" + cfg.id + "' connection must be a string or sequence");
    }
    if (cfg.connections.empty()) {
        throw std::runtime_error("Dashboard '" + cfg.id + "' must specify at least one connection");
    }

    if (d["allowed-roles"]) {
        if (!d["allowed-roles"].IsSequence()) {
            throw std::runtime_error("Dashboard '" + cfg.id + "' allowed-roles must be a sequence");
        }
        std::vector<std::string> roles;
        for (const auto& r : d["allowed-roles"]) {
            if (!r.IsScalar()) {
                throw std::runtime_error("Dashboard '" + cfg.id + "' allowed-roles entries must be strings");
            }
            roles.push_back(r.as<std::string>());
        }
        cfg.allowed_roles = std::move(roles);
    }

    if (d["vars"]) {
        if (!d["vars"].IsSequence()) {
            throw std::runtime_error("Dashboard '" + cfg.id + "' vars must be a sequence");
        }
        for (const auto& v : d["vars"]) {
            if (!v.IsScalar()) {
                throw std::runtime_error("Dashboard '" + cfg.id + "' vars entries must be strings");
            }
            cfg.vars_allowlist.push_back(v.as<std::string>());
        }
    }

    if (d["max-rows"]) {
        if (!d["max-rows"].IsScalar()) {
            throw std::runtime_error("Dashboard '" + cfg.id + "' max-rows must be an integer >= 1");
        }
        std::int64_t mr = 0;
        if (!DashboardViewValidator::parseStrictInteger(d["max-rows"].Scalar(), mr) || mr < 1) {
            throw std::runtime_error("Dashboard '" + cfg.id + "' max-rows must be an integer >= 1 (got '" +
                                     d["max-rows"].Scalar() + "')");
        }
        cfg.max_rows = static_cast<std::size_t>(mr);
    }

    if (d["timeout-s"]) {
        if (!d["timeout-s"].IsScalar()) {
            throw std::runtime_error("Dashboard '" + cfg.id + "' timeout-s must be an integer >= 1");
        }
        std::int64_t ts = 0;
        if (!DashboardViewValidator::parseStrictInteger(d["timeout-s"].Scalar(), ts) || ts < 1 || ts > 3600) {
            throw std::runtime_error("Dashboard '" + cfg.id + "' timeout-s must be between 1 and 3600 seconds (got '" +
                                     d["timeout-s"].Scalar() + "')");
        }
        cfg.timeout = std::chrono::seconds(ts);
    }

    if (d["redact-columns"]) {
        if (!d["redact-columns"].IsSequence()) {
            throw std::runtime_error("Dashboard '" + cfg.id + "' redact-columns must be a sequence");
        }
        for (const auto& col : d["redact-columns"]) {
            if (!col.IsScalar()) {
                throw std::runtime_error("Dashboard '" + cfg.id + "' redact-columns entries must be strings");
            }
            cfg.redact_columns.push_back(col.as<std::string>());
        }
    }

    const std::string resolved_source =
        resolveScriptPath(cfg.id, cfg.source, yaml_dir, project_base_dir, file_provider);
    if (!PathSchemeUtils::IsRemotePath(resolved_source) && !file_provider.FileExists(resolved_source)) {
        throw std::runtime_error("Dashboard '" + cfg.id + "' script file not found: " + resolved_source);
    }
    cfg.script_sql = file_provider.ReadFile(resolved_source);
    return cfg;
}

void DashboardLoader::planAndLint(DashboardConfig& dashboard, const SqlScalarQueryFn& query_fn) {
    dashboard.lint_findings.clear();
    dashboard.planned = false;
    dashboard.plan = DashboardPlan{};

    // 1. Lint phase (`anofox_lint_dashboard`)
    const std::string lint_raw = query_fn("SELECT anofox_lint_dashboard(?) AS lint_json", dashboard.script_sql);
    if (!lint_raw.empty()) {
        auto lint_json = crow::json::load(lint_raw);
        if (!lint_json || lint_json.t() != crow::json::type::List) {
            throw std::runtime_error("Dashboard '" + dashboard.id +
                                     "' lint contract returned invalid JSON (expected array)");
        }
        std::vector<std::string> error_msgs;
        for (const auto& item : lint_json) {
            if (item.t() != crow::json::type::Object) {
                continue;
            }
            DashboardLintFinding finding;
            finding.severity = item.has("severity") && item["severity"].t() == crow::json::type::String
                                   ? std::string(item["severity"].s())
                                   : std::string("warning");
            finding.panel = item.has("panel") && item["panel"].t() == crow::json::type::String
                                ? std::string(item["panel"].s())
                                : std::string();
            finding.message = item.has("message") && item["message"].t() == crow::json::type::String
                                  ? std::string(item["message"].s())
                                  : std::string("unspecified lint issue");
            dashboard.lint_findings.push_back(finding);

            if (finding.severity == "error") {
                std::string desc = "Dashboard '" + dashboard.id + "'";
                if (!finding.panel.empty()) {
                    desc += " panel '" + finding.panel + "'";
                }
                desc += ": " + finding.message;
                error_msgs.push_back(desc);
            } else {
                CROW_LOG_WARNING << "Dashboard '" << dashboard.id << "' lint warning"
                                 << (finding.panel.empty() ? "" : " (panel '" + finding.panel + "')")
                                 << ": " << finding.message;
            }
        }
        if (!error_msgs.empty()) {
            std::string combined;
            for (std::size_t i = 0; i < error_msgs.size(); ++i) {
                if (i > 0) {
                    combined += "; ";
                }
                combined += error_msgs[i];
            }
            throw std::runtime_error(combined);
        }
    }

    // 2. Plan phase (`anofox_plan_dashboard`)
    const std::string plan_raw = query_fn("SELECT anofox_plan_dashboard(?) AS plan_json", dashboard.script_sql);
    auto plan_json = crow::json::load(plan_raw);
    if (!plan_json || plan_json.t() != crow::json::type::Object) {
        throw std::runtime_error("Dashboard '" + dashboard.id +
                                 "' plan contract returned invalid JSON (expected object)");
    }

    DashboardPlan plan;
    plan.version = plan_json.has("version") && plan_json["version"].t() == crow::json::type::String
                       ? std::string(plan_json["version"].s())
                       : std::string();
    if (!isSupportedContractVersion(plan.version)) {
        throw std::runtime_error("Dashboard '" + dashboard.id +
                                 "' returned unsupported plan contract version '" + plan.version + "'");
    }

    if (plan_json.has("title") && plan_json["title"].t() == crow::json::type::String) {
        plan.title = std::string(plan_json["title"].s());
    }

    if (plan_json.has("setup_sql") && plan_json["setup_sql"].t() == crow::json::type::String) {
        plan.setup_sql = std::string(plan_json["setup_sql"].s());
        if (!plan.setup_sql.empty()) {
            RefuseRestrictedTemplateStatements(plan.setup_sql);
        }
    }

    if (!plan_json.has("tabs") || plan_json["tabs"].t() != crow::json::type::List) {
        throw std::runtime_error("Dashboard '" + dashboard.id + "' plan missing 'tabs' array");
    }
    std::set<std::string> seen_tab_ids;
    std::set<std::string> seen_panel_names;
    for (const auto& tab_node : plan_json["tabs"]) {
        if (tab_node.t() != crow::json::type::Object) {
            continue;
        }
        DashboardTabDef tab;
        if (tab_node.has("id") && tab_node["id"].t() == crow::json::type::String) {
            tab.id = std::string(tab_node["id"].s());
        }
        if (tab.id.empty()) {
            throw std::runtime_error("Dashboard '" + dashboard.id + "' contains a tab with empty id");
        }
        if (!seen_tab_ids.insert(tab.id).second) {
            throw std::runtime_error("Dashboard '" + dashboard.id + "' contains duplicate tab id '" + tab.id + "'");
        }
        if (tab_node.has("title") && tab_node["title"].t() == crow::json::type::String) {
            tab.title = std::string(tab_node["title"].s());
        }
        if (tab_node.has("panels") && tab_node["panels"].t() == crow::json::type::List) {
            for (const auto& pnode : tab_node["panels"]) {
                if (pnode.t() != crow::json::type::Object) {
                    continue;
                }
                DashboardPanelDef panel;
                if (pnode.has("name") && pnode["name"].t() == crow::json::type::String) {
                    panel.name = std::string(pnode["name"].s());
                }
                if (panel.name.empty()) {
                    throw std::runtime_error("Dashboard '" + dashboard.id + "' contains a panel with empty name");
                }
                if (!seen_panel_names.insert(panel.name).second) {
                    throw std::runtime_error("Dashboard '" + dashboard.id + "' contains duplicate panel name '" +
                                             panel.name + "'");
                }
                if (pnode.has("title") && pnode["title"].t() == crow::json::type::String) {
                    panel.title = std::string(pnode["title"].s());
                }
                if (pnode.has("subtitle") && pnode["subtitle"].t() == crow::json::type::String) {
                    panel.subtitle = std::string(pnode["subtitle"].s());
                }
                std::string raw_kind;
                for (const char* kind_key : {"type", "kind", "viz", "panel_type", "render"}) {
                    if (pnode.has(kind_key) && pnode[kind_key].t() == crow::json::type::String) {
                        raw_kind = std::string(pnode[kind_key].s());
                        break;
                    }
                }
                if (pnode.has("sql") && pnode["sql"].t() == crow::json::type::String) {
                    panel.sql = std::string(pnode["sql"].s());
                }
                if (panel.sql.empty()) {
                    throw std::runtime_error("Dashboard '" + dashboard.id + "' panel '" + panel.name +
                                             "' has empty SQL");
                }
                RefuseRestrictedTemplateStatements(panel.sql);
                if (pnode.has("roles") && pnode["roles"].t() == crow::json::type::Object) {
                    panel.roles_json = crow::json::wvalue(pnode["roles"]).dump();
                    for (const auto& child : pnode["roles"]) {
                        if (child.t() == crow::json::type::String) {
                            panel.roles.emplace(std::string(child.key()), std::string(child.s()));
                        }
                    }
                }
                panel.kind = inferNormalizedPanelKind(raw_kind, panel.roles);
                tab.panels.push_back(std::move(panel));
            }
        }
        plan.tabs.push_back(std::move(tab));
    }

    static const std::set<std::string> kSupportedVarTypes = {"string", "integer", "number", "boolean"};
    std::set<std::string> seen_var_names;
    if (plan_json.has("vars") && plan_json["vars"].t() == crow::json::type::List) {
        for (const auto& vnode : plan_json["vars"]) {
            if (vnode.t() != crow::json::type::Object) {
                continue;
            }
            DashboardVarDef var;
            if (vnode.has("name") && vnode["name"].t() == crow::json::type::String) {
                var.name = std::string(vnode["name"].s());
            }
            if (!isValidDashboardSqlIdentifier(var.name)) {
                throw std::runtime_error("Dashboard '" + dashboard.id + "' declares invalid variable name '" +
                                         var.name + "'");
            }
            if (!seen_var_names.insert(var.name).second) {
                throw std::runtime_error("Dashboard '" + dashboard.id + "' declares duplicate variable '" +
                                         var.name + "'");
            }
            if (vnode.has("type")) {
                if (vnode["type"].t() != crow::json::type::String) {
                    throw std::runtime_error("Dashboard '" + dashboard.id + "' variable '" + var.name +
                                             "' has non-string type");
                }
                var.type = std::string(vnode["type"].s());
                if (kSupportedVarTypes.find(var.type) == kSupportedVarTypes.end()) {
                    throw std::runtime_error("Dashboard '" + dashboard.id + "' variable '" + var.name +
                                             "' has unsupported type '" + var.type + "'");
                }
            }
            if (vnode.has("options")) {
                if (vnode["options"].t() != crow::json::type::List) {
                    throw std::runtime_error("Dashboard '" + dashboard.id + "' variable '" + var.name +
                                             "' options must be an array");
                }
                for (const auto& opt : vnode["options"]) {
                    bool ok = false;
                    const std::string opt_str = DashboardViewValidator::scalarValueToString(opt, ok);
                    if (!ok) {
                        throw std::runtime_error("Dashboard '" + dashboard.id + "' variable '" + var.name +
                                                 "' options must contain scalars only");
                    }
                    var.options.push_back(opt_str);
                }
            }
            if (vnode.has("default") && vnode["default"].t() != crow::json::type::Null) {
                bool ok = false;
                const std::string def_str = DashboardViewValidator::scalarValueToString(vnode["default"], ok);
                if (!ok) {
                    throw std::runtime_error("Dashboard '" + dashboard.id + "' variable '" + var.name +
                                             "' default must be a scalar");
                }
                if (var.type == "integer") {
                    std::int64_t parsed = 0;
                    if (!DashboardViewValidator::parseStrictInteger(def_str, parsed)) {
                        throw std::runtime_error("Dashboard '" + dashboard.id + "' variable '" + var.name +
                                                 "' default must be an integer");
                    }
                } else if (var.type == "number") {
                    double parsed = 0.0;
                    if (!DashboardViewValidator::parseStrictDouble(def_str, parsed)) {
                        throw std::runtime_error("Dashboard '" + dashboard.id + "' variable '" + var.name +
                                                 "' default must be a number");
                    }
                } else if (var.type == "boolean" && def_str != "true" && def_str != "false") {
                    throw std::runtime_error("Dashboard '" + dashboard.id + "' variable '" + var.name +
                                             "' default must be a boolean");
                }
                var.default_value = def_str;
                var.has_default = true;
            }
            plan.vars.push_back(std::move(var));
        }
    }

    // Verify every allowlisted var in `dashboard.vars` exists in the script plan.
    for (const auto& allowed : dashboard.vars_allowlist) {
        const bool found = std::any_of(plan.vars.begin(), plan.vars.end(),
                                       [&](const DashboardVarDef& v) { return v.name == allowed; });
        if (!found) {
            throw std::runtime_error("Dashboard '" + dashboard.id + "' references unknown var '" + allowed +
                                     "' in dashboard.vars");
        }
    }

    dashboard.plan = std::move(plan);
    dashboard.planned = true;
}

void DashboardLoader::planAndLint(DashboardConfig& dashboard, DatabaseManager& db_manager) {
    planAndLint(dashboard, [&](const std::string& sql, const std::string& arg) {
        return executeDuckDBScalar(db_manager, dashboard.connections, sql, arg);
    });
}

std::vector<std::string> DashboardLoader::planAndLintAll(std::vector<DashboardConfig>& dashboards,
                                                         DatabaseManager& db_manager,
                                                         bool collect_errors) {
    std::vector<std::string> errors;
    for (auto& dash : dashboards) {
        try {
            planAndLint(dash, db_manager);
        } catch (const std::exception& e) {
            if (!collect_errors) {
                throw;
            }
            errors.emplace_back(e.what());
        }
    }
    return errors;
}

}  // namespace flapi
