#pragma once

#include <chrono>
#include <crow/json.h>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace flapi {

struct DashboardVarDef {
    std::string name;
    std::string type = "string";
    std::string default_value;
    bool has_default = false;
    std::vector<std::string> options;
};

struct DashboardPanelDef {
    std::string name;
    std::string title;
    std::string subtitle;
    std::string kind;
    std::string sql;
    std::map<std::string, std::string> roles;
    std::string roles_json = "{}";
};

struct DashboardTabDef {
    std::string id;
    std::string title;
    std::vector<DashboardPanelDef> panels;
};

struct DashboardLintFinding {
    std::string severity;  // "error" or "warning"
    std::string panel;
    std::string message;
};

struct DashboardPlan {
    std::string version;
    std::string title;
    std::string setup_sql;
    std::vector<DashboardTabDef> tabs;
    std::vector<DashboardVarDef> vars;

    const DashboardPanelDef* findPanel(const std::string& panel_name) const;
    bool hasTab(const std::string& tab_id) const;
};

struct DashboardConfig {
    std::string id;
    std::string source;
    std::string config_file_path;
    std::vector<std::string> connections;
    std::optional<std::vector<std::string>> allowed_roles;
    std::vector<std::string> vars_allowlist;
    std::optional<std::size_t> max_rows;
    std::optional<std::chrono::milliseconds> timeout;
    std::vector<std::string> redact_columns;

    std::string script_sql;
    DashboardPlan plan;
    bool planned = false;
    std::vector<DashboardLintFinding> lint_findings;

    std::string resourceUri() const { return "flapi://dashboards/" + id; }
    std::string uiResourceUri() const { return "ui://flapi/dashboards/" + id; }
    std::vector<DashboardVarDef> effectiveVars() const;
};

inline constexpr std::size_t kMaxModelContextBytes = 4096;

/// Strip an `embed://` scheme prefix if present.
std::string stripEmbedPrefix(std::string path);

/// Normalize a virtual/bundle key (strips `embed://`, leading `./` & `/`, trailing `/`).
std::string normalizeBundleKey(std::string path);

/// Return true when `name` is a non-empty `[A-Za-z_][A-Za-z0-9_]*` SQL identifier.
bool isValidDashboardSqlIdentifier(const std::string& name);

/// Build the JSON Schema describing the normalized view state for a dashboard.
crow::json::wvalue buildDashboardViewSchema(const DashboardConfig& dashboard);

/// Build the canonical JSON Schema + size limit for `ui/update-model-context`.
crow::json::wvalue buildDashboardModelContextSchema(const DashboardConfig& dashboard);

/// Serialize the `flapi://dashboards/<id>` describing resource JSON.
/// Exposes tabs, panels (name, title, subtitle, roles), effective vars,
/// view_schema, and model_context_schema — never raw panel SQL, setup_sql, or row data.
std::string serializeDescribingResourceJson(const DashboardConfig& dashboard);

/// Build the `dashboard_panel` tool description from the loaded dashboards
/// (dashboard ids, panel names/titles, var names — never row data or SQL).
std::string buildDashboardToolDescription(const std::vector<DashboardConfig>& dashboards);
std::string buildOpenDashboardToolDescription(const std::vector<DashboardConfig>& dashboards);
std::string buildSetDashboardViewToolDescription(const std::vector<DashboardConfig>& dashboards);
std::string buildRenderDashboardViewToolDescription(const std::vector<DashboardConfig>& dashboards);

/// Build the MCP JSON Schemas for dashboard tools.
crow::json::wvalue buildDashboardPanelInputSchema();
crow::json::wvalue buildOpenDashboardInputSchema();
crow::json::wvalue buildSetDashboardViewInputSchema();
crow::json::wvalue buildRenderDashboardViewInputSchema();

}  // namespace flapi
