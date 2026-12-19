#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <crow/json.h>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "dashboard_app_handler.hpp"
#include "dashboard_config.hpp"
#include "dashboard_view.hpp"
#include "mcp_client_capabilities.hpp"
#include "vfs_adapter.hpp"

using namespace flapi;

namespace {

struct TempDirGuard {
    std::filesystem::path dir;
    explicit TempDirGuard(const std::string& prefix) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        std::random_device rd;
        dir = std::filesystem::temp_directory_path() /
              (prefix + "_" + std::to_string(tick) + "_" + std::to_string(rd()));
        std::filesystem::create_directories(dir);
    }
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

DashboardConfig makeSampleDashboard() {
    DashboardConfig dash;
    dash.id = "carrier-decision";
    dash.planned = true;
    dash.plan.version = "1.0";
    dash.plan.setup_sql = "SELECT 1;";

    DashboardTabDef tab1;
    tab1.id = "decision";
    tab1.title = "Carrier Decision";
    DashboardPanelDef p1;
    p1.name = "carrier_scorecard";
    p1.title = "Carrier Scorecard";
    p1.subtitle = "On-time performance";
    p1.sql = "SELECT carrier, on_time_pct FROM shipments WHERE route = getvariable('route')";
    p1.roles = {{"carrier", "dimension"}, {"on_time_pct", "measure"}};
    p1.roles_json = R"({"carrier":"dimension","on_time_pct":"measure"})";
    tab1.panels.push_back(std::move(p1));

    DashboardTabDef tab2;
    tab2.id = "trends";
    tab2.title = "Delay Trends";
    DashboardPanelDef p2;
    p2.name = "delay_timeline";
    p2.title = "Delay Timeline";
    p2.subtitle = "Weekly trend";
    p2.sql = "SELECT week, delay_hours FROM shipments";
    p2.roles = {{"week", "dimension"}, {"delay_hours", "measure"}};
    p2.roles_json = R"({"week":"dimension","delay_hours":"measure"})";
    tab2.panels.push_back(std::move(p2));

    dash.plan.tabs.push_back(std::move(tab1));
    dash.plan.tabs.push_back(std::move(tab2));

    dash.plan.vars.push_back({"route", "string", "EU-US", true, {"EU-US", "APAC-EU"}});
    dash.plan.vars.push_back({"strategy", "string", "express", true, {"express", "economy"}});
    dash.plan.vars.push_back({"internal_only", "string", "secret", true, {"secret"}});
    dash.vars_allowlist = {"route", "strategy"};
    return dash;
}

}  // namespace

TEST_CASE("DashboardViewValidator validates and normalizes stateless view state", "[dashboards][view]") {
    const DashboardConfig dash = makeSampleDashboard();

    SECTION("omitted view defaults to first tab, default effective vars, and empty selection") {
        auto res = DashboardViewValidator::validateAndNormalize(dash, nullptr, /*require_view=*/false);
        REQUIRE(res.valid);
        REQUIRE(res.view.tab == "decision");
        REQUIRE(res.view.vars.size() == 2);
        REQUIRE(res.view.vars.at("route") == "EU-US");
        REQUIRE(res.view.vars.at("strategy") == "express");
        REQUIRE(res.view.vars.find("internal_only") == res.view.vars.end());
        REQUIRE(res.view.selection_json == "{}");
    }

    SECTION("explicit valid tab, vars, and selection normalize cleanly") {
        auto view_json = crow::json::load(
            R"({"tab":"trends","vars":{"route":"APAC-EU"},"selection":{"panel":"delay_timeline","column":"week","values":["2026-W01"]}})");
        REQUIRE(view_json);
        auto res = DashboardViewValidator::validateAndNormalize(dash, &view_json, /*require_view=*/true);
        REQUIRE(res.valid);
        REQUIRE(res.view.tab == "trends");
        REQUIRE(res.view.vars.at("route") == "APAC-EU");
        REQUIRE(res.view.vars.at("strategy") == "express");
        auto sel = crow::json::load(res.view.selection_json);
        REQUIRE(sel);
        REQUIRE(std::string(sel["panel"].s()) == "delay_timeline");
    }

    SECTION("invalid tab returns -32602 / 400 naming tab") {
        auto view_json = crow::json::load(R"({"tab":"nonexistent_tab"})");
        auto res = DashboardViewValidator::validateAndNormalize(dash, &view_json, /*require_view=*/true);
        REQUIRE_FALSE(res.valid);
        REQUIRE(res.http_status == 400);
        REQUIRE(res.error_code == -32602);
        REQUIRE(res.error_message.find("nonexistent_tab") != std::string::npos);
    }

    SECTION("unknown or disallowed var returns -32602 / 400 naming the var") {
        auto view_json = crow::json::load(R"({"vars":{"internal_only":"secret"}})");
        auto res = DashboardViewValidator::validateAndNormalize(dash, &view_json, /*require_view=*/true);
        REQUIRE_FALSE(res.valid);
        REQUIRE(res.http_status == 400);
        REQUIRE(res.error_code == -32602);
        REQUIRE(res.error_message.find("internal_only") != std::string::npos);
    }

    SECTION("out-of-options var value returns -32602 / 400 naming the var") {
        auto view_json = crow::json::load(R"({"vars":{"route":"BAD_VALUE"}})");
        auto res = DashboardViewValidator::validateAndNormalize(dash, &view_json, /*require_view=*/true);
        REQUIRE_FALSE(res.valid);
        REQUIRE(res.http_status == 400);
        REQUIRE(res.error_code == -32602);
        REQUIRE(res.error_message.find("route") != std::string::npos);
    }

    SECTION("unknown selection key or unknown selection panel returns -32602 / 400") {
        auto bad_key = crow::json::load(R"({"selection":{"sql":"DROP TABLE shipments"}})");
        auto res1 = DashboardViewValidator::validateAndNormalize(dash, &bad_key, /*require_view=*/true);
        REQUIRE_FALSE(res1.valid);
        REQUIRE(res1.http_status == 400);
        REQUIRE(res1.error_code == -32602);
        REQUIRE(res1.error_message.find("sql") != std::string::npos);

        auto bad_panel = crow::json::load(R"({"selection":{"panel":"missing_panel"}})");
        auto res2 = DashboardViewValidator::validateAndNormalize(dash, &bad_panel, /*require_view=*/true);
        REQUIRE_FALSE(res2.valid);
        REQUIRE(res2.http_status == 400);
        REQUIRE(res2.error_code == -32602);
        REQUIRE(res2.error_message.find("missing_panel") != std::string::npos);
    }

    SECTION("oversized selection payload returns -32602 / 400 naming selection") {
        std::string huge_items;
        for (int i = 0; i < 300; ++i) {
            if (i > 0) huge_items += ",";
            huge_items += "\"val_" + std::to_string(i) + "_padding_padding\"";
        }
        auto huge = crow::json::load("{\"selection\":{\"values\":[" + huge_items + "]}}");
        auto res = DashboardViewValidator::validateAndNormalize(dash, &huge, /*require_view=*/true);
        REQUIRE_FALSE(res.valid);
        REQUIRE(res.http_status == 400);
        REQUIRE(res.error_code == -32602);
        REQUIRE(res.error_message.find("selection") != std::string::npos);
    }

    SECTION("V-08: oversized view.vars string returns -32602 / 400 naming the variable") {
        DashboardConfig dash_free = dash;
        dash_free.plan.vars.push_back({"search_text", "string", "", true, {}});
        dash_free.vars_allowlist.push_back("search_text");

        const std::string big_val(2048, 'x');
        auto view_json = crow::json::load(R"({"vars":{"search_text":")" + big_val + R"("}})");
        auto res = DashboardViewValidator::validateAndNormalize(dash_free, &view_json, /*require_view=*/true);
        REQUIRE_FALSE(res.valid);
        REQUIRE(res.http_status == 400);
        REQUIRE(res.error_code == -32602);
        REQUIRE(res.error_message.find("search_text") != std::string::npos);
    }

    SECTION("V-10: typed vars serialize with JSON types matching view_schema, and selection.range schema allows object or array") {
        DashboardConfig typed_dash = dash;
        typed_dash.plan.vars.push_back({"top_n", "integer", "5", true, {}});
        typed_dash.plan.vars.push_back({"ratio", "number", "2.5", true, {}});
        typed_dash.plan.vars.push_back({"active", "boolean", "true", true, {}});
        typed_dash.vars_allowlist.push_back("top_n");
        typed_dash.vars_allowlist.push_back("ratio");
        typed_dash.vars_allowlist.push_back("active");

        auto view_json = crow::json::load(R"({"vars":{"top_n":10,"ratio":1.25,"active":false}})");
        auto res = DashboardViewValidator::validateAndNormalize(typed_dash, &view_json, /*require_view=*/true);
        REQUIRE(res.valid);

        auto dumped = crow::json::load(res.view.toJson().dump());
        REQUIRE(dumped);
        REQUIRE(dumped["vars"]["top_n"].t() == crow::json::type::Number);
        REQUIRE(dumped["vars"]["top_n"].i() == 10);
        REQUIRE(dumped["vars"]["ratio"].t() == crow::json::type::Number);
        REQUIRE(dumped["vars"]["active"].t() == crow::json::type::False);

        auto schema = crow::json::load(buildDashboardViewSchema(typed_dash).dump());
        REQUIRE(schema);
        const auto& range_schema = schema["properties"]["selection"]["properties"]["range"];
        REQUIRE(range_schema.has("oneOf"));
        REQUIRE(range_schema["oneOf"].size() == 2);
    }

    SECTION("V-12: rejects hex-float literals like 0x1p3 for number variables") {
        DashboardConfig num_dash = dash;
        num_dash.plan.vars.push_back({"threshold", "number", "1.0", true, {}});
        num_dash.vars_allowlist.push_back("threshold");

        auto view_json = crow::json::load(R"({"vars":{"threshold":"0x1p3"}})");
        auto res = DashboardViewValidator::validateAndNormalize(num_dash, &view_json, /*require_view=*/true);
        REQUIRE_FALSE(res.valid);
        REQUIRE(res.error_code == -32602);
        REQUIRE(res.http_status == 400);
        REQUIRE(res.error_message.find("threshold") != std::string::npos);
    }
}

TEST_CASE("MCPClientCapabilitiesDetector negotiates io.modelcontextprotocol/ui ext-apps", "[dashboards][mcp-app]") {
    SECTION("detects text/html;profile=mcp-app mimeType") {
        crow::json::wvalue params;
        params["capabilities"]["extensions"]["io.modelcontextprotocol/ui"]["mimeTypes"][0] =
            "text/html;profile=mcp-app";
        auto caps = MCPClientCapabilitiesDetector::detectFromInitialize(params);
        REQUIRE(caps.supports_mcp_app);
    }

    SECTION("does not enable mcp-app when extension absent or mimeType differs") {
        crow::json::wvalue empty_params;
        empty_params["capabilities"] = crow::json::wvalue::object();
        REQUIRE_FALSE(MCPClientCapabilitiesDetector::detectFromInitialize(empty_params).supports_mcp_app);

        crow::json::wvalue wrong_mime;
        wrong_mime["capabilities"]["extensions"]["io.modelcontextprotocol/ui"]["mimeTypes"][0] =
            "text/plain";
        REQUIRE_FALSE(MCPClientCapabilitiesDetector::detectFromInitialize(wrong_mime).supports_mcp_app);
    }
}

TEST_CASE("DashboardAppHandler enforces strict origin CSP, asset traversal protection, and version match",
          "[dashboards][mcp-app]") {
    TempDirGuard tmp("flapi_dash_app");
    const auto assets_dir = tmp.dir / "ui-assets";
    std::filesystem::create_directories(assets_dir / "chunks");
    {
        std::ofstream f(assets_dir / "manifest.json");
        f << R"({"version":"0.4.2","entry":"app.js"})";
    }
    {
        std::ofstream f(assets_dir / "app.js");
        f << "console.log('anofox app booted');";
    }
    {
        std::ofstream f(assets_dir / "renderer.wasm", std::ios::binary);
        f.write("\x00\x61\x73\x6d\x01\x00\x00\x00", 8);
    }
    {
        std::ofstream f(assets_dir / "theme.css");
        f << "body { margin: 0; }";
    }
    {
        std::ofstream f(tmp.dir / "secret.txt");
        f << "TOP_SECRET_NEVER_SERVE";
    }

    LocalFileProvider local_provider;
    const auto loaded = DashboardAppHandler::loadManifest(assets_dir.string(), local_provider);
    REQUIRE(loaded.version == "0.4.2");

    SECTION("version mismatch check fails clearly") {
        REQUIRE_NOTHROW(DashboardAppHandler::verifyAssetVersionMatch("0.4.2", "0.4.2", "anofox_visualization"));
        REQUIRE_THROWS_AS(
            DashboardAppHandler::verifyAssetVersionMatch("0.4.2", "0.9.0", "anofox_visualization"),
            std::runtime_error);
    }

    SECTION("resolveAsset serves valid files with safe MIME types and blocks traversal") {
        auto js = DashboardAppHandler::resolveAsset(assets_dir.string(), "0.4.2", "0.4.2", "app.js", local_provider);
        REQUIRE(js.found);
        REQUIRE(js.content_type.find("javascript") != std::string::npos);
        REQUIRE(js.body.find("anofox app booted") != std::string::npos);

        auto wasm = DashboardAppHandler::resolveAsset(assets_dir.string(), "0.4.2", "0.4.2", "renderer.wasm", local_provider);
        REQUIRE(wasm.found);
        REQUIRE(wasm.content_type == "application/wasm");
        REQUIRE(wasm.body.size() == 8);

        auto wrong_ver = DashboardAppHandler::resolveAsset(assets_dir.string(), "0.4.2", "9.9.9", "app.js", local_provider);
        REQUIRE_FALSE(wrong_ver.found);

        for (const char* bad_path : {"../secret.txt", "chunks/../../secret.txt", "..\\secret.txt", "app.js%00"}) {
            auto blocked = DashboardAppHandler::resolveAsset(
                assets_dir.string(), "0.4.2", "0.4.2", bad_path, local_provider);
            REQUIRE_FALSE(blocked.found);
        }
    }

    SECTION("buildSelfOrigin validates Host and rejects injection") {
        REQUIRE(DashboardAppHandler::buildSelfOrigin("http", "localhost:8080", 8080, false) == "http://localhost:8080");
        REQUIRE(DashboardAppHandler::buildSelfOrigin("https", "dash.example.com:8443", 8443, true) ==
                "https://dash.example.com:8443");
        REQUIRE(DashboardAppHandler::buildSelfOrigin("http", "evil.com\"><script>", 9090, false) ==
                "http://127.0.0.1:9090");
    }

    SECTION("ui:// HTML shell and _meta.ui.csp restrict origins and wire bridge") {
        const DashboardConfig dash = makeSampleDashboard();
        const std::string origin = "http://127.0.0.1:18080";
        const std::string html = DashboardAppHandler::renderUiShellHtml(dash, origin, "0.4.2");
        REQUIRE(html.find("http://127.0.0.1:18080/ui-assets/0.4.2/app.js") != std::string::npos);
        REQUIRE(html.find("http://127.0.0.1:18080/ui-assets/0.4.2/renderer.wasm") != std::string::npos);
        REQUIRE(html.find("ui/initialize") != std::string::npos);
        REQUIRE(html.find("ui/notifications/tool-result") != std::string::npos);
        REQUIRE(html.find("tools/call") != std::string::npos);
        REQUIRE(html.find("ui/update-model-context") != std::string::npos);
        REQUIRE(html.find("SELECT carrier") == std::string::npos);

        auto meta = DashboardAppHandler::buildUiResourceMeta(origin);
        const std::string meta_str = meta.dump();
        auto parsed = crow::json::load(meta_str);
        REQUIRE(parsed);
        REQUIRE(parsed["ui"]["csp"]["resourceDomains"].size() == 1);
        REQUIRE(std::string(parsed["ui"]["csp"]["resourceDomains"][0].s()) == origin);
        REQUIRE(parsed["ui"]["csp"]["connectDomains"].size() == 1);
        REQUIRE(std::string(parsed["ui"]["csp"]["connectDomains"][0].s()) == origin);
    }

    SECTION("model_context_schema exposes max_bytes and required contract fields") {
        const DashboardConfig dash = makeSampleDashboard();
        const std::string res_json = serializeDescribingResourceJson(dash);
        auto parsed = crow::json::load(res_json);
        REQUIRE(parsed);
        REQUIRE(parsed.has("view_schema"));
        REQUIRE(parsed.has("model_context_schema"));
        REQUIRE(parsed["model_context_schema"]["max_bytes"].i() > 0);
        REQUIRE(parsed["model_context_schema"]["properties"].has("dashboard"));
        REQUIRE(parsed["model_context_schema"]["properties"].has("view"));
        REQUIRE(parsed["model_context_schema"]["properties"].has("visible_panels"));
    }

    SECTION("V-02 / V-13 / V-14 / V-17: shell enforces postMessage auth, UTF-8 model context cap, renderSeq, and optional assets") {
        const DashboardConfig dash = makeSampleDashboard();
        const std::string origin = "http://127.0.0.1:18080";
        const std::string html = DashboardAppHandler::renderUiShellHtml(dash, origin, "0.4.2");
        REQUIRE(html.find("ev.source !== window.parent") != std::string::npos);
        REQUIRE(html.find("hostOrigin") != std::string::npos);
        REQUIRE(html.find("msg.jsonrpc !== '2.0'") != std::string::npos);
        REQUIRE(html.find("nextRpcId: 1") == std::string::npos);
        REQUIRE(html.find("renderSeq") != std::string::npos);
        REQUIRE(html.find("utf8ByteLength") != std::string::npos);

        // V-17: when assets_version is empty (no ui-assets-dir configured), do not emit 404 /ui-assets URLs
        const std::string no_assets_html = DashboardAppHandler::renderUiShellHtml(dash, origin, "");
        REQUIRE(no_assets_html.find("/ui-assets/") == std::string::npos);
    }

    SECTION("V-03: buildSelfOriginFromRequest rejects spoofed Host and X-Forwarded-Proto from untrusted peers") {
        crow::request req;
        req.remote_ip_address = "203.0.113.50";
        req.headers.emplace("Host", "evil.example:9999");
        req.headers.emplace("X-Forwarded-Proto", "https");
        REQUIRE(DashboardAppHandler::buildSelfOriginFromRequest(req, 8080, false) == "http://127.0.0.1:8080");

        TrustedProxyRule rule;
        REQUIRE(ParseTrustedProxyRule("203.0.113.0/24", rule));
        REQUIRE(DashboardAppHandler::buildSelfOriginFromRequest(req, 8080, false, {rule}, "") ==
                "https://evil.example:9999");
        REQUIRE(DashboardAppHandler::buildSelfOriginFromRequest(
                    req, 8080, false, {rule}, "https://bi.corp.example:8443/") ==
                "https://bi.corp.example:8443");
    }

    SECTION("V-17: renderUiShellHtml honors custom manifest entry_asset") {
        const DashboardConfig dash = makeSampleDashboard();
        const std::string html =
            DashboardAppHandler::renderUiShellHtml(dash, "http://127.0.0.1:18080", "0.4.2", "chunks/entry.mjs");
        REQUIRE(html.find("http://127.0.0.1:18080/ui-assets/0.4.2/chunks/entry.mjs") != std::string::npos);
        REQUIRE(html.find("/ui-assets/0.4.2/app.js") == std::string::npos);
    }
}
