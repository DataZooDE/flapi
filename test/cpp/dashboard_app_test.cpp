#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <crow/json.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "config_manager.hpp"
#include "dashboard_app_handler.hpp"
#include "dashboard_config.hpp"
#include "dashboard_executor.hpp"
#include "dashboard_view.hpp"
#include "database_manager.hpp"
#include "mcp_client_capabilities.hpp"
#include "request_context.hpp"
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

namespace {

class FakeRemoteFileProvider : public IFileProvider {
public:
    std::map<std::string, std::string> files;

    std::string ReadFile(const std::string& path) override {
        auto it = files.find(path);
        if (it == files.end()) {
            throw std::runtime_error("missing remote file: " + path);
        }
        return it->second;
    }

    bool FileExists(const std::string& path) override {
        return files.find(path) != files.end();
    }

    std::vector<std::string> ListFiles(const std::string&, const std::string&) override {
        return {};
    }

    bool IsRemotePath(const std::string&) const override {
        return true;
    }

    std::string GetProviderName() const override {
        return "fake-remote";
    }
};

struct BundleContentsGuard {
    std::shared_ptr<const ArchiveEntries> prev;
    explicit BundleContentsGuard(std::shared_ptr<const ArchiveEntries> next)
        : prev(FileProviderFactory::GetBundleContents()) {
        FileProviderFactory::SetBundleContents(std::move(next));
    }
    ~BundleContentsGuard() {
        FileProviderFactory::SetBundleContents(prev);
    }
};

struct OriginPolicyGuard {
    ~OriginPolicyGuard() {
        DashboardAppHandler::setOriginPolicy({}, "");
        DashboardAppHandler::setDefaultAssetsEntry("app.js");
    }
};

}  // namespace

TEST_CASE("DashboardViewValidator scalar, integer, and decimal float parsing edge cases",
          "[dashboards][view]") {
    SECTION("parseStrictInteger handles signs, bounds, overflow, and invalid syntax") {
        std::int64_t out = 0;

        REQUIRE(DashboardViewValidator::parseStrictInteger("0", out));
        REQUIRE(out == 0);
        REQUIRE(DashboardViewValidator::parseStrictInteger("+42", out));
        REQUIRE(out == 42);
        REQUIRE(DashboardViewValidator::parseStrictInteger("-42", out));
        REQUIRE(out == -42);
        REQUIRE(DashboardViewValidator::parseStrictInteger("9223372036854775807", out));
        REQUIRE(out == INT64_MAX);
        REQUIRE(DashboardViewValidator::parseStrictInteger("-9223372036854775808", out));
        REQUIRE(out == INT64_MIN);

        for (const char* bad : {
                 "", "+", "-", " ", " 1", "1 ", "\t42", "42\n",
                 "12.0", "12.3", "1e2", "12a", "abc", "0x10",
                 "9223372036854775808", "-9223372036854775809", "99999999999999999999999",
             }) {
            CAPTURE(bad);
            REQUIRE_FALSE(DashboardViewValidator::parseStrictInteger(bad, out));
        }
    }

    SECTION("parseStrictDouble enforces decimal float grammar and rejects NaN, Inf, and overflow") {
        double out = 0.0;

        REQUIRE(DashboardViewValidator::parseStrictDouble("0", out));
        REQUIRE(out == 0.0);
        REQUIRE(DashboardViewValidator::parseStrictDouble(".5", out));
        REQUIRE(out == 0.5);
        REQUIRE(DashboardViewValidator::parseStrictDouble("5.", out));
        REQUIRE(out == 5.0);
        REQUIRE(DashboardViewValidator::parseStrictDouble("+1.25", out));
        REQUIRE(out == 1.25);
        REQUIRE(DashboardViewValidator::parseStrictDouble("-1.25", out));
        REQUIRE(out == -1.25);
        REQUIRE(DashboardViewValidator::parseStrictDouble("1e5", out));
        REQUIRE(out == 100000.0);
        REQUIRE(DashboardViewValidator::parseStrictDouble("1E-2", out));
        REQUIRE(out == 0.01);
        REQUIRE(DashboardViewValidator::parseStrictDouble("2.5e+1", out));
        REQUIRE(out == 25.0);

        for (const char* bad : {
                 "", "+", "-", ".", "+.", "-.", " ", " 1.0", "1.0 ",
                 "NaN", "nan", "-NaN", "Inf", "-Inf", "+Inf", "infinity",
                 "1e", "1e+", "1e-", "1.5e2.3", "1.2.3", "1.0abc",
                 "0x1p3", "0X1.8p1", "1e309", "-1e309", "1e9999",
             }) {
            CAPTURE(bad);
            REQUIRE_FALSE(DashboardViewValidator::parseStrictDouble(bad, out));
        }
    }

    SECTION("isScalarJson and scalarValueToString handle all JSON types") {
        auto obj = crow::json::load(
            R"({"s":"hi","n":42,"t":true,"f":false,"z":null,"a":[1,2],"o":{"k":"v"}})");
        REQUIRE(obj);

        bool ok = false;
        REQUIRE(DashboardViewValidator::isScalarJson(obj["s"]));
        REQUIRE(DashboardViewValidator::scalarValueToString(obj["s"], ok) == "hi");
        REQUIRE(ok);

        REQUIRE(DashboardViewValidator::isScalarJson(obj["n"]));
        REQUIRE(DashboardViewValidator::scalarValueToString(obj["n"], ok) == "42");
        REQUIRE(ok);

        REQUIRE(DashboardViewValidator::isScalarJson(obj["t"]));
        REQUIRE(DashboardViewValidator::scalarValueToString(obj["t"], ok) == "true");
        REQUIRE(ok);

        REQUIRE(DashboardViewValidator::isScalarJson(obj["f"]));
        REQUIRE(DashboardViewValidator::scalarValueToString(obj["f"], ok) == "false");
        REQUIRE(ok);

        for (const char* non_scalar : {"z", "a", "o"}) {
            CAPTURE(non_scalar);
            REQUIRE_FALSE(DashboardViewValidator::isScalarJson(obj[non_scalar]));
            REQUIRE(DashboardViewValidator::scalarValueToString(obj[non_scalar], ok).empty());
            REQUIRE_FALSE(ok);
        }
    }
}

TEST_CASE("DashboardViewValidator validateSelectionObject and validateAndNormalize branches",
          "[dashboards][view]") {
    const DashboardConfig dash = makeSampleDashboard();

    SECTION("selection null and null child fields normalize cleanly") {
        auto null_sel = crow::json::load(R"({"selection":null})");
        auto r1 = DashboardViewValidator::validateAndNormalize(dash, &null_sel, true);
        REQUIRE(r1.valid);
        REQUIRE(r1.view.selection_json == "{}");

        auto null_child = crow::json::load(
            R"({"selection":{"panel":null,"column":null,"values":null,"range":null}})");
        auto r2 = DashboardViewValidator::validateAndNormalize(dash, &null_child, true);
        REQUIRE(r2.valid);
        REQUIRE(r2.view.selection_json == "{}");
    }

    SECTION("selection non-object, panel, and column validation errors") {
        for (const char* bad_json : {
                 R"({"selection":"bad"})",
                 R"({"selection":[1,2]})",
                 R"({"selection":{"panel":123}})",
                 R"({"selection":{"panel":""}})",
                 R"({"selection":{"column":42}})",
                 R"({"selection":{"column":""}})",
             }) {
            CAPTURE(bad_json);
            auto j = crow::json::load(bad_json);
            auto res = DashboardViewValidator::validateAndNormalize(dash, &j, true);
            REQUIRE_FALSE(res.valid);
            REQUIRE(res.error_code == -32602);
            REQUIRE(res.http_status == 400);
        }

        const std::string col_128(128, 'c');
        const std::string col_129(129, 'c');
        auto ok_col = crow::json::load(R"({"selection":{"column":")" + col_128 + R"("}})");
        REQUIRE(DashboardViewValidator::validateAndNormalize(dash, &ok_col, true).valid);
        auto bad_col = crow::json::load(R"({"selection":{"column":")" + col_129 + R"("}})");
        REQUIRE_FALSE(DashboardViewValidator::validateAndNormalize(dash, &bad_col, true).valid);
    }

    SECTION("selection.values covers empty, duplicates, non-array, max items, non-scalars, and scalar byte cap") {
        auto empty_vals = crow::json::load(R"({"selection":{"values":[]}})");
        REQUIRE(DashboardViewValidator::validateAndNormalize(dash, &empty_vals, true).valid);

        auto dup_mixed = crow::json::load(R"({"selection":{"values":["a","a",1,true,false]}})");
        auto dup_res = DashboardViewValidator::validateAndNormalize(dash, &dup_mixed, true);
        REQUIRE(dup_res.valid);
        auto parsed_sel = crow::json::load(dup_res.view.selection_json);
        REQUIRE(parsed_sel["values"].size() == 5);

        auto non_arr = crow::json::load(R"({"selection":{"values":"abc"}})");
        REQUIRE_FALSE(DashboardViewValidator::validateAndNormalize(dash, &non_arr, true).valid);

        auto non_scalar = crow::json::load(R"({"selection":{"values":[{"nested":1}]}})");
        REQUIRE_FALSE(DashboardViewValidator::validateAndNormalize(dash, &non_scalar, true).valid);

        auto null_item = crow::json::load(R"({"selection":{"values":[null]}})");
        REQUIRE_FALSE(DashboardViewValidator::validateAndNormalize(dash, &null_item, true).valid);

        const std::string big_scalar(DashboardViewValidator::kMaxSelectionScalarBytes + 1, 's');
        auto big_item = crow::json::load(R"({"selection":{"values":[")" + big_scalar + R"("]}})");
        auto big_res = DashboardViewValidator::validateAndNormalize(dash, &big_item, true);
        REQUIRE_FALSE(big_res.valid);
        REQUIRE_THAT(big_res.error_message, Catch::Matchers::ContainsSubstring("maximum scalar size"));

        std::string items_65;
        for (std::size_t i = 0; i < DashboardViewValidator::kMaxSelectionValues + 1; ++i) {
            if (i > 0) items_65 += ",";
            items_65 += std::to_string(i);
        }
        auto too_many = crow::json::load(R"({"selection":{"values":[)" + items_65 + R"(]}})");
        auto too_many_res = DashboardViewValidator::validateAndNormalize(dash, &too_many, true);
        REQUIRE_FALSE(too_many_res.valid);
        REQUIRE_THAT(too_many_res.error_message, Catch::Matchers::ContainsSubstring("maximum item count"));

        // Exceeds total 4096-byte cap while staying <= 64 items and <= 256 bytes per scalar
        std::string items_payload;
        const std::string chunk(240, 'p');
        for (int i = 0; i < 20; ++i) {
            if (i > 0) items_payload += ",";
            items_payload += "\"" + chunk + "\"";
        }
        auto over_cap = crow::json::load(R"({"selection":{"values":[)" + items_payload + R"(]}})");
        auto over_cap_res = DashboardViewValidator::validateAndNormalize(dash, &over_cap, true);
        REQUIRE_FALSE(over_cap_res.valid);
        REQUIRE_THAT(over_cap_res.error_message, Catch::Matchers::ContainsSubstring("maximum payload size"));
    }

    SECTION("selection.range handles array and object forms plus invalid shapes") {
        auto arr_ok = crow::json::load(R"({"selection":{"range":[1,10]}})");
        auto r_arr = DashboardViewValidator::validateAndNormalize(dash, &arr_ok, true);
        REQUIRE(r_arr.valid);
        auto parsed_arr = crow::json::load(r_arr.view.selection_json);
        REQUIRE(parsed_arr["range"].t() == crow::json::type::List);
        REQUIRE(parsed_arr["range"].size() == 2);

        auto obj_ok = crow::json::load(R"({"selection":{"range":{"min":"2026-01-01","max":"2026-12-31"}}})");
        auto r_obj = DashboardViewValidator::validateAndNormalize(dash, &obj_ok, true);
        REQUIRE(r_obj.valid);
        auto parsed_obj = crow::json::load(r_obj.view.selection_json);
        REQUIRE(parsed_obj["range"].t() == crow::json::type::Object);
        REQUIRE(std::string(parsed_obj["range"]["min"].s()) == "2026-01-01");
        REQUIRE(std::string(parsed_obj["range"]["max"].s()) == "2026-12-31");

        auto obj_partial = crow::json::load(R"({"selection":{"range":{"min":0}}})");
        REQUIRE(DashboardViewValidator::validateAndNormalize(dash, &obj_partial, true).valid);

        for (const char* bad_range : {
                 R"({"selection":{"range":[]}})",
                 R"({"selection":{"range":[1]}})",
                 R"({"selection":{"range":[1,2,3]}})",
                 R"({"selection":{"range":[1,{"x":2}]}})",
                 R"({"selection":{"range":[null,2]}})",
                 R"({"selection":{"range":{"min":1,"extra":2}}})",
                 R"({"selection":{"range":{"max":[1,2]}}})",
                 R"({"selection":{"range":{"min":null}}})",
                 R"({"selection":{"range":"1..10"}})",
                 R"({"selection":{"range":42}})",
                 R"({"selection":{"range":true}})",
             }) {
            CAPTURE(bad_range);
            auto j = crow::json::load(bad_range);
            auto res = DashboardViewValidator::validateAndNormalize(dash, &j, true);
            REQUIRE_FALSE(res.valid);
            REQUIRE(res.error_code == -32602);
            REQUIRE(res.http_status == 400);
        }
    }

    SECTION("validateAndNormalize rejects unplanned, missing required, non-object, sql, unknown keys, and bad var types") {
        DashboardConfig unplanned = dash;
        unplanned.planned = false;
        auto r_unplanned = DashboardViewValidator::validateAndNormalize(unplanned, nullptr, false);
        REQUIRE_FALSE(r_unplanned.valid);
        REQUIRE(r_unplanned.error_code == -32603);
        REQUIRE(r_unplanned.http_status == 500);

        auto r_req = DashboardViewValidator::validateAndNormalize(dash, nullptr, true);
        REQUIRE_FALSE(r_req.valid);
        REQUIRE(r_req.error_code == -32602);
        REQUIRE_THAT(r_req.error_message, Catch::Matchers::ContainsSubstring("Missing required 'view'"));

        auto null_v = crow::json::load("null");
        REQUIRE(DashboardViewValidator::validateAndNormalize(dash, &null_v, false).valid);
        REQUIRE_FALSE(DashboardViewValidator::validateAndNormalize(dash, &null_v, true).valid);

        for (const char* bad_view : {
                 R"("not-an-object")",
                 R"([1,2,3])",
                 R"({"sql":"SELECT 1"})",
                 R"({"bogus":true})",
                 R"({"tab":42})",
                 R"({"vars":"not-an-object"})",
                 R"({"vars":{"route":["a"]}})",
             }) {
            CAPTURE(bad_view);
            auto j = crow::json::load(bad_view);
            auto r = DashboardViewValidator::validateAndNormalize(dash, &j, true);
            REQUIRE_FALSE(r.valid);
            REQUIRE(r.error_code == -32602);
            REQUIRE(r.http_status == 400);
        }

        auto empty_tab = crow::json::load(R"({"tab":""})");
        auto r_empty_tab = DashboardViewValidator::validateAndNormalize(dash, &empty_tab, true);
        REQUIRE(r_empty_tab.valid);
        REQUIRE(r_empty_tab.view.tab == "decision");

        // Typed vars with numeric option normalization & invalid values
        DashboardConfig td = dash;
        td.plan.vars.push_back({"limit_n", "integer", "10", true, {"10", "20"}});
        td.plan.vars.push_back({"score", "number", "1.5", true, {"1.0", "1.5"}});
        td.plan.vars.push_back({"flag", "boolean", "true", true, {}});
        td.plan.vars.push_back({"no_type", "", "abc", true, {}});
        td.vars_allowlist.insert(td.vars_allowlist.end(), {"limit_n", "score", "flag", "no_type"});

        auto norm_int = crow::json::load(R"({"vars":{"limit_n":"010","score":"1.00","flag":"false"}})");
        auto r_norm = DashboardViewValidator::validateAndNormalize(td, &norm_int, true);
        REQUIRE(r_norm.valid);

        auto bad_int = crow::json::load(R"({"vars":{"limit_n":"12.5"}})");
        REQUIRE_FALSE(DashboardViewValidator::validateAndNormalize(td, &bad_int, true).valid);
        auto bad_int_opt = crow::json::load(R"({"vars":{"limit_n":99}})");
        REQUIRE_FALSE(DashboardViewValidator::validateAndNormalize(td, &bad_int_opt, true).valid);
        auto bad_num_opt = crow::json::load(R"({"vars":{"score":9.9}})");
        REQUIRE_FALSE(DashboardViewValidator::validateAndNormalize(td, &bad_num_opt, true).valid);
        auto bad_bool = crow::json::load(R"({"vars":{"flag":"yes"}})");
        REQUIRE_FALSE(DashboardViewValidator::validateAndNormalize(td, &bad_bool, true).valid);
    }

    SECTION("NormalizedDashboardView::toJson handles fallback unparseable typed strings and bad selection_json") {
        NormalizedDashboardView view;
        view.tab = "decision";
        view.vars["i_bad"] = "not-int";
        view.var_types["i_bad"] = "integer";
        view.vars["n_bad"] = "not-num";
        view.var_types["n_bad"] = "number";
        view.vars["b_bad"] = "maybe";
        view.var_types["b_bad"] = "boolean";
        view.vars["plain"] = "hello";
        view.selection_json = "{broken-json";

        auto dumped = crow::json::load(view.toJson().dump());
        REQUIRE(dumped);
        REQUIRE(std::string(dumped["vars"]["i_bad"].s()) == "not-int");
        REQUIRE(std::string(dumped["vars"]["n_bad"].s()) == "not-num");
        REQUIRE(std::string(dumped["vars"]["b_bad"].s()) == "maybe");
        REQUIRE(std::string(dumped["vars"]["plain"].s()) == "hello");
        REQUIRE(dumped["selection"].t() == crow::json::type::Object);
        REQUIRE(dumped["selection"].size() == 0);
    }
}

TEST_CASE("DashboardAppHandler MIME types, path sanitization, origin parsing, manifest errors, and asset resolution",
          "[dashboards][mcp-app]") {
    OriginPolicyGuard policy_guard;

    SECTION("contentTypeForAsset maps all known and unknown extensions case-insensitively") {
        REQUIRE(DashboardAppHandler::contentTypeForAsset("app.js") == "application/javascript; charset=utf-8");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("mod.mjs") == "application/javascript; charset=utf-8");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("r.wasm") == "application/wasm");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("theme.CSS") == "text/css; charset=utf-8");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("index.html") == "text/html; charset=utf-8");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("page.htm") == "text/html; charset=utf-8");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("manifest.json") == "application/json; charset=utf-8");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("app.js.map") == "application/json; charset=utf-8");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("logo.SVG") == "image/svg+xml");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("shot.png") == "image/png");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("inter.woff2") == "font/woff2");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("blob.unknown") == "application/octet-stream");
        REQUIRE(DashboardAppHandler::contentTypeForAsset("README") == "application/octet-stream");
    }

    SECTION("loadManifest rejects empty dir, missing file, symlink, malformed JSON, bad version, and traversal entry") {
        LocalFileProvider local_provider;
        REQUIRE_THROWS(DashboardAppHandler::loadManifest("", local_provider));

        TempDirGuard tmp("flapi_dash_manifest");
        REQUIRE_THROWS(DashboardAppHandler::loadManifest(tmp.dir.string(), local_provider));

        {
            std::ofstream f(tmp.dir / "manifest.json");
            f << "{not json";
        }
        REQUIRE_THROWS_WITH(DashboardAppHandler::loadManifest(tmp.dir.string(), local_provider),
                            Catch::Matchers::ContainsSubstring("valid JSON object"));

        {
            std::ofstream f(tmp.dir / "manifest.json");
            f << R"(["not","object"])";
        }
        REQUIRE_THROWS(DashboardAppHandler::loadManifest(tmp.dir.string(), local_provider));

        {
            std::ofstream f(tmp.dir / "manifest.json");
            f << R"({"entry":"app.js"})";
        }
        REQUIRE_THROWS_WITH(DashboardAppHandler::loadManifest(tmp.dir.string(), local_provider),
                            Catch::Matchers::ContainsSubstring("version"));

        {
            std::ofstream f(tmp.dir / "manifest.json");
            f << R"({"version":123})";
        }
        REQUIRE_THROWS(DashboardAppHandler::loadManifest(tmp.dir.string(), local_provider));

        {
            std::ofstream f(tmp.dir / "manifest.json");
            f << R"({"version":""})";
        }
        REQUIRE_THROWS_WITH(DashboardAppHandler::loadManifest(tmp.dir.string(), local_provider),
                            Catch::Matchers::ContainsSubstring("empty 'version'"));

        {
            std::ofstream f(tmp.dir / "manifest.json");
            f << R"({"version":"1.0","entry":"../evil.js"})";
        }
        REQUIRE_THROWS_WITH(DashboardAppHandler::loadManifest(tmp.dir.string(), local_provider),
                            Catch::Matchers::ContainsSubstring("invalid 'entry'"));

        {
            std::ofstream f(tmp.dir / "manifest.json");
            f << R"({"version":"1.0","entry":"chunks/main.mjs"})";
        }
        auto m = DashboardAppHandler::loadManifest(tmp.dir.string(), local_provider);
        REQUIRE(m.version == "1.0");
        REQUIRE(m.entry == "chunks/main.mjs");

        // Symlink manifest.json must be rejected
        TempDirGuard outside("flapi_dash_manifest_out");
        {
            std::ofstream f(outside.dir / "real_manifest.json");
            f << R"({"version":"1.0"})";
        }
        TempDirGuard sym_dir("flapi_dash_manifest_sym");
        std::error_code ec;
        std::filesystem::create_symlink(outside.dir / "real_manifest.json", sym_dir.dir / "manifest.json", ec);
        if (!ec) {
            REQUIRE_THROWS_WITH(DashboardAppHandler::loadManifest(sym_dir.dir.string(), local_provider),
                                Catch::Matchers::ContainsSubstring("symlink"));
        }

        // Empty manifest_version short-circuits verifyAssetVersionMatch
        REQUIRE_NOTHROW(DashboardAppHandler::verifyAssetVersionMatch("", "1.0", "ext"));
    }

    SECTION("resolveAsset handles local, percent-encoded edge cases, symlink rejection, bundle mode, and remote provider") {
        TempDirGuard tmp("flapi_dash_assets");
        std::filesystem::create_directories(tmp.dir / "sub");
        {
            std::ofstream f(tmp.dir / "app.js");
            f << "/*js*/";
        }
        {
            std::ofstream f(tmp.dir / "sub/style.css");
            f << "/*css*/";
        }
        LocalFileProvider local_provider;

        REQUIRE_FALSE(DashboardAppHandler::resolveAsset("", "1.0", "1.0", "app.js", local_provider).found);
        REQUIRE_FALSE(DashboardAppHandler::resolveAsset(tmp.dir.string(), "", "", "app.js", local_provider).found);
        REQUIRE_FALSE(DashboardAppHandler::resolveAsset((tmp.dir / "nonexistent").string(), "1.0", "1.0", "app.js", local_provider).found);
        REQUIRE_FALSE(DashboardAppHandler::resolveAsset(tmp.dir.string(), "1.0", "1.0", "missing.js", local_provider).found);

        // Percent-encoded valid lowercase/uppercase hex resolves
        auto enc_ok = DashboardAppHandler::resolveAsset(tmp.dir.string(), "1.0", "1.0", "%61pp.js", local_provider);
        REQUIRE(enc_ok.found);
        REQUIRE(enc_ok.body == "/*js*/");

        auto enc_upper = DashboardAppHandler::resolveAsset(tmp.dir.string(), "1.0", "1.0", "sub/%73tyle.css", local_provider);
        REQUIRE(enc_upper.found);
        REQUIRE(enc_upper.content_type == "text/css; charset=utf-8");

        // Invalid paths rejected by sanitizeRelativeAssetPath
        const std::string overlong(513, 'a');
        for (const std::string bad : {
                 std::string(""),
                 overlong,
                 std::string("/app.js"),
                 std::string("sub/"),
                 std::string("sub//style.css"),
                 std::string("./app.js"),
                 std::string("sub/./style.css"),
                 std::string("sub/../app.js"),
                 std::string("c:app.js"),
                 std::string("%2e%2e/secret.txt"),
                 std::string("%2E%2E/secret.txt"),
                 std::string("%5csecret.txt"),
                 std::string("%5Csecret.txt"),
                 std::string("app%"),
                 std::string("app%2"),
                 std::string("app%zz.js"),
                 std::string("app%2g.js"),
                 std::string("app%g2.js"),
                 std::string("app%00.js"),
                 std::string("app%1f.js"),
                 std::string("app\x01.js"),
             }) {
            CAPTURE(bad);
            REQUIRE_FALSE(DashboardAppHandler::resolveAsset(tmp.dir.string(), "1.0", "1.0", bad, local_provider).found);
        }

        // Symlink inside local ui-assets dir is rejected
        TempDirGuard outside("flapi_dash_asset_ext");
        {
            std::ofstream f(outside.dir / "ext.js");
            f << "secret";
        }
        std::error_code ec;
        std::filesystem::create_symlink(outside.dir / "ext.js", tmp.dir / "sym.js", ec);
        if (!ec) {
            REQUIRE_FALSE(DashboardAppHandler::resolveAsset(tmp.dir.string(), "1.0", "1.0", "sym.js", local_provider).found);
        }

        // Bundle mode hit and miss
        auto entries = std::make_shared<ArchiveEntries>();
        const std::string bundled_css = "body{color:red}";
        entries->emplace("ui-assets/theme.css",
                         std::vector<std::uint8_t>(bundled_css.begin(), bundled_css.end()));
        {
            BundleContentsGuard bundle_guard(entries);
            auto hit = DashboardAppHandler::resolveAsset("./ui-assets/", "1.0", "1.0", "theme.css", local_provider);
            REQUIRE(hit.found);
            REQUIRE(hit.content_type == "text/css; charset=utf-8");
            REQUIRE(hit.body == bundled_css);

            auto embed_hit = DashboardAppHandler::resolveAsset("embed://ui-assets", "1.0", "1.0", "theme.css", local_provider);
            REQUIRE(embed_hit.found);

            auto miss = DashboardAppHandler::resolveAsset("ui-assets", "1.0", "1.0", "nope.js", local_provider);
            REQUIRE_FALSE(miss.found);
        }

        // Remote provider hit and miss
        FakeRemoteFileProvider remote;
        remote.files["s3://bucket/assets/icon.svg"] = "<svg/>";
        auto r_hit = DashboardAppHandler::resolveAsset("s3://bucket/assets/", "1.0", "1.0", "icon.svg", remote);
        REQUIRE(r_hit.found);
        REQUIRE(r_hit.content_type == "image/svg+xml");
        REQUIRE(r_hit.body == "<svg/>");

        auto r_miss = DashboardAppHandler::resolveAsset("s3://bucket/assets", "1.0", "1.0", "missing.svg", remote);
        REQUIRE_FALSE(r_miss.found);
    }

    SECTION("extractHostnameWithoutPort, normalizePublicOrigin, setOriginPolicy, and escapeHtmlAttr") {
        // Untrusted peer checks loopback via extractHostnameWithoutPort
        auto reqWithHost = [](const std::string& host) {
            crow::request req;
            req.remote_ip_address = "198.51.100.10";
            req.headers.emplace("Host", host);
            return req;
        };

        REQUIRE(DashboardAppHandler::buildSelfOriginFromRequest(reqWithHost("[::1]:8080"), 9000, false) ==
                "http://[::1]:8080");
        REQUIRE(DashboardAppHandler::buildSelfOriginFromRequest(reqWithHost("::1"), 9000, false) ==
                "http://::1");
        REQUIRE(DashboardAppHandler::buildSelfOriginFromRequest(reqWithHost("[::1:8080"), 9000, false) ==
                "http://127.0.0.1:9000");
        REQUIRE(DashboardAppHandler::buildSelfOriginFromRequest(reqWithHost("127.0.0.1:9090"), 9000, false) ==
                "http://127.0.0.1:9090");
        REQUIRE(DashboardAppHandler::buildSelfOriginFromRequest(reqWithHost("LOCALHOST"), 9000, false) ==
                "http://LOCALHOST");
        REQUIRE(DashboardAppHandler::buildSelfOriginFromRequest(reqWithHost("evil.example:8080"), 9000, false) ==
                "http://127.0.0.1:9000");

        // Trusted proxy uses X-Forwarded-Host when valid, ignores invalid X-Forwarded-Proto
        TrustedProxyRule rule;
        REQUIRE(ParseTrustedProxyRule("198.51.100.0/24", rule));
        crow::request xfh_req;
        xfh_req.remote_ip_address = "198.51.100.10";
        xfh_req.headers.emplace("Host", "internal:8080");
        xfh_req.headers.emplace("X-Forwarded-Host", "dash.corp.example:443");
        xfh_req.headers.emplace("X-Forwarded-Proto", "ftp");
        REQUIRE(DashboardAppHandler::buildSelfOriginFromRequest(xfh_req, 8080, true, {rule}, "") ==
                "https://dash.corp.example:443");

        // normalizePublicOrigin validation
        REQUIRE(DashboardAppHandler::normalizePublicOrigin("https://bi.example.com///") == "https://bi.example.com");
        for (const char* bad_origin : {
                 "bi.example.com",
                 "ftp://bi.example.com",
                 "https://",
                 "https://bi.example.com/path",
                 "https://bi.example.com?q=1",
                 "https://bi.example.com#frag",
                 "https://user@bi.example.com",
                 "https://bad host.example",
             }) {
            CAPTURE(bad_origin);
            REQUIRE_THROWS_AS(DashboardAppHandler::normalizePublicOrigin(bad_origin), std::invalid_argument);
        }

        // setOriginPolicy and setDefaultAssetsEntry
        DashboardAppHandler::setOriginPolicy({}, "https://public.example.com/");
        REQUIRE(DashboardAppHandler::buildSelfOriginFromRequest(reqWithHost("evil.example"), 8080, false) ==
                "https://public.example.com");

        DashboardAppHandler::setDefaultAssetsEntry("../traversal.js");
        DashboardConfig dash = makeSampleDashboard();
        dash.id = R"(a&b<c>"d'e)";
        dash.plan.version = "";
        dash.plan.tabs.front().title = R"(T&<>"')";
        const std::string html = DashboardAppHandler::renderUiShellHtml(dash, "http://127.0.0.1:8080", "1.0");
        REQUIRE(html.find("/ui-assets/1.0/app.js") != std::string::npos);
        REQUIRE(html.find("<title>T&amp;&lt;&gt;&quot;&#39;</title>") != std::string::npos);
        REQUIRE(html.find(R"(data-dashboard="a&amp;b&lt;c&gt;&quot;d&#39;e")") != std::string::npos);
        REQUIRE(html.find("\\u003c") != std::string::npos);

        // Empty tabs falls back to dashboard id and empty plan.version falls back to 1.0
        DashboardConfig no_tabs;
        no_tabs.id = "empty-dash";
        no_tabs.planned = true;
        const std::string no_tabs_html =
            DashboardAppHandler::renderUiShellHtml(no_tabs, "http://127.0.0.1:8080", "", "../bad.js");
        REQUIRE(no_tabs_html.find("<title>empty-dash</title>") != std::string::npos);
    }
}

TEST_CASE("DashboardAppHandler queryExtensionVersion and DashboardExecutor error/empty/timeout/escaping branches",
          "[dashboards][executor]") {
    TempDirGuard tmp("flapi_dash_exec_gaps");
    std::filesystem::create_directories(tmp.dir / "sqls");
    {
        std::ofstream f(tmp.dir / "flapi.yaml");
        f << "project-name: dash-exec-gaps\n"
          << "template:\n"
          << "  path: ./sqls\n"
          << "connections:\n"
          << "  mem:\n"
          << "    properties:\n"
          << "      database: ':memory:'\n";
    }
    auto cm = std::make_shared<ConfigManager>(tmp.dir / "flapi.yaml");
    cm->loadConfig();
    auto db = std::make_shared<DatabaseManager>();
    db->initializeDBManagerFromConfig(cm);

    SECTION("queryExtensionVersion returns empty when absent and version when installed") {
        REQUIRE(DashboardAppHandler::queryExtensionVersion(*db).empty());

        auto conn = db->getConnection();
        duckdb_result res;
        REQUIRE(duckdb_query(conn, "CREATE OR REPLACE MACRO anofox_visualization_version() AS '1.2.3';", &res) == DuckDBSuccess);
        duckdb_destroy_result(&res);
        duckdb_disconnect(&conn);

        REQUIRE(DashboardAppHandler::queryExtensionVersion(*db) == "1.2.3");
    }

    DashboardConfig dash;
    dash.id = "gaps-dash";
    dash.connections = {"mem"};
    dash.planned = true;
    dash.plan.version = "1.0";
    DashboardTabDef tab;
    tab.id = "main";
    DashboardPanelDef panel;
    panel.name = "p1";
    panel.title = "T\"\\\b\f\n\r\t\x01";
    panel.subtitle = "Sub";
    panel.sql = "SELECT 1 AS \"col\"\"x\", 'ok' AS val";
    panel.roles_json = "";
    tab.panels.push_back(panel);
    dash.plan.tabs.push_back(tab);

    SECTION("DashboardExecutor validates unplanned, args, panel, and page errors") {
        DashboardConfig unplanned = dash;
        unplanned.planned = false;
        auto empty_args = crow::json::load("{}");
        REQUIRE(DashboardExecutor::execute(unplanned, empty_args, {}, false, *db).http_status == 500);

        for (const char* bad_args : {
                 R"([1,2])",
                 R"({"sql":"SELECT 1"})",
                 R"({})",
                 R"({"panel":123})",
                 R"({"panel":"missing"})",
                 R"({"panel":"p1","view":{"tab":"nope"}})",
                 R"({"panel":"p1","page":"bad"})",
                 R"({"panel":"p1","page":{"extra":1}})",
                 R"({"panel":"p1","page":{"limit":0}})",
                 R"({"panel":"p1","page":{"limit":"10"}})",
                 R"({"panel":"p1","page":{"offset":-1}})",
                 R"({"panel":"p1","page":{"offset":"0"}})",
             }) {
            CAPTURE(bad_args);
            auto j = crow::json::load(bad_args);
            auto r = DashboardExecutor::execute(dash, j, {}, false, *db);
            REQUIRE_FALSE(r.success);
            REQUIRE(r.error_code == -32602);
            REQUIRE(r.http_status == 400);
        }
    }

    SECTION("DashboardExecutor handles JSON escaping, empty roles, empty rows, and pagination") {
        auto args = crow::json::load(R"({"panel":"p1","page":{"limit":10,"offset":0}})");
        auto r = DashboardExecutor::execute(dash, args, {}, false, *db);
        REQUIRE(r.success);
        auto parsed = crow::json::load(r.structured_json);
        REQUIRE(parsed);
        REQUIRE(parsed["roles"].t() == crow::json::type::Object);
        REQUIRE(parsed["row_count"].i() == 1);
        REQUIRE(parsed["truncated"].b() == false);
        REQUIRE(std::string(parsed["title"].s()) == "T\"\\\b\f\n\r\t\x01");
        REQUIRE(std::string(parsed["columns"][0].s()) == "col\"x");

        auto past_end = crow::json::load(R"({"panel":"p1","page":{"limit":10,"offset":5}})");
        auto r_empty = DashboardExecutor::execute(dash, past_end, {}, false, *db);
        REQUIRE(r_empty.success);
        REQUIRE(r_empty.row_count == 0);
        REQUIRE_FALSE(r_empty.truncated);
    }

    SECTION("buildSetVariableStatements validates identifiers, types, leading dot decimals, and escaping") {
        DashboardConfig vdash = dash;
        vdash.plan.vars = {
            {"i_var", "integer", "1", true, {}},
            {"n_var", "number", ".5", true, {}},
            {"b_var", "boolean", "true", true, {}},
            {"s_var", "string", "O'Brien", true, {}},
        };
        auto stmts = DashboardExecutor::buildSetVariableStatements(
            vdash, {{"i_var", "42"}, {"n_var", "-.5"}, {"b_var", "false"}, {"s_var", "O'Brien"}});
        REQUIRE(stmts.size() == 4);
        // std::map orders keys alphabetically: b_var, i_var, n_var, s_var
        REQUIRE(stmts[0].find("false") != std::string::npos);
        REQUIRE(stmts[1].find("42") != std::string::npos);
        REQUIRE(stmts[2].find("-0.5") != std::string::npos);
        REQUIRE(stmts[3].find("O''Brien") != std::string::npos);

        auto lead_dot = DashboardExecutor::buildSetVariableStatements(vdash, {{"n_var", ".25"}});
        REQUIRE(lead_dot[0].find("0.25") != std::string::npos);

        REQUIRE_THROWS_AS(DashboardExecutor::buildSetVariableStatements(vdash, {{"1bad-id", "x"}}),
                          std::invalid_argument);
        REQUIRE_THROWS_AS(DashboardExecutor::buildSetVariableStatements(vdash, {{"i_var", "nope"}}),
                          std::invalid_argument);
        REQUIRE_THROWS_AS(DashboardExecutor::buildSetVariableStatements(vdash, {{"n_var", "NaN"}}),
                          std::invalid_argument);
        REQUIRE_THROWS_AS(DashboardExecutor::buildSetVariableStatements(vdash, {{"b_var", "yes"}}),
                          std::invalid_argument);
    }

    SECTION("DashboardExecutor handles setup_sql error, timeout watchdog, and RequestContextScope id") {
        DashboardConfig bad_setup = dash;
        bad_setup.plan.setup_sql = "NOT VALID SQL AT ALL;";
        auto args = crow::json::load(R"({"panel":"p1"})");
        RequestContext rc;
        std::memcpy(rc.request_id.data(), "req-0123456789abcdef", 20);
        RequestContextScope scope(&rc);

        auto r_setup = DashboardExecutor::execute(bad_setup, args, {}, false, *db);
        REQUIRE_FALSE(r_setup.success);
        REQUIRE(r_setup.http_status == 500);
        REQUIRE_THAT(r_setup.error_message, Catch::Matchers::ContainsSubstring("req-0123456789abcdef"));

        DashboardConfig slow = dash;
        slow.plan.tabs[0].panels[0].sql =
            "SELECT count(*) FROM range(1000000) a, range(1000000) b WHERE a.range + b.range = 123456";
        auto r_timeout = DashboardExecutor::execute(slow, args, {}, false, *db, std::chrono::milliseconds(50));
        REQUIRE_FALSE(r_timeout.success);
        REQUIRE(r_timeout.http_status == 504);
        REQUIRE_THAT(r_timeout.error_message, Catch::Matchers::ContainsSubstring("timed out"));
    }

    db->shutdown();
}

TEST_CASE("DashboardAppHandler::buildUiResourceMeta honors connect_src override", "[dashboards][mcp-app]") {
    auto def_meta = DashboardAppHandler::buildUiResourceMeta("https://outpost.local:8443");
    auto def_parsed = crow::json::load(def_meta.dump());
    REQUIRE(def_parsed);
    REQUIRE(def_parsed["ui"]["csp"]["resourceDomains"].size() == 1);
    REQUIRE(std::string(def_parsed["ui"]["csp"]["resourceDomains"][0].s()) == "https://outpost.local:8443");
    REQUIRE(def_parsed["ui"]["csp"]["connectDomains"].size() == 1);
    REQUIRE(std::string(def_parsed["ui"]["csp"]["connectDomains"][0].s()) == "https://outpost.local:8443");

    auto none_meta = DashboardAppHandler::buildUiResourceMeta("https://outpost.local:8443", std::string("'none'"));
    auto none_parsed = crow::json::load(none_meta.dump());
    REQUIRE(none_parsed);
    REQUIRE(none_parsed["ui"]["csp"]["resourceDomains"].size() == 0);
    REQUIRE(none_parsed["ui"]["csp"]["connectDomains"].size() == 0);

    auto custom_meta =
        DashboardAppHandler::buildUiResourceMeta("https://outpost.local:8443", std::string("https://api.example.com"));
    auto custom_parsed = crow::json::load(custom_meta.dump());
    REQUIRE(custom_parsed);
    REQUIRE(custom_parsed["ui"]["csp"]["connectDomains"].size() == 1);
    REQUIRE(std::string(custom_parsed["ui"]["csp"]["connectDomains"][0].s()) == "https://api.example.com");
}
