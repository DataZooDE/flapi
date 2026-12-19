#pragma once

#include <chrono>
#include <crow/json.h>
#include <cstddef>
#include <string>
#include <vector>

#include "dashboard_config.hpp"
#include "dashboard_executor.hpp"

namespace flapi {

class DatabaseManager;

/// Server-rendered SVG fallback for Wasm-blocked MCP App hosts (#311).
class DashboardFallback {
public:
    static constexpr std::size_t kMaxSvgBytes = 2 * 1024 * 1024;

    /// Strip active/scripting elements, event handlers, and dangerous URIs from SVG markup.
    static std::string sanitizeSvg(const std::string& raw_svg);

    /// Return true when a panel represents a tabular panel to render as plain HTML.
    static bool isTablePanel(const DashboardPanelDef& panel);

    /// Execute `render_dashboard_view` for `dashboard` + `args`, returning sanitized SVG
    /// and pre-executed, redacted `table_panels` in `DashboardPanelResult::structured_json`.
    static DashboardPanelResult renderView(
        const DashboardConfig& dashboard,
        const crow::json::rvalue& args,
        const std::vector<std::string>& user_roles,
        bool mcp_auth_enabled,
        DatabaseManager& db_manager,
        std::chrono::milliseconds timeout = std::chrono::milliseconds(-1));
};

}  // namespace flapi
