#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

#include "dashboard_config.hpp"
#include "dashboard_loader.hpp"
#include "dashboard_executor.hpp"
#include "database_manager.hpp"
#include "config_manager.hpp"
#include "external_access_policy.hpp"

using Catch::Matchers::ContainsSubstring;

namespace flapi {
namespace test {

namespace {

struct TempDashboardDir {
    std::filesystem::path dir;
    explicit TempDashboardDir(const std::string& prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        std::random_device rd;
        dir = std::filesystem::temp_directory_path() /
              (prefix + "_" + std::to_string(stamp) + "_" + std::to_string(rd()));
        std::filesystem::create_directories(dir / "dashboards");
        std::filesystem::create_directories(dir / "sqls");
    }
    ~TempDashboardDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    void writeFile(const std::filesystem::path& rel, const std::string& content) const {
        auto full = dir / rel;
        std::filesystem::create_directories(full.parent_path());
        std::ofstream out(full);
        out << content;
    }
};

}  // namespace

TEST_CASE("DashboardLoader: parses dashboard YAML and resolves SQL script (#307)", "[dashboards][loader]") {
    TempDashboardDir tmp("dash_parse");
    tmp.writeFile("dashboards/carrier.sql", "-- @vars route strategy\nSELECT 1 AS ok;\n");
    tmp.writeFile("sqls/carrier.yaml", R"(
dashboard:
  id: carrier-decision
  source: ../dashboards/carrier.sql
  connection: [ncr]
  allowed-roles: [planner, viewer]
  vars: [route, strategy]
  max-rows: 250
  redact-columns: [internal_cost]
)");
    LocalFileProvider provider;
    ExtendedYamlParser parser;
    auto cfg = DashboardLoader::parseFromFile(
        (tmp.dir / "sqls/carrier.yaml").string(), tmp.dir, parser, provider);
    REQUIRE(cfg.id == "carrier-decision");
    REQUIRE(cfg.connections == std::vector<std::string>{"ncr"});
    REQUIRE(cfg.allowed_roles.has_value());
    REQUIRE(*cfg.allowed_roles == std::vector<std::string>{"planner", "viewer"});
    REQUIRE(cfg.vars_allowlist == std::vector<std::string>{"route", "strategy"});
    REQUIRE(cfg.max_rows == 250);
    REQUIRE(cfg.redact_columns == std::vector<std::string>{"internal_cost"});
    REQUIRE(cfg.script_sql.find("SELECT 1 AS ok") != std::string::npos);
    REQUIRE(cfg.resourceUri() == "flapi://dashboards/carrier-decision");
}

TEST_CASE("DashboardLoader: planAndLint enforces contract, fails on lint errors, and generates resource JSON (#307)",
          "[dashboards][loader]") {
    DashboardConfig cfg;
    cfg.id = "carrier-decision";
    cfg.script_sql = "-- dummy script";
    cfg.vars_allowlist = {"route"};

    SECTION("lint error throws naming panel and message") {
        auto query_fn = [](const std::string& sql, const std::string&) -> std::string {
            if (sql.find("anofox_lint_dashboard") != std::string::npos) {
                return R"([{"severity":"error","panel":"bad_chart","message":"unknown column foo"}])";
            }
            return "{}";
        };
        REQUIRE_THROWS_WITH(
            DashboardLoader::planAndLint(cfg, query_fn),
            ContainsSubstring("bad_chart") && ContainsSubstring("unknown column foo"));
    }

    SECTION("valid plan builds tabs, panels, vars, and describing resource JSON") {
        auto query_fn = [](const std::string& sql, const std::string&) -> std::string {
            if (sql.find("anofox_lint_dashboard") != std::string::npos) {
                return R"([{"severity":"warning","panel":"unnamed_1","message":"panel addressed by position"}])";
            }
            return R"JSON({
                "version": "1.0",
                "setup_sql": "CREATE TEMP TABLE t AS SELECT 'north' AS route, 95.5 AS pct",
                "tabs": [{
                    "id": "overview",
                    "title": "Overview",
                    "panels": [{
                        "name": "on_time",
                        "title": "On-Time Rate",
                        "subtitle": "By route",
                        "kind": "bar",
                        "sql": "SELECT route, pct FROM t WHERE route = getvariable('route')",
                        "roles": {"route": "dimension", "pct": "measure", "__layout": "wide"}
                    }]
                }],
                "vars": [
                    {"name": "route", "type": "string", "default": "north", "options": ["north", "south"]},
                    {"name": "secret_var", "type": "string", "default": "x", "options": ["x"]}
                ]
            })JSON";
        };
        DashboardLoader::planAndLint(cfg, query_fn);
        REQUIRE(cfg.planned);
        REQUIRE(cfg.lint_findings.size() == 1);
        REQUIRE(cfg.lint_findings[0].severity == "warning");
        REQUIRE(cfg.plan.tabs.size() == 1);
        REQUIRE(cfg.plan.findPanel("on_time") != nullptr);

        const std::string res_json = serializeDescribingResourceJson(cfg);
        auto parsed = crow::json::load(res_json);
        REQUIRE(parsed);
        REQUIRE(std::string(parsed["id"].s()) == "carrier-decision");
        REQUIRE(parsed["tabs"].size() == 1);
        // The renderer gets the panel's kind and every role key, its own "__" keys included.
        REQUIRE(parsed["tabs"][0]["panels"][0].has("kind"));
        REQUIRE(std::string(parsed["tabs"][0]["panels"][0]["kind"].s()) == "bar");
        REQUIRE(std::string(parsed["tabs"][0]["panels"][0]["roles"]["__layout"].s()) == "wide");
        REQUIRE(parsed["vars"].size() == 1);  // filtered by vars_allowlist = {"route"}
        REQUIRE(std::string(parsed["vars"][0]["name"].s()) == "route");
        // Security: never expose raw SQL internals in the describing resource
        REQUIRE(res_json.find("CREATE TEMP TABLE") == std::string::npos);
        REQUIRE(res_json.find("getvariable") == std::string::npos);
    }

    SECTION("V-12: planAndLint rejects empty/duplicate tab ids, duplicate panel names, unknown var types, and non-scalar defaults") {
        auto run_plan = [&](const std::string& plan_json) {
            DashboardConfig d;
            d.id = "bad-plan";
            d.script_sql = "-- dummy";
            auto qfn = [&](const std::string& sql, const std::string&) -> std::string {
                if (sql.find("anofox_lint_dashboard") != std::string::npos) {
                    return "[]";
                }
                return plan_json;
            };
            DashboardLoader::planAndLint(d, qfn);
        };

        REQUIRE_THROWS(run_plan(R"({"version":"1.0","tabs":[{"id":"","panels":[{"name":"p1","sql":"SELECT 1"}]}]})"));
        REQUIRE_THROWS(run_plan(R"({"version":"1.0","tabs":[{"id":"t1","panels":[{"name":"p1","sql":"SELECT 1"}]},{"id":"t1","panels":[{"name":"p2","sql":"SELECT 2"}]}]})"));
        REQUIRE_THROWS(run_plan(R"({"version":"1.0","tabs":[{"id":"t1","panels":[{"name":"dup","sql":"SELECT 1"}]},{"id":"t2","panels":[{"name":"dup","sql":"SELECT 2"}]}]})"));
        REQUIRE_THROWS(run_plan(R"({"version":"1.0","tabs":[{"id":"t1","panels":[{"name":"p1","sql":"SELECT 1"}]}],"vars":[{"name":"x","type":"float64"}]})"));
        REQUIRE_THROWS(run_plan(R"({"version":"1.0","tabs":[{"id":"t1","panels":[{"name":"p1","sql":"SELECT 1"}]}],"vars":[{"name":"x","type":"string","default":{"nested":1}}]})"));
    }

    SECTION("V-20: max-rows conversion error names dashboard id and tool schemas set additionalProperties: false") {
        TempDashboardDir tmp("dash_bad_maxrows");
        tmp.writeFile("dashboards/x.sql", "SELECT 1;\n");
        tmp.writeFile("dashboards/x.yaml", R"(
dashboard:
  id: bad-rows-dash
  source: x.sql
  connection: [ncr]
  max-rows: not_a_number
)");
        LocalFileProvider provider;
        ExtendedYamlParser parser;
        REQUIRE_THROWS_WITH(
            DashboardLoader::parseFromFile((tmp.dir / "dashboards/x.yaml").string(), tmp.dir, parser, provider),
            ContainsSubstring("bad-rows-dash") && ContainsSubstring("max-rows"));

        for (const auto& schema : {
                 buildDashboardPanelInputSchema(),
                 buildOpenDashboardInputSchema(),
                 buildSetDashboardViewInputSchema(),
                 buildRenderDashboardViewInputSchema(),
             }) {
            auto parsed = crow::json::load(schema.dump());
            REQUIRE(parsed);
            REQUIRE(parsed.has("additionalProperties"));
            REQUIRE(parsed["additionalProperties"].b() == false);
        }
    }

    SECTION("symlink containment: parseFromFile rejects source symlink escaping project_base_dir") {
        TempDashboardDir outside("dash_outside");
        outside.writeFile("secret.sql", "SELECT 'secret';\n");
        TempDashboardDir tmp("dash_sym");
        std::error_code ec;
        std::filesystem::create_symlink(outside.dir / "secret.sql", tmp.dir / "dashboards/leak.sql", ec);
        if (!ec) {
            tmp.writeFile("dashboards/leak.yaml", R"(
dashboard:
  id: sym-dash
  source: leak.sql
  connection: [ncr]
)");
            LocalFileProvider provider;
            ExtendedYamlParser parser;
            REQUIRE_THROWS(
                DashboardLoader::parseFromFile((tmp.dir / "dashboards/leak.yaml").string(), tmp.dir, parser, provider));
        }
    }
}

TEST_CASE("DashboardExecutor: validates vars/roles and executes isolated connection-scoped queries (#308)",
          "[dashboards][executor]") {
    TempDashboardDir tmp("dash_exec");
    tmp.writeFile("flapi.yaml", R"(
project-name: dash-exec-test
template:
  path: ./sqls
connections:
  inmem:
    properties:
      database: ':memory:'
)");
    auto cm = std::make_shared<ConfigManager>(tmp.dir / "flapi.yaml");
    cm->loadConfig();
    auto db = std::make_shared<DatabaseManager>();
    db->initializeDBManagerFromConfig(cm);

    DashboardConfig dash;
    dash.id = "carrier-decision";
    dash.connections = {"inmem"};
    dash.allowed_roles = std::vector<std::string>{"planner"};
    dash.max_rows = 2;
    dash.redact_columns = {"secret_note"};
    dash.planned = true;
    dash.plan.version = "1.0";
    dash.plan.setup_sql =
        "CREATE TEMP TABLE shipments(carrier VARCHAR, route VARCHAR, on_time_pct DOUBLE, secret_note VARCHAR);"
        "INSERT INTO shipments VALUES "
        "('FastAir', 'EU-US', 98.2, 'cost=10'), "
        "('SeaLine', 'EU-US', 81.0, 'cost=20'), "
        "('RailCo', 'EU-US', 90.5, 'cost=30'), "
        "('LocalJet', 'APAC', 99.0, 'cost=40');";
    DashboardTabDef tab;
    tab.id = "main";
    tab.title = "Main";
    DashboardPanelDef panel;
    panel.name = "carrier_perf";
    panel.title = "Carrier Performance";
    panel.subtitle = "Filtered by route";
    panel.sql = "SELECT carrier, on_time_pct, secret_note FROM shipments WHERE route = getvariable('route') ORDER BY carrier";
    panel.roles_json = R"({"carrier":"dimension","on_time_pct":"measure"})";
    tab.panels.push_back(panel);
    dash.plan.tabs.push_back(tab);
    dash.plan.vars.push_back({"route", "string", "EU-US", true, {"EU-US", "APAC"}});

    SECTION("unauthorized caller gets 403") {
        auto args = crow::json::load(R"({"dashboard":"carrier-decision","panel":"carrier_perf"})");
        auto res = DashboardExecutor::execute(dash, args, {"viewer"}, /*mcp_auth_enabled=*/true, *db);
        REQUIRE_FALSE(res.success);
        REQUIRE(res.http_status == 403);
    }

    SECTION("invalid var option returns 400 / -32602 naming the variable") {
        auto args = crow::json::load(
            R"({"dashboard":"carrier-decision","panel":"carrier_perf","view":{"vars":{"route":"' OR 1=1--"}}})");
        auto res = DashboardExecutor::execute(dash, args, {"planner"}, true, *db);
        REQUIRE_FALSE(res.success);
        REQUIRE(res.http_status == 400);
        REQUIRE(res.error_code == -32602);
        REQUIRE(res.error_message.find("route") != std::string::npos);
    }

    SECTION("valid execution shapes max-rows, redacts columns, and preserves SELECT column order") {
        auto args = crow::json::load(
            R"({"dashboard":"carrier-decision","panel":"carrier_perf","view":{"vars":{"route":"EU-US"}}})");
        auto res = DashboardExecutor::execute(dash, args, {"planner"}, true, *db);
        REQUIRE(res.success);
        auto sc = crow::json::load(res.structured_json);
        REQUIRE(sc);
        REQUIRE(sc["truncated"].b() == true);
        REQUIRE(sc["row_count"].i() == 2);
        REQUIRE(sc["columns"].size() == 3);
        REQUIRE(std::string(sc["columns"][0].s()) == "carrier");
        REQUIRE(std::string(sc["columns"][1].s()) == "on_time_pct");
        REQUIRE(std::string(sc["columns"][2].s()) == "secret_note");
        REQUIRE(std::string(sc["rows"][0]["secret_note"].s()) == "<redacted>");
        // Column order preserved in raw JSON
        auto p0 = res.structured_json.find("\"carrier\"");
        auto p1 = res.structured_json.find("\"on_time_pct\"");
        auto p2 = res.structured_json.find("\"secret_note\"");
        REQUIRE(p0 < p1);
        REQUIRE(p1 < p2);
    }

    SECTION("trailing SQL line comment wraps safely") {
        DashboardConfig comment_dash = dash;
        comment_dash.plan.tabs[0].panels[0].sql =
            "SELECT carrier, on_time_pct, secret_note FROM shipments\n"
            "WHERE route = getvariable('route')\n"
            "-- trailing comment without newline";
        auto args = crow::json::load(
            R"({"dashboard":"carrier-decision","panel":"carrier_perf","view":{"vars":{"route":"EU-US"}}})");
        auto res = DashboardExecutor::execute(comment_dash, args, {"planner"}, true, *db);
        REQUIRE(res.success);
        REQUIRE(res.row_count == 2);
    }

    SECTION("restricted external-access refuses INSTALL/LOAD/CREATE SECRET in setup_sql and panel sql") {
        struct RestrictedGuard {
            bool prev;
            explicit RestrictedGuard(bool enabled) : prev(ExternalAccessRestricted()) {
                SetExternalAccessRestricted(enabled);
            }
            ~RestrictedGuard() { SetExternalAccessRestricted(prev); }
        } guard(true);

        DashboardConfig bad_setup = dash;
        bad_setup.plan.setup_sql = "INSTALL httpfs; " + dash.plan.setup_sql;
        auto args = crow::json::load(
            R"({"dashboard":"carrier-decision","panel":"carrier_perf","view":{"vars":{"route":"EU-US"}}})");
        auto res_setup = DashboardExecutor::execute(bad_setup, args, {"planner"}, true, *db);
        REQUIRE_FALSE(res_setup.success);
        REQUIRE(res_setup.error_message.find("INSTALL") != std::string::npos);

        DashboardConfig bad_panel = dash;
        bad_panel.plan.tabs[0].panels[0].sql = "CREATE SECRET s (TYPE s3); SELECT 1";
        auto res_panel = DashboardExecutor::execute(bad_panel, args, {"planner"}, true, *db);
        REQUIRE_FALSE(res_panel.success);
        REQUIRE(res_panel.error_message.find("CREATE SECRET") != std::string::npos);
    }

    SECTION("V-16: rejects fractional and exponent page.limit / page.offset") {
        for (const char* payload : {
                 R"({"dashboard":"carrier-decision","panel":"carrier_perf","page":{"limit":1.5}})",
                 R"({"dashboard":"carrier-decision","panel":"carrier_perf","page":{"limit":1e2}})",
                 R"({"dashboard":"carrier-decision","panel":"carrier_perf","page":{"offset":1.5}})",
             }) {
            auto bad_page = crow::json::load(payload);
            auto r = DashboardExecutor::execute(dash, bad_page, {"planner"}, true, *db);
            REQUIRE_FALSE(r.success);
            REQUIRE(r.error_code == -32602);
            REQUIRE(r.http_status == 400);
        }
    }

    SECTION("V-09: sanitizes raw DuckDB execution errors instead of exposing table/column names") {
        DashboardConfig err_dash = dash;
        err_dash.plan.tabs[0].panels[0].sql = "SELECT private_col_secret FROM missing_internal_tbl_abc";
        auto args = crow::json::load(R"({"dashboard":"carrier-decision","panel":"carrier_perf"})");
        auto r = DashboardExecutor::execute(err_dash, args, {"planner"}, true, *db);
        REQUIRE_FALSE(r.success);
        REQUIRE(r.error_message.find("missing_internal_tbl_abc") == std::string::npos);
        REQUIRE(r.error_message.find("private_col_secret") == std::string::npos);
    }

    db->shutdown();
}

TEST_CASE("DashboardExecutor: V-11 holds serialised access on serialize-access connections",
          "[dashboards][executor]") {
    TempDashboardDir tmp("dash_serial");
    tmp.writeFile("flapi.yaml", R"(
project-name: dash-serial-test
template:
  path: ./sqls
connections:
  ser:
    serialize-access: true
    init: |
      CREATE TABLE _serial_probe (id INT PRIMARY KEY, v INT);
      INSERT INTO _serial_probe VALUES (1, 0);
    properties:
      database: ':memory:'
)");
    auto cm = std::make_shared<ConfigManager>(tmp.dir / "flapi.yaml");
    cm->loadConfig();
    auto db = std::make_shared<DatabaseManager>();
    db->initializeDBManagerFromConfig(cm);

    DashboardConfig dash;
    dash.id = "serial-dash";
    dash.connections = {"ser"};
    dash.planned = true;
    dash.plan.version = "1.0";
    dash.plan.setup_sql = "UPDATE _serial_probe SET v = v + 1 WHERE id = 1;";
    DashboardTabDef tab;
    tab.id = "main";
    DashboardPanelDef p;
    p.name = "p1";
    p.sql = "SELECT v FROM _serial_probe WHERE id = 1";
    tab.panels.push_back(p);
    dash.plan.tabs.push_back(tab);

    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; ++t) {
        workers.emplace_back([&]() {
            for (int i = 0; i < 5; ++i) {
                auto args = crow::json::load(R"({"dashboard":"serial-dash","panel":"p1"})");
                auto r = DashboardExecutor::execute(dash, args, {}, false, *db);
                if (!r.success) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    REQUIRE(failures.load() == 0);
    db->shutdown();
}

TEST_CASE("ConfigManager: V-06 reload CAS race, cross-type cleanup, asset version check, and ui-assets-dir '..' rejection",
          "[dashboards][loader]") {
    SECTION("rejects '..' in dashboards.ui-assets-dir") {
        TempDashboardDir tmp("dash_ui_dotdot");
        tmp.writeFile("flapi.yaml", R"(
project-name: dash-dotdot
template:
  path: ./sqls
dashboards:
  ui-assets-dir: ../outside
connections:
  inmem:
    properties:
      database: ':memory:'
)");
        auto cm = std::make_shared<ConfigManager>(tmp.dir / "flapi.yaml");
        REQUIRE_THROWS_AS(cm->loadConfig(), ConfigurationError);
    }

    SECTION("reloadEndpointFile cleans up stale entries on dashboard <-> endpoint switch and checks asset version") {
        TempDashboardDir tmp("dash_reload_switch");
        tmp.writeFile("ui-assets/manifest.json", R"({"version":"1.0","entry":"app.js"})");
        tmp.writeFile("ui-assets/app.js", "console.log(1);");
        tmp.writeFile("sqls/morph.sql", "SELECT 1 AS ok;\n");
        tmp.writeFile("sqls/morph.yaml", R"(
url-path: /morph
method: GET
template-source: morph.sql
connection: [inmem]
)");
        tmp.writeFile("flapi.yaml", R"(
project-name: dash-morph
template:
  path: ./sqls
dashboards:
  ui-assets-dir: ./ui-assets
connections:
  inmem:
    properties:
      database: ':memory:'
)");
        auto cm = std::make_shared<ConfigManager>(tmp.dir / "flapi.yaml");
        cm->loadConfig();
        cm->setDashboardPlanner([](DashboardConfig& d) {
            d.planned = true;
            d.plan.version = d.script_sql.find("VER_1_1") != std::string::npos ? "1.1" : "1.0";
            DashboardTabDef t;
            t.id = "main";
            DashboardPanelDef p;
            p.name = "p1";
            p.sql = "SELECT 1";
            t.panels.push_back(p);
            d.plan.tabs.push_back(t);
        });
        REQUIRE(cm->endpointsSnapshot()->size() == 1);
        REQUIRE(cm->liveDashboardsSnapshot()->empty());

        // Switch endpoint -> dashboard via reloadEndpointFile
        tmp.writeFile("sqls/morph.yaml", R"(
dashboard:
  id: morphed-dash
  source: morph.sql
  connection: [inmem]
)");
        auto r1 = cm->reloadEndpointFile(tmp.dir / "sqls/morph.yaml");
        REQUIRE(r1.ok);
        REQUIRE(cm->endpointsSnapshot()->empty());
        REQUIRE(cm->liveDashboardsSnapshot()->size() == 1);

        // Reloading with mismatched plan version (1.1 vs manifest 1.0) must be rejected
        tmp.writeFile("sqls/morph.sql", "-- VER_1_1\nSELECT 1 AS ok;\n");
        auto r_bad_ver = cm->reloadEndpointFile(tmp.dir / "sqls/morph.yaml");
        REQUIRE_FALSE(r_bad_ver.ok);
        REQUIRE(cm->getDashboardById("morphed-dash").has_value());

        // Switch dashboard -> endpoint via reloadEndpointFile
        tmp.writeFile("sqls/morph.yaml", R"(
url-path: /morph2
method: GET
template-source: morph.sql
connection: [inmem]
)");
        auto r2 = cm->reloadEndpointFile(tmp.dir / "sqls/morph.yaml");
        REQUIRE(r2.ok);
        REQUIRE(cm->endpointsSnapshot()->size() == 1);
        REQUIRE(cm->liveDashboardsSnapshot()->empty());
    }

    SECTION("reloadEndpoints refuses swap when dashboards_snapshot changed concurrently") {
        TempDashboardDir tmp("dash_reload_cas");
        tmp.writeFile("sqls/d1.sql", "SELECT 1 AS ok;\n");
        tmp.writeFile("sqls/d1.yaml", R"(
dashboard:
  id: d1
  source: d1.sql
  connection: [inmem]
)");
        tmp.writeFile("sqls/d2.sql", "SELECT 2 AS ok;\n");
        tmp.writeFile("flapi.yaml", R"(
project-name: dash-cas
template:
  path: ./sqls
connections:
  inmem:
    properties:
      database: ':memory:'
)");
        auto cm = std::make_shared<ConfigManager>(tmp.dir / "flapi.yaml");
        cm->loadConfig();
        std::atomic<bool> injected{false};
        cm->setDashboardPlanner([&](DashboardConfig& d) {
            d.planned = true;
            d.plan.version = "1.0";
            DashboardTabDef t;
            t.id = "main";
            DashboardPanelDef p;
            p.name = "p1";
            p.sql = "SELECT 1";
            t.panels.push_back(p);
            d.plan.tabs.push_back(t);
            if (!injected.exchange(true)) {
                tmp.writeFile("sqls/d2.yaml", R"(
dashboard:
  id: d2
  source: d2.sql
  connection: [inmem]
)");
                auto concurrent = cm->reloadEndpointFile(tmp.dir / "sqls/d2.yaml");
                REQUIRE(concurrent.ok);
            }
        });

        auto res = cm->reloadEndpoints();
        REQUIRE(res.outcome == EndpointsReloadResult::Outcome::Conflict);
        // Concurrent dashboard d2 must still be preserved!
        REQUIRE(cm->getDashboardById("d2").has_value());
    }
}

TEST_CASE("DashboardLoader: helpers, resolveScriptPath, descriptions, parse errors, and planAndLintAll",
          "[dashboards][loader]") {
    SECTION("stripEmbedPrefix, normalizeBundleKey, and isValidDashboardSqlIdentifier") {
        REQUIRE(stripEmbedPrefix("embed://ui-assets/app.js") == "ui-assets/app.js");
        REQUIRE(stripEmbedPrefix("local/app.js") == "local/app.js");

        REQUIRE(normalizeBundleKey("embed://./ui-assets/") == "ui-assets");
        REQUIRE(normalizeBundleKey("/ui-assets///") == "ui-assets");
        REQUIRE(normalizeBundleKey("././dir/sub/") == "dir/sub");

        REQUIRE(isValidDashboardSqlIdentifier("_valid_1"));
        REQUIRE(isValidDashboardSqlIdentifier("RouteName"));
        REQUIRE_FALSE(isValidDashboardSqlIdentifier(""));
        REQUIRE_FALSE(isValidDashboardSqlIdentifier("1bad"));
        REQUIRE_FALSE(isValidDashboardSqlIdentifier("bad-name"));
        REQUIRE_FALSE(isValidDashboardSqlIdentifier("bad name"));
    }

    SECTION("resolveScriptPath handles remote, embed://, bundled, project base fallback, and traversal") {
        TempDashboardDir tmp("dash_resolve");
        tmp.writeFile("root_dash.sql", "SELECT 'from-root';\n");
        LocalFileProvider provider;
        ExtendedYamlParser parser;

        // Relative path found in project_base_dir (not in yaml_dir)
        tmp.writeFile("sqls/from_root.yaml", R"(
dashboard:
  id: root-ref
  source: root_dash.sql
  connection: [ncr]
)");
        auto cfg_root = DashboardLoader::parseFromFile(
            (tmp.dir / "sqls/from_root.yaml").string(), tmp.dir, parser, provider);
        REQUIRE(cfg_root.script_sql.find("from-root") != std::string::npos);

        // Absolute path inside project_base_dir succeeds; outside throws
        const std::string abs_inside = (tmp.dir / "root_dash.sql").string();
        auto abs_yaml = YAML::Load("dashboard:\n  id: abs-ok\n  source: " + abs_inside + "\n  connection: ncr\n");
        auto cfg_abs = DashboardLoader::parseFromYaml(abs_yaml, tmp.dir / "sqls", tmp.dir, "inline.yaml", provider);
        REQUIRE(cfg_abs.script_sql.find("from-root") != std::string::npos);

        TempDashboardDir outside("dash_resolve_out");
        outside.writeFile("out.sql", "SELECT 'outside';\n");
        auto bad_abs_yaml = YAML::Load(
            "dashboard:\n  id: abs-bad\n  source: " + (outside.dir / "out.sql").string() + "\n  connection: ncr\n");
        REQUIRE_THROWS_WITH(
            DashboardLoader::parseFromYaml(bad_abs_yaml, tmp.dir / "sqls", tmp.dir, "inline.yaml", provider),
            ContainsSubstring("escapes project base directory"));

        // Relative traversal escapes project_base_dir (both existing and missing fallback)
        auto bad_rel_yaml = YAML::Load(
            "dashboard:\n  id: rel-bad\n  source: ../../does-not-exist.sql\n  connection: ncr\n");
        REQUIRE_THROWS_WITH(
            DashboardLoader::parseFromYaml(bad_rel_yaml, tmp.dir / "sqls", tmp.dir, "inline.yaml", provider),
            ContainsSubstring("escapes project base directory"));

        // Missing file inside base dir throws script file not found
        auto missing_yaml = YAML::Load(
            "dashboard:\n  id: missing-sql\n  source: nonexistent.sql\n  connection: ncr\n");
        REQUIRE_THROWS_WITH(
            DashboardLoader::parseFromYaml(missing_yaml, tmp.dir / "sqls", tmp.dir, "inline.yaml", provider),
            ContainsSubstring("script file not found"));

        // embed:// and remote URL bypass filesystem lookup via fake provider
        struct StubProvider : public IFileProvider {
            std::map<std::string, std::string> files;
            std::string ReadFile(const std::string& path) override { return files.at(path); }
            bool FileExists(const std::string& path) override { return files.find(path) != files.end(); }
            std::vector<std::string> ListFiles(const std::string&, const std::string&) override { return {}; }
            bool IsRemotePath(const std::string& path) const override {
                return PathSchemeUtils::IsRemotePath(path);
            }
            std::string GetProviderName() const override { return "stub"; }
        } stub;
        stub.files["dashboards/embedded.sql"] = "SELECT 'embed';";
        stub.files["s3://bucket/remote.sql"] = "SELECT 'remote';";

        auto embed_yaml = YAML::Load(
            "dashboard:\n  id: embed-dash\n  source: embed://dashboards/embedded.sql\n  connection: ncr\n");
        auto cfg_embed = DashboardLoader::parseFromYaml(embed_yaml, tmp.dir, tmp.dir, "e.yaml", stub);
        REQUIRE(cfg_embed.script_sql == "SELECT 'embed';");

        auto remote_yaml = YAML::Load(
            "dashboard:\n  id: remote-dash\n  source: s3://bucket/remote.sql\n  connection: ncr\n");
        auto cfg_remote = DashboardLoader::parseFromYaml(remote_yaml, tmp.dir, tmp.dir, "r.yaml", stub);
        REQUIRE(cfg_remote.script_sql == "SELECT 'remote';");

        // Bundled mode resolves relative path from yaml_dir
        struct BundleGuard {
            std::shared_ptr<const ArchiveEntries> prev;
            explicit BundleGuard(std::shared_ptr<const ArchiveEntries> next)
                : prev(FileProviderFactory::GetBundleContents()) {
                FileProviderFactory::SetBundleContents(std::move(next));
            }
            ~BundleGuard() { FileProviderFactory::SetBundleContents(prev); }
        };
        auto entries = std::make_shared<ArchiveEntries>();
        const std::string bundled_sql = "SELECT 'bundled';";
        entries->emplace("dash/main.sql",
                         std::vector<std::uint8_t>(bundled_sql.begin(), bundled_sql.end()));
        stub.files["dash/main.sql"] = bundled_sql;
        {
            BundleGuard bg(entries);
            auto b_yaml = YAML::Load(
                "dashboard:\n  id: bundled-dash\n  source: main.sql\n  connection: ncr\n");
            auto cfg_b = DashboardLoader::parseFromYaml(b_yaml, "dash", "", "dash/main.yaml", stub);
            REQUIRE(cfg_b.script_sql == bundled_sql);
        }
    }

    SECTION("buildDashboardListSuffix and buildCompactDashboardIdSuffix via tool descriptions") {
        DashboardConfig empty_dash;
        empty_dash.id = "empty-d";
        empty_dash.planned = true;

        DashboardConfig full_dash;
        full_dash.id = "full-d";
        full_dash.planned = true;
        DashboardTabDef t1;
        t1.id = "t1";
        t1.panels.push_back({"p1", "Panel One", "", "", "SELECT 1", {}, "{}"});
        t1.panels.push_back({"p2", "p2", "", "", "SELECT 2", {}, "{}"});
        DashboardTabDef t2;
        t2.id = "t2";
        full_dash.plan.tabs = {t1, t2};
        full_dash.plan.vars = {
            {"route", "string", "EU", true, {"EU", "US"}},
            {"top_n", "integer", "10", true, {"5", "10"}},
        };

        const std::vector<DashboardConfig> list = {empty_dash, full_dash};
        const std::string panel_desc = buildDashboardToolDescription(list);
        REQUIRE_THAT(panel_desc, ContainsSubstring("empty-d (tabs: none; panels: none)"));
        REQUIRE_THAT(panel_desc, ContainsSubstring("full-d (tabs: t1, t2; panels: p1 [Panel One], p2; vars: route, top_n)"));

        for (const std::string desc : {
                 buildOpenDashboardToolDescription(list),
                 buildSetDashboardViewToolDescription(list),
                 buildRenderDashboardViewToolDescription(list),
             }) {
            REQUIRE_THAT(desc, ContainsSubstring("Dashboards: empty-d, full-d."));
        }
    }

    SECTION("parseFromFile and parseFromYaml reject all malformed YAML shapes") {
        TempDashboardDir tmp("dash_parse_errs");
        tmp.writeFile("dashboards/ok.sql", "SELECT 1;\n");
        LocalFileProvider provider;
        ExtendedYamlParser parser;

        REQUIRE_THROWS_WITH(
            DashboardLoader::parseFromFile((tmp.dir / "missing.yaml").string(), tmp.dir, parser, provider),
            ContainsSubstring("Failed to parse dashboard YAML"));

        for (const char* bad_yaml : {
                 "url-path: /not-a-dashboard\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\nextra: true\n",
                 "dashboard: not-a-map\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  bogus: 1\n",
                 "dashboard:\n  source: dashboards/ok.sql\n  connection: ncr\n",
                 "dashboard:\n  id: 'bad id!'\n  source: dashboards/ok.sql\n  connection: ncr\n",
                 "dashboard:\n  id: d1\n  connection: ncr\n",
                 "dashboard:\n  id: d1\n  source: ''\n  connection: ncr\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: []\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: {a: b}\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: [{a: b}]\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  allowed-roles: admin\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  allowed-roles: [{a: 1}]\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  vars: route\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  vars: [{a: 1}]\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  max-rows: 0\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  max-rows: [1]\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  timeout-s: 0\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  timeout-s: 3601\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  timeout-s: [10]\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  redact-columns: col\n",
                 "dashboard:\n  id: d1\n  source: dashboards/ok.sql\n  connection: ncr\n  redact-columns: [{a: 1}]\n",
             }) {
            CAPTURE(bad_yaml);
            YAML::Node node = YAML::Load(bad_yaml);
            REQUIRE_THROWS(DashboardLoader::parseFromYaml(node, tmp.dir, tmp.dir, "bad.yaml", provider));
        }

        // Valid timeout-s and scalar connection
        YAML::Node ok_node = YAML::Load(
            "dashboard:\n  id: ok_d\n  source: dashboards/ok.sql\n  connection: ncr\n  timeout-s: 45\n");
        auto ok_cfg = DashboardLoader::parseFromYaml(ok_node, tmp.dir, tmp.dir, "ok.yaml", provider);
        REQUIRE(ok_cfg.timeout == std::chrono::seconds(45));
        REQUIRE(ok_cfg.connections == std::vector<std::string>{"ncr"});
    }

    SECTION("planAndLint error branches and typed var / panel kind inference") {
        auto run = [](DashboardConfig& d, const std::string& lint, const std::string& plan) {
            auto qfn = [&](const std::string& sql, const std::string&) -> std::string {
                if (sql.find("anofox_lint_dashboard") != std::string::npos) {
                    return lint;
                }
                return plan;
            };
            DashboardLoader::planAndLint(d, qfn);
        };

        auto check_throws = [&](const std::string& lint, const std::string& plan,
                                const std::vector<std::string>& allowlist = {}) {
            DashboardConfig d;
            d.id = "err-d";
            d.script_sql = "-- x";
            d.vars_allowlist = allowlist;
            REQUIRE_THROWS(run(d, lint, plan));
        };

        // Invalid lint JSON & multiple combined errors
        check_throws("{bad", R"({"version":"1.0","tabs":[]})");
        check_throws(R"([{"severity":"error","message":"e1"},{"severity":"error","panel":"p2","message":"e2"}])",
                     R"({"version":"1.0","tabs":[]})");

        // Invalid plan JSON, unsupported version, missing tabs
        check_throws("[]", "[]");
        check_throws("[]", R"({"version":"2.0","tabs":[]})");
        check_throws("[]", R"({"version":"1.0"})");

        // Panel errors
        check_throws("[]", R"({"version":"1.0","tabs":[{"id":"t1","panels":[{"name":"","sql":"SELECT 1"}]}]})");
        check_throws("[]", R"({"version":"1.0","tabs":[{"id":"t1","panels":[{"name":"p1","sql":""}]}]})");

        // Var errors
        check_throws("[]", R"({"version":"1.0","tabs":[],"vars":[{"name":"1bad"}]})");
        check_throws("[]", R"({"version":"1.0","tabs":[],"vars":[{"name":"x"},{"name":"x"}]})");
        check_throws("[]", R"({"version":"1.0","tabs":[],"vars":[{"name":"x","type":123}]})");
        check_throws("[]", R"({"version":"1.0","tabs":[],"vars":[{"name":"x","options":"not-arr"}]})");
        check_throws("[]", R"({"version":"1.0","tabs":[],"vars":[{"name":"x","options":[{}]}]})");
        check_throws("[]", R"({"version":"1.0","tabs":[],"vars":[{"name":"x","type":"integer","default":"1.5"}]})");
        check_throws("[]", R"({"version":"1.0","tabs":[],"vars":[{"name":"x","type":"number","default":"NaN"}]})");
        check_throws("[]", R"({"version":"1.0","tabs":[],"vars":[{"name":"x","type":"boolean","default":"yes"}]})");
        check_throws("[]", R"({"version":"1.0","tabs":[],"vars":[{"name":"x","type":"string"}]})", {"missing_var"});

        // Valid plan with empty lint, non-object lint entry, default warning fields, inferred panel kinds, typed vars
        DashboardConfig ok;
        ok.id = "ok-plan";
        ok.script_sql = "-- x";
        run(ok,
            R"(["ignored",{}])",
            R"JSON({
                "version": "1.1",
                "title": "OK Title",
                "tabs": [
                    "skip-non-obj",
                    {
                        "id": "t1",
                        "title": "Tab 1",
                        "panels": [
                            "skip-non-obj",
                            {"name": "p_kind", "viz": "BAR", "sql": "SELECT 1"},
                            {"name": "p_tbl_flag", "sql": "SELECT 2", "roles": {"table": "true"}},
                            {"name": "p_tbl_col", "sql": "SELECT 3", "roles": {"c": "table_column"}}
                        ]
                    }
                ],
                "vars": [
                    "skip-non-obj",
                    {"name": "n", "type": "integer", "default": 5, "options": [5, 10]},
                    {"name": "r", "type": "number", "default": 1.25, "options": [1.25]},
                    {"name": "b", "type": "boolean", "default": true, "options": [true, false]},
                    {"name": "s", "type": "string", "default": null}
                ]
            })JSON");
        REQUIRE(ok.planned);
        REQUIRE(ok.lint_findings.size() == 1);
        REQUIRE(ok.lint_findings[0].severity == "warning");
        REQUIRE(ok.plan.findPanel("p_kind")->kind == "bar");
        REQUIRE(ok.plan.findPanel("p_tbl_flag")->kind == "table");
        REQUIRE(ok.plan.findPanel("p_tbl_col")->kind == "table");
    }

    SECTION("planAndLintAll collects errors or throws depending on collect_errors") {
        TempDashboardDir tmp("dash_plan_all");
        tmp.writeFile("flapi.yaml", R"(
project-name: dash-plan-all
template:
  path: ./sqls
connections:
  inmem:
    properties:
      database: ':memory:'
)");
        auto cm = std::make_shared<ConfigManager>(tmp.dir / "flapi.yaml");
        cm->loadConfig();
        auto db = std::make_shared<DatabaseManager>();
        db->initializeDBManagerFromConfig(cm);

        DashboardConfig d1;
        d1.id = "fail-1";
        d1.connections = {"inmem"};
        d1.script_sql = "SELECT 1";
        DashboardConfig d2 = d1;
        d2.id = "fail-2";

        std::vector<DashboardConfig> dashes = {d1, d2};
        auto errs = DashboardLoader::planAndLintAll(dashes, *db, /*collect_errors=*/true);
        REQUIRE(errs.size() == 2);

        REQUIRE_THROWS(DashboardLoader::planAndLintAll(dashes, *db, /*collect_errors=*/false));
        db->shutdown();
    }
}

}  // namespace test
}  // namespace flapi
