#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <crow/json.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>

#include "config_manager.hpp"
#include "dashboard_config.hpp"
#include "dashboard_fallback.hpp"
#include "database_manager.hpp"
#include "external_access_policy.hpp"

using namespace flapi;

namespace {

DashboardConfig makeFallbackDashboard(bool with_table_panel = true) {
    DashboardConfig cfg;
    cfg.id = "carrier-decision";
    cfg.connections = {"ncr"};
    cfg.script_sql = "-- @vars route strategy\nSELECT 1;";
    cfg.allowed_roles = std::vector<std::string>{"planner"};
    cfg.max_rows = 100;
    cfg.redact_columns = {"margin_secret"};

    cfg.plan.version = "1.0";
    cfg.plan.title = "Carrier Decision";
    cfg.plan.setup_sql =
        "CREATE OR REPLACE TEMP TABLE _fb_shipments AS "
        "SELECT * FROM (VALUES "
        "(1, 'NordicAir', 'EU-US', 97.4, 'secret-a'), "
        "(2, 'AtlanticCo', 'EU-US', 84.1, 'secret-b'), "
        "(3, 'EuroRail', 'APAC-EU', 91.0, 'secret-c')) "
        "AS t(id, carrier, route, on_time_pct, margin_secret);";

    DashboardVarDef route_var;
    route_var.name = "route";
    route_var.type = "string";
    route_var.default_value = "EU-US";
    route_var.has_default = true;
    route_var.options = {"EU-US", "APAC-EU"};
    cfg.plan.vars.push_back(route_var);

    DashboardTabDef tab;
    tab.id = "overview";
    tab.title = "Overview";

    DashboardPanelDef chart_panel;
    chart_panel.name = "on_time_chart";
    chart_panel.title = "On-Time Chart";
    chart_panel.subtitle = "Chart panel";
    chart_panel.sql = "SELECT carrier, on_time_pct FROM _fb_shipments WHERE route = getvariable('route') ORDER BY id";
    chart_panel.roles = {{"carrier", "dimension"}, {"on_time_pct", "measure"}};
    chart_panel.roles_json = R"({"carrier":"dimension","on_time_pct":"measure"})";
    tab.panels.push_back(chart_panel);

    if (with_table_panel) {
        DashboardPanelDef table_panel;
        table_panel.name = "carrier_table";
        table_panel.title = "Carrier Table";
        table_panel.subtitle = "Detailed rows";
        table_panel.sql =
            "SELECT carrier, on_time_pct, margin_secret FROM _fb_shipments WHERE route = getvariable('route') ORDER BY id";
        table_panel.roles = {{"type", "table"}, {"carrier", "dimension"}, {"on_time_pct", "measure"}};
        table_panel.roles_json = R"({"type":"table","carrier":"dimension","on_time_pct":"measure"})";
        tab.panels.push_back(table_panel);
    }

    cfg.plan.tabs.push_back(std::move(tab));
    cfg.planned = true;
    return cfg;
}

}  // namespace

TEST_CASE("DashboardFallback: sanitizeSvg strips XSS vectors while keeping safe SVG", "[dashboards][fallback]") {
    const std::string dirty =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" onload=\"alert(1)\" onclick=evil() width=\"200\" height=\"100\">"
        "<script>alert('xss')</script>"
        "<scr<script>ipt>alert(2)</script>"
        "<iframe src=\"https://evil.example\"></iframe>"
        "<foreignObject><body><img src=x onerror=alert(3)></body></foreignObject>"
        "<a href=\"javascript:alert(4)\" xlink:href=\"data:text/html,<script>alert(5)</script>\">"
        "<rect x=\"10\" y=\"10\" width=\"80\" height=\"40\" fill=\"#2563eb\" onmouseover=\"hack()\"/>"
        "</a>"
        "<text x=\"20\" y=\"35\">NordicAir</text>"
        "</svg>";

    const std::string clean = DashboardFallback::sanitizeSvg(dirty);
    REQUIRE(clean.find("<svg") != std::string::npos);
    REQUIRE(clean.find("<rect") != std::string::npos);
    REQUIRE(clean.find("NordicAir") != std::string::npos);

    REQUIRE(clean.find("<script") == std::string::npos);
    REQUIRE(clean.find("<SCRIPT") == std::string::npos);
    REQUIRE(clean.find("<iframe") == std::string::npos);
    REQUIRE(clean.find("<foreignObject") == std::string::npos);
    REQUIRE(clean.find("onload") == std::string::npos);
    REQUIRE(clean.find("onclick") == std::string::npos);
    REQUIRE(clean.find("onmouseover") == std::string::npos);
    REQUIRE(clean.find("javascript:") == std::string::npos);
    REQUIRE(clean.find("data:text/html") == std::string::npos);

    SECTION("strips namespaced script/iframe/foreignObject/on* and animate attributeName vectors") {
        const std::string ns_xss =
            "<svg xmlns:svg=\"http://www.w3.org/2000/svg\" xmlns:xhtml=\"http://www.w3.org/1999/xhtml\">"
            "<svg:script>alert(1)</svg:script>"
            "<xhtml:iframe src=\"https://evil.example\"/>"
            "<xhtml:foreignObject><body><img src=x onerror=alert(2)></body></xhtml:foreignObject>"
            "<svg:rect x=\"0\" y=\"0\" width=\"20\" height=\"20\" svg:onclick=\"alert(3)\"/>"
            "<svg:set attributeName=\"xlink:href\" to=\"javascript:alert(4)\"/>"
            "<text x=\"5\" y=\"15\">SafeLabel</text>"
            "</svg>";
        const std::string ns_clean = DashboardFallback::sanitizeSvg(ns_xss);
        REQUIRE(ns_clean.find("SafeLabel") != std::string::npos);
        REQUIRE(ns_clean.find("script") == std::string::npos);
        REQUIRE(ns_clean.find("iframe") == std::string::npos);
        REQUIRE(ns_clean.find("foreignObject") == std::string::npos);
        REQUIRE(ns_clean.find("onclick") == std::string::npos);
        REQUIRE(ns_clean.find("attributeName") == std::string::npos);
    }

    SECTION("strips XML entity-encoded javascript/vbscript URIs and animate attributeNames") {
        const std::string ent_xss =
            "<svg xmlns=\"http://www.w3.org/2000/svg\">"
            "<a href=\"&#x6a;avascript:alert(1)\"><text>a1</text></a>"
            "<a href=\"&#106;avascript:alert(2)\"><text>a2</text></a>"
            "<a xlink:href=\"javascript&#x3a;alert(3)\"><text>a3</text></a>"
            "<set attributeName=\"&#x68;ref\" to=\"javascript:alert(4)\"/>"
            "<animateTransform attributeName=\"on&#x6c;oad\" to=\"alert(5)\"/>"
            "</svg>";
        const std::string ent_clean = DashboardFallback::sanitizeSvg(ent_xss);
        REQUIRE(ent_clean.find("a1") != std::string::npos);
        REQUIRE(ent_clean.find("href=") == std::string::npos);
        REQUIRE(ent_clean.find("attributeName=") == std::string::npos);
    }

    SECTION("strips malicious <style> payloads while keeping safe <style> rules") {
        const std::string style_xss =
            "<svg xmlns=\"http://www.w3.org/2000/svg\">"
            "<style>.bar { fill: #2563eb; }</style>"
            "<style>@import url(https://evil.example/x.css);</style>"
            "<style>.x { width: expression(alert(1)); }</style>"
            "<style>.y { background: url(\\6a avascript:alert(2)); }</style>"
            "<rect class=\"bar\" width=\"10\" height=\"10\"/>"
            "</svg>";
        const std::string style_clean = DashboardFallback::sanitizeSvg(style_xss);
        REQUIRE(style_clean.find("fill: #2563eb") != std::string::npos);
        REQUIRE(style_clean.find("@import") == std::string::npos);
        REQUIRE(style_clean.find("expression(") == std::string::npos);
        REQUIRE(style_clean.find("avascript:") == std::string::npos);
    }
}

TEST_CASE("DashboardFallback: renderView enforces RBAC, view validation, and restricted SQL policy",
          "[dashboards][fallback]") {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::random_device rd;
    const auto tmp_dir = std::filesystem::temp_directory_path() /
                         ("dash_fb_" + std::to_string(stamp) + "_" + std::to_string(rd()));
    std::filesystem::create_directories(tmp_dir / "sqls");
    {
        std::ofstream out(tmp_dir / "flapi.yaml");
        out << "project-name: dash-fb-test\n"
            << "template:\n"
            << "  path: ./sqls\n"
            << "connections:\n"
            << "  ncr:\n"
            << "    properties:\n"
            << "      database: ':memory:'\n";
    }
    struct DirCleanup {
        std::filesystem::path dir;
        ~DirCleanup() {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{tmp_dir};

    auto cm = std::make_shared<ConfigManager>(tmp_dir / "flapi.yaml");
    cm->loadConfig();
    auto db_ptr = std::make_shared<DatabaseManager>();
    db_ptr->initializeDBManagerFromConfig(cm);
    DatabaseManager& db_mgr = *db_ptr;
    auto cfg = makeFallbackDashboard(/*with_table_panel=*/true);

    // Install deterministic anofox_render_dashboard_svg macro in DuckDB
    {
        auto conn = db_mgr.getConnection();
        duckdb_result res;
        REQUIRE(duckdb_query(
                    conn,
                    "CREATE OR REPLACE MACRO anofox_render_dashboard_svg(script_sql, tab_id, view_json) AS "
                    "('<svg xmlns=\"http://www.w3.org/2000/svg\" onload=\"alert(1)\"><script>alert(9)</script>' "
                    "|| '<text data-tab=\"' || tab_id || '\">' || getvariable('route') || '</text></svg>');",
                    &res) == DuckDBSuccess);
        duckdb_destroy_result(&res);
        duckdb_disconnect(&conn);
    }

    SECTION("denies caller without allowed role") {
        auto args = crow::json::load(R"({"dashboard":"carrier-decision","view":{"tab":"overview"}})");
        auto r = DashboardFallback::renderView(cfg, args, {"viewer"}, /*mcp_auth_enabled=*/true, db_mgr);
        REQUIRE_FALSE(r.success);
        REQUIRE(r.http_status == 403);
    }

    SECTION("rejects invalid var option with -32602 / 400") {
        auto args = crow::json::load(
            R"({"dashboard":"carrier-decision","view":{"tab":"overview","vars":{"route":"MARS; DROP TABLE x"}}})");
        auto r = DashboardFallback::renderView(cfg, args, {"planner"}, /*mcp_auth_enabled=*/true, db_mgr);
        REQUIRE_FALSE(r.success);
        REQUIRE(r.error_code == -32602);
        REQUIRE(r.http_status == 400);
        REQUIRE_THAT(r.error_message, Catch::Matchers::ContainsSubstring("route"));
    }

    SECTION("refuses setup_sql violating restricted external-access policy") {
        struct PolicyReset {
            bool prev;
            PolicyReset() : prev(ExternalAccessRestricted()) {}
            ~PolicyReset() { SetExternalAccessRestricted(prev); }
        } guard;
        SetExternalAccessRestricted(true);

        auto restricted_cfg = cfg;
        restricted_cfg.plan.setup_sql = "INSTALL httpfs; SELECT 1;";
        auto args = crow::json::load(R"({"dashboard":"carrier-decision","view":{"tab":"overview"}})");
        auto r = DashboardFallback::renderView(
            restricted_cfg, args, {"planner"}, /*mcp_auth_enabled=*/true, db_mgr);
        REQUIRE_FALSE(r.success);
        REQUIRE(r.http_status == 403);
    }

    SECTION("returns sanitized SVG and redacted table_panels") {
        auto args = crow::json::load(
            R"({"dashboard":"carrier-decision","view":{"tab":"overview","vars":{"route":"APAC-EU"}}})");
        auto r = DashboardFallback::renderView(cfg, args, {"planner"}, /*mcp_auth_enabled=*/true, db_mgr);
        REQUIRE(r.success);
        auto out = crow::json::load(r.structured_json);
        REQUIRE(out);
        REQUIRE(out["dashboard"].s() == std::string("carrier-decision"));
        REQUIRE(out["tab"].s() == std::string("overview"));
        const std::string svg = out["svg"].s();
        REQUIRE(svg.find("APAC-EU") != std::string::npos);
        REQUIRE(svg.find("<script") == std::string::npos);
        REQUIRE(svg.find("onload") == std::string::npos);

        REQUIRE(out["table_panels"].size() == 1);
        const auto& tp = out["table_panels"][0];
        REQUIRE(tp["name"].s() == std::string("carrier_table"));
        REQUIRE(tp["row_count"].i() == 1);
        REQUIRE(tp["rows"][0]["carrier"].s() == std::string("EuroRail"));
        REQUIRE(tp["rows"][0]["margin_secret"].s() == std::string("<redacted>"));
    }
}
