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

    SECTION("V-01: blocks HTML5 foreign-content breakout inside <style> and <x:style>") {
        const std::string style_breakout =
            "<svg xmlns=\"http://www.w3.org/2000/svg\">"
            "<style><img src=x onerror=alert(1)></style>"
            "<x:style><img src=y onerror=alert(2)></x:style>"
            "<text>SafeAfterStyle</text>"
            "</svg>";
        const std::string clean_out = DashboardFallback::sanitizeSvg(style_breakout);
        REQUIRE(clean_out.find("SafeAfterStyle") != std::string::npos);
        REQUIRE(clean_out.find("<img") == std::string::npos);
        REQUIRE(clean_out.find("onerror") == std::string::npos);
    }

    SECTION("V-01: decodes numeric XML entities with >16 leading zeros") {
        const std::string lz_xss =
            "<svg xmlns=\"http://www.w3.org/2000/svg\">"
            "<a href=\"&#x00000000000000006a;avascript:alert(1)\"><text>LinkText</text></a>"
            "<set attributeName=\"&#x000000000000000068;ref\" to=\"javascript:alert(2)\"/>"
            "</svg>";
        const std::string lz_clean = DashboardFallback::sanitizeSvg(lz_xss);
        REQUIRE(lz_clean.find("LinkText") != std::string::npos);
        REQUIRE(lz_clean.find("href=") == std::string::npos);
        REQUIRE(lz_clean.find("attributeName") == std::string::npos);
    }

    SECTION("V-01: rejects dangerous data: MIME types while allowing safe raster image data URIs") {
        const std::string data_xss =
            "<svg xmlns=\"http://www.w3.org/2000/svg\">"
            "<a href=\"data:application/xhtml+xml,<script>alert(1)</script>\"><text>X1</text></a>"
            "<a href=\"data:text/xml,<script>alert(2)</script>\"><text>X2</text></a>"
            "<a href=\"data:application/xml,<svg/>\"><text>X3</text></a>"
            "<style>.x{background:url(data:application/xhtml+xml,evil)}</style>"
            "<image href=\"data:image/png;base64,AAAA\"/>"
            "</svg>";
        const std::string data_clean = DashboardFallback::sanitizeSvg(data_xss);
        REQUIRE(data_clean.find("X1") != std::string::npos);
        REQUIRE(data_clean.find("data:application/xhtml+xml") == std::string::npos);
        REQUIRE(data_clean.find("data:text/xml") == std::string::npos);
        REQUIRE(data_clean.find("data:application/xml") == std::string::npos);
        REQUIRE(data_clean.find("data:image/png;base64,AAAA") != std::string::npos);
    }

    SECTION("V-07: rejects oversized SVG inputs before multi-pass copies") {
        const std::string huge_svg = "<svg xmlns=\"http://www.w3.org/2000/svg\">" +
                                     std::string(3 * 1024 * 1024, 'a') + "</svg>";
        REQUIRE(DashboardFallback::sanitizeSvg(huge_svg).empty());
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
        REQUIRE(r.error_code == -32603);
        REQUIRE(r.http_status == 500);
    }

    SECTION("V-04: refuses panel SQL and script_sql violating restricted external-access policy") {
        struct PolicyReset {
            bool prev;
            PolicyReset() : prev(ExternalAccessRestricted()) {}
            ~PolicyReset() { SetExternalAccessRestricted(prev); }
        } guard;
        SetExternalAccessRestricted(true);

        auto bad_panel_cfg = cfg;
        bad_panel_cfg.plan.tabs[0].panels[0].sql = "CREATE SECRET s (TYPE s3); SELECT 1";
        auto args = crow::json::load(R"({"dashboard":"carrier-decision","view":{"tab":"overview"}})");
        auto r1 = DashboardFallback::renderView(
            bad_panel_cfg, args, {"planner"}, /*mcp_auth_enabled=*/true, db_mgr);
        REQUIRE_FALSE(r1.success);
        REQUIRE(r1.error_code == -32603);
        REQUIRE(r1.http_status == 500);

        auto bad_script_cfg = cfg;
        bad_script_cfg.script_sql = "INSTALL httpfs; SELECT 1;";
        auto r2 = DashboardFallback::renderView(
            bad_script_cfg, args, {"planner"}, /*mcp_auth_enabled=*/true, db_mgr);
        REQUIRE_FALSE(r2.success);
        REQUIRE(r2.error_code == -32603);
        REQUIRE(r2.http_status == 500);
    }

    SECTION("V-07: reuses a single configured connection and setup_sql across SVG and table panels") {
        {
            auto conn = db_mgr.getConnection();
            duckdb_result res;
            REQUIRE(duckdb_query(conn, "CREATE OR REPLACE SEQUENCE _fb_setup_seq START 1;", &res) == DuckDBSuccess);
            duckdb_destroy_result(&res);
            duckdb_disconnect(&conn);
        }
        auto single_conn_cfg = cfg;
        single_conn_cfg.plan.setup_sql =
            cfg.plan.setup_sql + " CREATE OR REPLACE TEMP TABLE _seq_tick AS SELECT nextval('_fb_setup_seq') AS tick;";
        // Add a second table panel on the same tab so 3 total queries execute (1 SVG + 2 tables)
        DashboardPanelDef table2 = single_conn_cfg.plan.tabs[0].panels[1];
        table2.name = "carrier_table_2";
        single_conn_cfg.plan.tabs[0].panels.push_back(table2);

        auto args = crow::json::load(R"({"dashboard":"carrier-decision","view":{"tab":"overview"}})");
        auto r = DashboardFallback::renderView(
            single_conn_cfg, args, {"planner"}, /*mcp_auth_enabled=*/true, db_mgr);
        REQUIRE(r.success);

        auto conn = db_mgr.getConnection();
        duckdb_result res;
        REQUIRE(duckdb_query(conn, "SELECT currval('_fb_setup_seq');", &res) == DuckDBSuccess);
        const int64_t ticks = duckdb_value_int64(&res, 0, 0);
        duckdb_destroy_result(&res);
        duckdb_disconnect(&conn);
        REQUIRE(ticks == 1);
    }

    SECTION("V-09: sanitizes raw DuckDB runtime errors instead of leaking internal table/column names") {
        auto err_cfg = cfg;
        err_cfg.plan.tabs[0].panels[1].sql = "SELECT secret_internal_col FROM missing_private_tbl_xyz";
        auto args = crow::json::load(R"({"dashboard":"carrier-decision","view":{"tab":"overview"}})");
        auto r = DashboardFallback::renderView(
            err_cfg, args, {"planner"}, /*mcp_auth_enabled=*/true, db_mgr);
        REQUIRE_FALSE(r.success);
        REQUIRE(r.error_message.find("missing_private_tbl_xyz") == std::string::npos);
        REQUIRE(r.error_message.find("secret_internal_col") == std::string::npos);
    }

    SECTION("hands the renderer the redacted columns, which the view it returns does not show") {
        {
            // A renderer that prints the view JSON it was given.
            auto conn = db_mgr.getConnection();
            duckdb_result res;
            REQUIRE(duckdb_query(conn,
                                 "CREATE OR REPLACE MACRO anofox_render_dashboard_svg(script_sql, tab_id, view_json) AS "
                                 "('<svg xmlns=\"http://www.w3.org/2000/svg\"><text>' || view_json || '</text></svg>');",
                                 &res) == DuckDBSuccess);
            duckdb_destroy_result(&res);
            duckdb_disconnect(&conn);
        }
        auto args = crow::json::load(R"({"dashboard":"carrier-decision","view":{"tab":"overview"}})");
        auto r = DashboardFallback::renderView(cfg, args, {"planner"}, /*mcp_auth_enabled=*/true, db_mgr);
        REQUIRE(r.success);
        auto out = crow::json::load(r.structured_json);
        REQUIRE(out);
        REQUIRE_THAT(std::string(out["svg"].s()),
                     Catch::Matchers::ContainsSubstring(R"("redact":["margin_secret"])"));
        REQUIRE_FALSE(out["view"].has("redact"));

        // Nothing to redact is an empty list, not a missing one: a renderer can
        // then tell it from a flAPI that does not send the list.
        auto open_cfg = cfg;
        open_cfg.redact_columns.clear();
        auto open = DashboardFallback::renderView(open_cfg, args, {"planner"}, /*mcp_auth_enabled=*/true, db_mgr);
        REQUIRE(open.success);
        auto open_out = crow::json::load(open.structured_json);
        REQUIRE(open_out);
        REQUIRE_THAT(std::string(open_out["svg"].s()), Catch::Matchers::ContainsSubstring(R"("redact":[])"));
    }

    SECTION("keeps the renderer's own role keys out of the table_panels") {
        auto role_cfg = cfg;
        role_cfg.plan.tabs[0].panels[1].roles_json =
            R"({"type":"table","carrier":"dimension","__anofox":"{\"script\":\"internal layout\"}"})";
        auto args = crow::json::load(R"({"dashboard":"carrier-decision","view":{"tab":"overview"}})");
        auto r = DashboardFallback::renderView(role_cfg, args, {"planner"}, /*mcp_auth_enabled=*/true, db_mgr);
        REQUIRE(r.success);
        REQUIRE(r.structured_json.find("__anofox") == std::string::npos);
        REQUIRE(r.structured_json.find("internal layout") == std::string::npos);
        auto out = crow::json::load(r.structured_json);
        REQUIRE(out["table_panels"][0]["roles"]["carrier"].s() == std::string("dimension"));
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

TEST_CASE("DashboardFallback: entity decoding, CSS policy, URI rules, closing tags, and malformed markup",
          "[dashboards][fallback]") {
    SECTION("decodeXmlEntitiesOnce covers named entities, numeric hex/dec, no semicolon, and unknown entities") {
        const std::string svg =
            "<svg xmlns=\"http://www.w3.org/2000/svg\">"
            "<a href=\"java&#x09;script&colon;alert(1)\"><text>t1</text></a>"
            "<a href=\"java&Tab;script&Colon;alert(2)\"><text>t2</text></a>"
            "<a href=\"java&NewLine;script:alert(3)\"><text>t3</text></a>"
            "<a href=\"&#106&#97vascript:alert(4)\"><text>t4</text></a>"
            "<a href=\"javascript&apos;:alert(5)\"><text>t5</text></a>"
            "<a href=\"&#x00006A;ava&nbsp;script&lpar;1&rpar;&sol;&bsol;&lt;&gt;&quot;&amp;\"><text>t6</text></a>"
            "<a href=\"&amp;amp;colon;javascript:alert(7)\"><text>t7</text></a>"
            "<text>&amp; &lt;ok&gt; &foobar; &verylongentityname;</text>"
            "<a href=\"&#x01;javascript:alert(8)\"><text>t8</text></a>"
            "<a href=\"&#X6A;avascript:alert(9)\"><text>t9</text></a>"
            "</svg>";
        const std::string clean = DashboardFallback::sanitizeSvg(svg);
        REQUIRE(clean.find("t1") != std::string::npos);
        REQUIRE(clean.find("t6") != std::string::npos);
        REQUIRE(clean.find("&foobar;") != std::string::npos);
        REQUIRE(clean.find("&verylongentityname;") != std::string::npos);
        REQUIRE(clean.find("href=") == std::string::npos);
    }

    SECTION("compactForPolicyCheck strips CSS comments and decodes CSS escapes") {
        const std::string svg =
            "<svg xmlns=\"http://www.w3.org/2000/svg\">"
            "<style>.a { background: url(java/*comment*/script:alert(1)); }</style>"
            "<style>.b { background: url(\\76 bscript:alert(2)); }</style>"
            "<style>.c { behavior: url(evil.htc); }</style>"
            "<style>.d { -moz-binding: url(evil.xml); }</style>"
            "<style>.e { color: \\62 lue; }</style>"
            "<style>.f { background: url(data:image/png;base64,AAAA); }</style>"
            "<style>.g { background: url(data:image/svg+xml,<svg/>); }</style>"
            "<text>AfterCss</text>"
            "</svg>";
        const std::string clean = DashboardFallback::sanitizeSvg(svg);
        REQUIRE(clean.find("AfterCss") != std::string::npos);
        REQUIRE(clean.find("behavior:") == std::string::npos);
        REQUIRE(clean.find("-moz-binding") == std::string::npos);
        REQUIRE(clean.find("bscript:") == std::string::npos);
        REQUIRE(clean.find("image/svg+xml") == std::string::npos);
        REQUIRE(clean.find(".e { color: \\62 lue; }") != std::string::npos);
        REQUIRE(clean.find(".f { background: url(data:image/png;base64,AAAA); }") != std::string::npos);
    }

    SECTION("isAllowedUriAttributeValue enforces tag-specific URI policy") {
        const std::string svg =
            "<svg xmlns=\"http://www.w3.org/2000/svg\">"
            "<a href=\"https://example.com/ok\"><text>https</text></a>"
            "<a href=\"http://example.com/ok\"><text>http</text></a>"
            "<a href=\"#local-ref\"><text>frag</text></a>"
            "<a href=\"#\"><text>bare</text></a>"
            "<a href=\"\"><text>empty</text></a>"
            "<a href=\"/relative/path\"><text>rel1</text></a>"
            "<a href=\"foo/bar.html\"><text>rel2</text></a>"
            "<a href=\"data:image/png;base64,AAAA\"><text>adata</text></a>"
            "<image href=\"https://example.com/pic.png\"/>"
            "<image href=\"data:image/jpeg;base64,BBBB\"/>"
            "<image href=\"data:image/webp,CCCC\"/>"
            "<image href=\"data:image/gif;base64,DDDD\"/>"
            "<image href=\"data:image/svg+xml,<svg/>\"/>"
            "<use href=\"#sym\"/>"
            "<use href=\"https://evil.example/ext.svg#sym\"/>"
            "<linearGradient href=\"#g0\"/>"
            "<linearGradient href=\"https://evil.example/g.svg#g0\"/>"
            "<radialGradient href=\"https://evil.example/r.svg#r0\"/>"
            "<pattern href=\"https://evil.example/p.svg#p0\"/>"
            "</svg>";
        const std::string clean = DashboardFallback::sanitizeSvg(svg);
        REQUIRE(clean.find("https://example.com/ok") != std::string::npos);
        REQUIRE(clean.find("http://example.com/ok") != std::string::npos);
        REQUIRE(clean.find("#local-ref") != std::string::npos);
        REQUIRE(clean.find("href=\"#\"") == std::string::npos);
        REQUIRE(clean.find("href=\"\"") == std::string::npos);
        REQUIRE(clean.find("/relative/path") == std::string::npos);
        REQUIRE(clean.find("foo/bar.html") == std::string::npos);
        REQUIRE(clean.find("https://example.com/pic.png") != std::string::npos);
        REQUIRE(clean.find("data:image/jpeg;base64,BBBB") != std::string::npos);
        REQUIRE(clean.find("data:image/webp,CCCC") != std::string::npos);
        REQUIRE(clean.find("data:image/gif;base64,DDDD") != std::string::npos);
        REQUIRE(clean.find("data:image/svg+xml") == std::string::npos);
        REQUIRE(clean.find("<use href=\"#sym\"") != std::string::npos);
        REQUIRE(clean.find("evil.example") == std::string::npos);
    }

    SECTION("findClosingTag and parser handle comments, PIs, unclosed tags, and attribute quote forms") {
        const std::string weird =
            "<?xml version=\"1.0\"?>"
            "<!-- comment --><!DOCTYPE svg PUBLIC \"x\">"
            "<svg xmlns=\"http://www.w3.org/2000/svg\" data-foo='bar' aria-label=chart role=img disabled>"
            "<rect x=10 y='20' width=\"30\" style=\"fill:red\" title=\"dropped\"/>"
            "<rect x=1 width=2 style=\"width:expression(alert(1))\"/>"
            "<unknown-tag x=1><text>kept</text></unknown-tag>"
            "<script>var a = '</div>';</other>alert(1)</script>"
            "<rect id=\"unquoted-quote\" class=a\"b/>"
            "<text>end</text></svg><";
        const std::string clean = DashboardFallback::sanitizeSvg(weird);
        REQUIRE(clean.find("<?xml") == std::string::npos);
        REQUIRE(clean.find("<!--") == std::string::npos);
        REQUIRE(clean.find("DOCTYPE") == std::string::npos);
        REQUIRE(clean.find("data-foo='bar'") != std::string::npos);
        REQUIRE(clean.find("aria-label=\"chart\"") != std::string::npos);
        REQUIRE(clean.find("fill:red") != std::string::npos);
        REQUIRE(clean.find("expression(") == std::string::npos);
        REQUIRE(clean.find("title=") == std::string::npos);
        REQUIRE(clean.find("kept") != std::string::npos);
        REQUIRE(clean.find("alert(1)") == std::string::npos);
        REQUIRE(clean.find("end") != std::string::npos);
        REQUIRE(clean.rfind("&lt;") != std::string::npos);

        // Unclosed drop-body tag and unclosed comment consume to EOF safely
        REQUIRE(DashboardFallback::sanitizeSvg("<svg><script>unclosed").find("unclosed") == std::string::npos);
        REQUIRE(DashboardFallback::sanitizeSvg("<svg><!-- unclosed comment").find("unclosed") == std::string::npos);
        // Nested '<' inside attribute list neutralizes opening '<'
        const std::string nested_lt = DashboardFallback::sanitizeSvg("<svg x<rect/></svg>");
        REQUIRE(nested_lt.find("<rect") != std::string::npos);
    }
}

TEST_CASE("DashboardFallback: isTablePanel detects table panels from kind and roles",
          "[dashboards][fallback]") {
    DashboardPanelDef p;
    REQUIRE_FALSE(DashboardFallback::isTablePanel(p));

    p.kind = "TABLE";
    REQUIRE(DashboardFallback::isTablePanel(p));

    p.kind = "bar";
    REQUIRE_FALSE(DashboardFallback::isTablePanel(p));

    for (const char* key : {"type", "kind", "viz", "panel_type", "render"}) {
        CAPTURE(key);
        DashboardPanelDef tp;
        tp.roles[key] = "Table";
        REQUIRE(DashboardFallback::isTablePanel(tp));
    }

    DashboardPanelDef bool_table;
    bool_table.roles["table"] = "true";
    REQUIRE(DashboardFallback::isTablePanel(bool_table));

    DashboardPanelDef one_table;
    one_table.roles["table"] = "1";
    REQUIRE(DashboardFallback::isTablePanel(one_table));

    DashboardPanelDef col_table;
    col_table.roles["carrier"] = "table_column";
    REQUIRE(DashboardFallback::isTablePanel(col_table));

    DashboardPanelDef chart;
    chart.kind = "line";
    chart.roles["x"] = "dimension";
    chart.roles["y"] = "measure";
    REQUIRE_FALSE(DashboardFallback::isTablePanel(chart));
}

TEST_CASE("DashboardFallback: renderView handles unplanned, invalid args, missing/null/oversized/error SVG, and empty data",
          "[dashboards][fallback]") {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::random_device rd;
    const auto tmp_dir = std::filesystem::temp_directory_path() /
                         ("dash_fb_gaps_" + std::to_string(stamp) + "_" + std::to_string(rd()));
    std::filesystem::create_directories(tmp_dir / "sqls");
    {
        std::ofstream out(tmp_dir / "flapi.yaml");
        out << "project-name: dash-fb-gaps\n"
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

    SECTION("rejects unplanned dashboard, non-object args, and raw sql arg") {
        auto unplanned = cfg;
        unplanned.planned = false;
        auto ok_args = crow::json::load(R"({})");
        auto r1 = DashboardFallback::renderView(unplanned, ok_args, {"planner"}, true, db_mgr);
        REQUIRE_FALSE(r1.success);
        REQUIRE(r1.http_status == 500);

        auto arr_args = crow::json::load(R"([1,2])");
        auto r2 = DashboardFallback::renderView(cfg, arr_args, {"planner"}, true, db_mgr);
        REQUIRE_FALSE(r2.success);
        REQUIRE(r2.error_code == -32602);
        REQUIRE(r2.http_status == 400);

        auto sql_args = crow::json::load(R"({"sql":"SELECT 1"})");
        auto r3 = DashboardFallback::renderView(cfg, sql_args, {"planner"}, true, db_mgr);
        REQUIRE_FALSE(r3.success);
        REQUIRE(r3.error_code == -32602);
        REQUIRE(r3.http_status == 400);
    }

    SECTION("returns sanitized 500 when anofox_render_dashboard_svg is missing") {
        auto args = crow::json::load(R"({"dashboard":"carrier-decision"})");
        auto r = DashboardFallback::renderView(cfg, args, {"planner"}, true, db_mgr);
        REQUIRE_FALSE(r.success);
        REQUIRE(r.http_status == 500);
        REQUIRE(r.error_message.find("prepare") != std::string::npos);
    }

    SECTION("returns 500 when anofox_render_dashboard_svg returns NULL, errors, or exceeds kMaxSvgBytes") {
        auto install_macro = [&](const std::string& body) {
            auto conn = db_mgr.getConnection();
            duckdb_result res;
            const std::string sql =
                "CREATE OR REPLACE MACRO anofox_render_dashboard_svg(script_sql, tab_id, view_json) AS (" +
                body + ");";
            REQUIRE(duckdb_query(conn, sql.c_str(), &res) == DuckDBSuccess);
            duckdb_destroy_result(&res);
            duckdb_disconnect(&conn);
        };
        auto args = crow::json::load(R"({"dashboard":"carrier-decision"})");

        install_macro("CAST(NULL AS VARCHAR)");
        auto r_null = DashboardFallback::renderView(cfg, args, {"planner"}, true, db_mgr);
        REQUIRE_FALSE(r_null.success);
        REQUIRE(r_null.http_status == 500);
        REQUIRE_THAT(r_null.error_message, Catch::Matchers::ContainsSubstring("no SVG content"));

        install_macro("CAST('not_a_number' AS INTEGER)");
        auto r_exec_err = DashboardFallback::renderView(cfg, args, {"planner"}, true, db_mgr);
        REQUIRE_FALSE(r_exec_err.success);
        REQUIRE(r_exec_err.http_status == 500);
        REQUIRE(r_exec_err.error_message.find("not_a_number") == std::string::npos);

        install_macro("repeat('x', 2097153)");
        auto r_huge = DashboardFallback::renderView(cfg, args, {"planner"}, true, db_mgr);
        REQUIRE_FALSE(r_huge.success);
        REQUIRE(r_huge.http_status == 500);
        REQUIRE_THAT(r_huge.error_message, Catch::Matchers::ContainsSubstring("maximum size limit"));
    }

    SECTION("handles empty table panel results and dashboard with no table panels or no tabs") {
        auto conn = db_mgr.getConnection();
        duckdb_result res;
        REQUIRE(duckdb_query(
                    conn,
                    "CREATE OR REPLACE MACRO anofox_render_dashboard_svg(script_sql, tab_id, view_json) AS "
                    "('<svg xmlns=\"http://www.w3.org/2000/svg\"><text>ok</text></svg>');",
                    &res) == DuckDBSuccess);
        duckdb_destroy_result(&res);
        duckdb_disconnect(&conn);

        auto empty_rows_cfg = cfg;
        empty_rows_cfg.plan.tabs[0].panels[1].sql =
            "SELECT carrier, on_time_pct FROM _fb_shipments WHERE 1 = 0";
        auto args = crow::json::load(R"({"dashboard":"carrier-decision"})");
        auto r_empty = DashboardFallback::renderView(empty_rows_cfg, args, {"planner"}, true, db_mgr);
        REQUIRE(r_empty.success);
        REQUIRE(r_empty.row_count == 0);
        auto parsed_empty = crow::json::load(r_empty.structured_json);
        REQUIRE(parsed_empty["table_panels"].size() == 1);
        REQUIRE(parsed_empty["table_panels"][0]["row_count"].i() == 0);

        auto no_table_cfg = makeFallbackDashboard(/*with_table_panel=*/false);
        auto r_no_tbl = DashboardFallback::renderView(no_table_cfg, args, {"planner"}, true, db_mgr);
        REQUIRE(r_no_tbl.success);
        auto parsed_no_tbl = crow::json::load(r_no_tbl.structured_json);
        REQUIRE(parsed_no_tbl["table_panels"].size() == 0);

        auto no_tabs_cfg = cfg;
        no_tabs_cfg.plan.tabs.clear();
        auto r_no_tabs = DashboardFallback::renderView(no_tabs_cfg, args, {"planner"}, true, db_mgr);
        REQUIRE(r_no_tabs.success);
        auto parsed_no_tabs = crow::json::load(r_no_tabs.structured_json);
        REQUIRE(parsed_no_tabs["table_panels"].size() == 0);
    }

    db_ptr->shutdown();
}
