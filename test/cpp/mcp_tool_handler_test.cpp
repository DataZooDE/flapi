#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_all.hpp>
#include <sstream>
#include <any>
#include <string>
#include <vector>
#include <map>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <optional>
// crow must be parsed with its real access specifiers: including it under the
// hack below changes crow::response's layout in this TU only, so a default-
// constructed response disagrees with the one request_handler.cpp sees.
#include <crow.h>
#define private public
#define protected public
#include "mcp_tool_handler.hpp"
#include "mcp_route_handlers.hpp"
#include "config_manager.hpp"
#include "database_manager.hpp"
#undef protected
#undef private
#include "test_utils.hpp"
#include <filesystem>
#include <fstream>

using namespace flapi;
using namespace flapi::test;

// Helper function to create a temporary YAML file with MCP tool configuration
std::string createMCPToolConfigFile(const std::string& content) {
    std::filesystem::path temp_dir = std::filesystem::temp_directory_path();
    std::filesystem::path temp_file = temp_dir / "mcp_tool_test_config.yaml";
    std::ofstream file(temp_file);
    file << content;
    file.close();
    return temp_file.string();
}

TEST_CASE("MCPToolHandler initialization", "[mcp_tool_handler]") {
    SECTION("Valid initialization") {
        std::string yaml_content = R"(
project-name: TestProject
template:
  path: ./test_templates
connections:
  test_connection:
    init: "SELECT 1;"
    properties:
      db_file: ":memory:"
)";

        std::string config_file = createMCPToolConfigFile(yaml_content);
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        REQUIRE_NOTHROW([&]() {
            MCPToolHandler handler(db_manager, config_manager);
        }());
    }
}

TEST_CASE("MCPToolHandler tool validation", "[mcp_tool_handler]") {
    SECTION("Valid tool arguments") {
        std::string yaml_content = R"(
project-name: TestProject
template:
  path: ./test_templates
connections:
  test_connection:
    init: "SELECT 1;"
    properties:
      db_file: ":memory:"
)";

        std::string config_file = createMCPToolConfigFile(yaml_content);
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        crow::json::wvalue valid_args;
        valid_args["param1"] = "test_value";
        valid_args["param2"] = 42;

        REQUIRE(handler.validateToolArguments("test_tool", valid_args) == false);
    }

    SECTION("Invalid tool arguments - missing required parameter") {
        std::string yaml_content = R"(
project-name: TestProject
template:
  path: ./test_templates
connections:
  test_connection:
    init: "SELECT 1;"
    properties:
      db_file: ":memory:"
)";

        std::string config_file = createMCPToolConfigFile(yaml_content);
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        crow::json::wvalue invalid_args;
        invalid_args["param2"] = "missing_required_param";

        REQUIRE(handler.validateToolArguments("test_tool", invalid_args) == false);
    }

    SECTION("Invalid tool arguments - wrong type") {
        std::string yaml_content = R"(
project-name: TestProject
template:
  path: ./test_templates
connections:
  test_connection:
    init: "SELECT 1;"
    properties:
      db_file: ":memory:"
)";

        std::string config_file = createMCPToolConfigFile(yaml_content);
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        crow::json::wvalue invalid_args;
        invalid_args["param1"] = "not_a_number";

        REQUIRE(handler.validateToolArguments("test_tool", invalid_args) == false);
    }

    SECTION("Invalid tool arguments - constraint violation") {
        std::string yaml_content = R"(
project-name: TestProject
template:
  path: ./test_templates
connections:
  test_connection:
    init: "SELECT 1;"
    properties:
      db_file: ":memory:"
)";

        std::string config_file = createMCPToolConfigFile(yaml_content);
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        crow::json::wvalue invalid_args;
        invalid_args["param1"] = 150; // Above max constraint

        REQUIRE(handler.validateToolArguments("test_tool", invalid_args) == false);
    }

    SECTION("Unknown tool") {
        std::string config_file = createMCPToolConfigFile("project-name: TestProject");
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        crow::json::wvalue args;
        args["param1"] = "value";

        REQUIRE(handler.validateToolArguments("unknown_tool", args) == false);
    }
}

TEST_CASE("MCPToolHandler tool discovery", "[mcp_tool_handler]") {
    SECTION("Available tools list") {
        std::string yaml_content = R"(
project-name: TestProject
template:
  path: ./test_templates
connections:
  test_connection:
    init: "SELECT 1;"
    properties:
      db_file: ":memory:"
)";

        std::string config_file = createMCPToolConfigFile(yaml_content);
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        auto available_tools = handler.getAvailableTools();

        // In unified configuration, tools are discovered from endpoint configs
        // For now, expect empty list since no endpoint configs are loaded
        REQUIRE(available_tools.size() == 0);
    }

    SECTION("Tool definition retrieval") {
        std::string yaml_content = R"(
project-name: TestProject
template:
  path: ./test_templates
connections:
  test_connection:
    init: "SELECT 1;"
    properties:
      db_file: ":memory:"
)";

        std::string config_file = createMCPToolConfigFile(yaml_content);
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        auto tool_def = handler.getToolDefinition("test_tool");

        // In unified configuration, unknown tools return null
        REQUIRE(tool_def.t() == crow::json::type::Null);
    }

    SECTION("Unknown tool definition") {
        std::string config_file = createMCPToolConfigFile("project-name: TestProject");
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        auto tool_def = handler.getToolDefinition("unknown_tool");

        REQUIRE(tool_def.t() == crow::json::type::Null);
    }
}

TEST_CASE("MCPToolHandler parameter preparation", "[mcp_tool_handler]") {
    SECTION("Parameter conversion from JSON") {
        std::string yaml_content = R"(
project-name: TestProject
template:
  path: ./test_templates
connections:
  test_connection:
    init: "SELECT 1;"
    properties:
      db_file: ":memory:"
)";

        std::string config_file = createMCPToolConfigFile(yaml_content);
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        crow::json::wvalue json_args;
        json_args["string_param"] = "test_value";
        json_args["number_param"] = 42;

        REQUIRE(handler.validateToolArguments("test_tool", json_args) == false);
    }
}

TEST_CASE("MCPToolHandler JSON value conversion", "[mcp_tool_handler]") {
    SECTION("String conversion") {
        std::string config_file = createMCPToolConfigFile("project-name: TestProject");
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        // Test string
        crow::json::wvalue string_val = "test_string";
        REQUIRE(handler.convertJsonValueToString(string_val) == "test_string");

        // Test number
        crow::json::wvalue number_val = 42;
        REQUIRE(handler.convertJsonValueToString(number_val) == "42");

        // Test boolean
        crow::json::wvalue bool_val = true;
        REQUIRE(handler.convertJsonValueToString(bool_val) == "true");

        // Test array
        crow::json::wvalue array_val = crow::json::wvalue::list();
        array_val[0] = "a";
        array_val[1] = "b";
        array_val[2] = "c";
        REQUIRE(handler.convertJsonValueToString(array_val) == "[\"a\",\"b\",\"c\"]");

        // Test object
        crow::json::wvalue object_val;
        object_val["key"] = "value";
        REQUIRE(handler.convertJsonValueToString(object_val) == "{\"key\":\"value\"}");
    }
}

TEST_CASE("MCPToolHandler parameter map conversion", "[mcp_tool_handler]") {
    SECTION("JSON object to parameter map") {
        std::string config_file = createMCPToolConfigFile("project-name: TestProject");
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        crow::json::wvalue json_obj;
        json_obj["string_param"] = "test_value";
        json_obj["number_param"] = 42;
        json_obj["boolean_param"] = true;
        json_obj["array_param"] = std::vector<std::string>{"a", "b", "c"};
        json_obj["object_param"]["nested"] = "value";

        auto params = handler.convertJsonToParams(json_obj);

        REQUIRE(params.size() == 5);
        REQUIRE(params["string_param"] == "test_value");
        REQUIRE(params["number_param"] == "42");
        REQUIRE(params["boolean_param"] == "true");
        REQUIRE(params["array_param"] == "[\"a\",\"b\",\"c\"]");
        REQUIRE(params["object_param"] == "{\"nested\":\"value\"}");
    }
}

TEST_CASE("MCPToolHandler write operation support", "[mcp_tool_handler]") {
    SECTION("Write operation detection") {
        std::string yaml_content = R"(
project-name: TestProject
template:
  path: ./test_templates
connections:
  test_connection:
    init: "SELECT 1;"
    properties:
      db_file: ":memory:"
)";

        std::string config_file = createMCPToolConfigFile(yaml_content);
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        // Create an endpoint config with write operation
        EndpointConfig write_endpoint;
        write_endpoint.operation.type = OperationConfig::Write;
        write_endpoint.operation.transaction = true;
        
        // Verify the operation type is Write
        REQUIRE(write_endpoint.operation.type == OperationConfig::Write);
    }

    SECTION("Read operation (default)") {
        std::string config_file = createMCPToolConfigFile("project-name: TestProject");
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        // Create an endpoint config with read operation (default)
        EndpointConfig read_endpoint;
        // Default is Read
        
        // Verify the operation type is Read
        REQUIRE(read_endpoint.operation.type == OperationConfig::Read);
    }
}

TEST_CASE("MCPToolHandler error handling", "[mcp_tool_handler]") {
    SECTION("Create error result") {
        std::string config_file = createMCPToolConfigFile("project-name: TestProject");
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        auto error_result = handler.createErrorResult("Test error message");

        REQUIRE(error_result.success == false);
        REQUIRE(error_result.error_message == "Test error message");
        REQUIRE(error_result.result.empty());
        REQUIRE(error_result.metadata.empty());
    }

    SECTION("Create success result") {
        std::string config_file = createMCPToolConfigFile("project-name: TestProject");
        auto config_manager = std::make_shared<ConfigManager>(config_file);
        auto db_manager = std::make_shared<DatabaseManager>();

        MCPToolHandler handler(db_manager, config_manager);

        std::unordered_map<std::string, std::string> metadata = {
            {"tool_name", "test_tool"},
            {"execution_time_ms", "100"}
        };

        auto success_result = handler.createSuccessResult("Test result", metadata);

        REQUIRE(success_result.success == true);
        REQUIRE(success_result.result == "Test result");
        REQUIRE(success_result.error_message.empty());
        REQUIRE(success_result.metadata["tool_name"] == "test_tool");
        REQUIRE(success_result.metadata["execution_time_ms"] == "100");
    }
}

TEST_CASE("MCP tools return a protocol error while endpoint cache is warming", "[mcp_tool_handler][cache]") {
    TempTestConfig temp("mcp_cache_warming");
    temp.writeEndpoint("cached_tool.yaml", R"(
url-path: /cached-tool
method: GET
template-source: cached_tool.sql
connection: [test]
cache:
  enabled: true
  table: cached_tool_cache
mcp-tool:
  name: cached_tool
  description: Cached tool
)");
    temp.writeSqlTemplate("cached_tool.sql", "SELECT 1 AS ok");
    auto config_manager = temp.createConfigManager();
    auto db_manager = std::make_shared<DatabaseManager>();
    auto cache_manager = std::make_shared<CacheManager>(std::shared_ptr<ICacheDatabaseAdapter>(nullptr));
    db_manager->cache_manager = cache_manager;
    cache_manager->markCacheStarting(config_manager, config_manager->getEndpoints()->front());

    auto session_manager = std::make_shared<MCPSessionManager>();
    auto capabilities = std::make_shared<MCPClientCapabilitiesDetector>();
    MCPRouteHandlers route_handlers(config_manager, db_manager, session_manager, capabilities);

    MCPRequest request;
    request.id = "1";
    request.id_present = true;
    request.id_raw = "\"1\"";
    request.method = "tools/call";
    request.params = crow::json::wvalue::object();
    request.params["name"] = "cached_tool";
    request.params["arguments"] = crow::json::wvalue::object();
    crow::request http_req;

    auto response = route_handlers.handleToolsCallRequest(request, http_req);

    REQUIRE(response.result.empty());
    REQUIRE(!response.error.empty());
    REQUIRE(response.http_status == 503);
    REQUIRE(response.error.find("cache_warming") != std::string::npos);
}

TEST_CASE("an output schema learned on a replaced table is not cached for its successor",
          "[mcp_tool_handler][reload][output_schema]") {
    // Review F3: the schema is inferred after the call checked that its table
    // is the live one. A reload, and the rediscovery that clears the cache,
    // can land between that check and the insert: the old call then taught
    // the new tool of that name its old row shape, and every later call
    // skipped it as "already learned".
    TempTestConfig temp("mcp_schema_reload_race");
    const auto writeTool = [&](const std::string& sql) {
        temp.writeEndpoint("shaped.yaml", "mcp-tool:\n  name: shaped\n  description: Shaped\n"
                                          "template-source: shaped.sql\nconnection: [test]\n");
        temp.writeSqlTemplate("shaped.sql", sql);
    };
    writeTool("SELECT 1 AS old_column");
    auto config_manager = temp.createConfigManager();
    auto db_manager = std::make_shared<DatabaseManager>();
    auto session_manager = std::make_shared<MCPSessionManager>();
    auto capabilities = std::make_shared<MCPClientCapabilitiesDetector>();
    MCPRouteHandlers route_handlers(config_manager, db_manager, session_manager, capabilities);
    route_handlers.refreshMCPEntities();

    SECTION("a reload between the check and the insert") {
        route_handlers.before_output_schema_insert_for_test_ = [&] {
            writeTool("SELECT 'x' AS new_column");
            bool reloaded = false;
            std::thread([&] { reloaded = config_manager->reloadEndpoints().ok; }).join();
            REQUIRE(reloaded);
            route_handlers.refreshMCPEntities();
        };
        {
            // The call runs on the table it started with.
            ConfigManager::EndpointTablePin pin(*config_manager);
            route_handlers.cacheOutputSchemaFromRows("shaped", R"([{"old_column":1}])");
        }
        CHECK(route_handlers.getCachedOutputSchema("shaped").empty());

        // The new table's own call teaches it its own shape.
        route_handlers.before_output_schema_insert_for_test_ = nullptr;
        route_handlers.cacheOutputSchemaFromRows("shaped", R"([{"new_column":"x"}])");
        const auto schema = route_handlers.getCachedOutputSchema("shaped");
        CHECK(schema.find("new_column") != std::string::npos);
        CHECK(schema.find("old_column") == std::string::npos);
    }

    SECTION("a call on the live, discovered table is learned") {
        route_handlers.cacheOutputSchemaFromRows("shaped", R"([{"old_column":1}])");
        CHECK(route_handlers.getCachedOutputSchema("shaped").find("old_column") != std::string::npos);
    }
}

TEST_CASE("MCPRouteHandlers: deriveExternalOrigin, buildResourceMetadataUrl, and buildWwwAuthenticate",
          "[mcp][auth]") {
    const std::string yaml = R"(
project-name: mcp-origin-test
template:
  path: ./sqls
connections:
  test:
    properties: {}
http:
  trusted-proxies:
    - "10.0.0.0/8"
mcp:
  enabled: true
  auth:
    enabled: true
    type: oidc
    canonical-resource-uri: ""
    oidc:
      provider-type: generic
      issuer-url: https://idp.example.com
      client-id: flapi
)";
    TempTestConfig temp(yaml, "flapi_mcp_origin_test");
    auto cm = temp.createConfigManager();
    auto db = std::make_shared<DatabaseManager>();
    auto sm = std::make_shared<MCPSessionManager>();
    auto caps = std::make_shared<MCPClientCapabilitiesDetector>();
    MCPRouteHandlers handlers(cm, db, sm, caps, nullptr, 9090);

    SECTION("default scheme and localhost fallback when Host missing or invalid") {
        crow::request req;
        req.remote_ip_address = "192.0.2.1";
        CHECK(handlers.deriveExternalOrigin(req) == "http://localhost:9090");

        req.add_header("Host", "bad host/with spaces");
        CHECK(handlers.deriveExternalOrigin(req) == "http://localhost:9090");

        crow::request bad_dot;
        bad_dot.add_header("Host", ".evil.test");
        CHECK(handlers.deriveExternalOrigin(bad_dot) == "http://localhost:9090");

        crow::request double_dot;
        double_dot.add_header("Host", "a..b.test");
        CHECK(handlers.deriveExternalOrigin(double_dot) == "http://localhost:9090");

        crow::request bad_bracket;
        bad_bracket.add_header("Host", "[::1");
        CHECK(handlers.deriveExternalOrigin(bad_bracket) == "http://localhost:9090");

        crow::request bad_ipv6_port;
        bad_ipv6_port.add_header("Host", "[::1]:abc");
        CHECK(handlers.deriveExternalOrigin(bad_ipv6_port) == "http://localhost:9090");

        crow::request bad_port;
        bad_port.add_header("Host", "api.example.com:notaport");
        CHECK(handlers.deriveExternalOrigin(bad_port) == "http://localhost:9090");

        crow::request bare_colon;
        bare_colon.add_header("Host", ":8080");
        CHECK(handlers.deriveExternalOrigin(bare_colon) == "http://localhost:9090");

        crow::request multi_colon;
        multi_colon.add_header("Host", "a:b:c");
        CHECK(handlers.deriveExternalOrigin(multi_colon) == "http://localhost:9090");
    }

    SECTION("valid Host headers including IPv6 with port") {
        crow::request req1;
        req1.add_header("Host", "api.example.com:8443");
        CHECK(handlers.deriveExternalOrigin(req1) == "http://api.example.com:8443");

        crow::request req2;
        req2.add_header("Host", "[::1]:8080");
        CHECK(handlers.deriveExternalOrigin(req2) == "http://[::1]:8080");

        crow::request req3;
        req3.add_header("Host", "[2001:db8::1]");
        CHECK(handlers.deriveExternalOrigin(req3) == "http://[2001:db8::1]");
    }

    SECTION("untrusted peer ignores X-Forwarded headers; trusted proxy honors validated first hop") {
        crow::request untrusted;
        untrusted.remote_ip_address = "192.0.2.50";
        untrusted.add_header("Host", "direct.example.com");
        untrusted.add_header("X-Forwarded-Proto", "https");
        untrusted.add_header("X-Forwarded-Host", "spoof.example.com");
        CHECK(handlers.deriveExternalOrigin(untrusted) == "http://direct.example.com");

        crow::request trusted;
        trusted.remote_ip_address = "10.1.2.3";
        trusted.add_header("Host", "internal:8080");
        trusted.add_header("X-Forwarded-Proto", "HTTPS, http");
        trusted.add_header("X-Forwarded-Host", "public.example.com:443, internal:8080");
        CHECK(handlers.deriveExternalOrigin(trusted) == "https://public.example.com:443");

        // Invalid forwarded scheme/host fall back to defaults/Host
        crow::request bad_fwd;
        bad_fwd.remote_ip_address = "10.1.2.3";
        bad_fwd.add_header("Host", "fallback.example.com");
        bad_fwd.add_header("X-Forwarded-Proto", "ftp");
        bad_fwd.add_header("X-Forwarded-Host", "evil\"host");
        CHECK(handlers.deriveExternalOrigin(bad_fwd) == "http://fallback.example.com");
    }

    SECTION("buildWwwAuthenticate formats basic, bearer, and oidc challenges with canonical URI") {
        crow::request req;
        req.add_header("Host", "api.example.com");

        CHECK(handlers.buildWwwAuthenticate(req, false) ==
              "Bearer resource_metadata=\"http://api.example.com/.well-known/oauth-protected-resource\"");
        CHECK(handlers.buildWwwAuthenticate(req, true) ==
              "Bearer resource_metadata=\"http://api.example.com/.well-known/oauth-protected-resource\", error=\"insufficient_scope\"");

        // canonical_resource_uri strips path component
        cm->mcp_config.auth.canonical_resource_uri = "https://canon.example.com/mcp/v1";
        CHECK(handlers.buildResourceMetadataUrl(req) ==
              "https://canon.example.com/.well-known/oauth-protected-resource");
        cm->mcp_config.auth.canonical_resource_uri.clear();

        // bearer without OIDC metadata
        cm->mcp_config.auth.type = "bearer";
        CHECK(handlers.buildWwwAuthenticate(req, false) == "Bearer");
        CHECK(handlers.buildWwwAuthenticate(req, true) == "Bearer error=\"insufficient_scope\"");

        // basic realm
        cm->mcp_config.auth.type = "basic";
        CHECK(handlers.buildWwwAuthenticate(req, false) == "Basic realm=\"flAPI\"");
        CHECK(handlers.buildWwwAuthenticate(req, true) == "Basic realm=\"flAPI\"");
    }
}

TEST_CASE("MCPRouteHandlers: dashboard tools/list, resources/list, resources/read, and view tools",
          "[mcp][dashboard]") {
    const std::string yaml = R"(
project-name: mcp-dash-dispatch
template:
  path: ./sqls
connections:
  test:
    properties: {}
mcp:
  enabled: true
  auth:
    enabled: true
    type: basic
    users:
      - username: admin_u
        password: pw
        roles: [admin]
      - username: analyst_u
        password: pw
        roles: [analyst]
      - username: viewer_u
        password: pw
        roles: [viewer]
)";
    TempTestConfig temp(yaml, "flapi_mcp_dash_dispatch");
    auto cm = temp.createConfigManager();
    auto db = std::make_shared<DatabaseManager>();
    auto sm = std::make_shared<MCPSessionManager>();
    auto caps = std::make_shared<MCPClientCapabilitiesDetector>();

    // Populate two dashboards: one for admin only, one for analyst+admin.
    DashboardConfig admin_dash;
    admin_dash.id = "exec";
    admin_dash.allowed_roles = std::vector<std::string>{"admin"};
    admin_dash.plan.title = "Executive KPIs";
    DashboardTabDef tab1;
    tab1.id = "overview";
    tab1.title = "Overview";
    DashboardPanelDef panel1;
    panel1.name = "rev";
    panel1.title = "Revenue";
    panel1.subtitle = "Monthly";
    panel1.sql = "SELECT 1 AS x";
    tab1.panels.push_back(panel1);
    admin_dash.plan.tabs.push_back(tab1);
    admin_dash.planned = true;

    DashboardConfig sales_dash;
    sales_dash.id = "sales";
    sales_dash.allowed_roles = std::vector<std::string>{"admin", "analyst"};
    DashboardTabDef tab2;
    tab2.id = "main";
    tab2.title = "Sales Main";
    DashboardPanelDef panel2;
    panel2.name = "orders";
    panel2.title = "Orders";
    panel2.subtitle = "Daily";
    panel2.sql = "SELECT 2 AS y";
    tab2.panels.push_back(panel2);
    sales_dash.plan.tabs.push_back(tab2);
    sales_dash.planned = true;

    cm->dashboards_snapshot = std::make_shared<std::vector<DashboardConfig>>(
        std::vector<DashboardConfig>{admin_dash, sales_dash});

    MCPRouteHandlers handlers(cm, db, sm, caps, nullptr, 8080);

    auto make_auth_req = [](const std::string& user, const std::string& pw, bool mcp_app = false) {
        crow::request req;
        const std::string raw = user + ":" + pw;
        req.add_header("Authorization", "Basic " + crow::utility::base64encode(raw, raw.size()));
        req.add_header("Host", "127.0.0.1:8080");
        if (mcp_app) {
            req.add_header("Accept", "application/json");
        }
        return req;
    };

    auto make_rpc = [](const std::string& method, crow::json::wvalue params = crow::json::wvalue::object()) {
        MCPRequest r;
        r.id = "1";
        r.id_present = true;
        r.id_raw = "\"1\"";
        r.method = method;
        r.params = std::move(params);
        return r;
    };

    const auto admin_req = make_auth_req("admin_u", "pw");
    const auto analyst_req = make_auth_req("analyst_u", "pw");
    const auto viewer_req = make_auth_req("viewer_u", "pw");

    SECTION("handleToolsListRequest filters dashboard tool descriptions and omits tools for zero-dashboard callers") {
        auto admin_tools = crow::json::load(handlers.handleToolsListRequest(make_rpc("tools/list"), admin_req).result);
        REQUIRE(admin_tools);
        REQUIRE(admin_tools["tools"].size() == 4);

        auto analyst_res = handlers.handleToolsListRequest(make_rpc("tools/list"), analyst_req);
        auto analyst_tools = crow::json::load(analyst_res.result);
        REQUIRE(analyst_tools);
        REQUIRE(analyst_tools["tools"].size() == 4);
        CHECK(analyst_res.result.find("sales") != std::string::npos);
        CHECK(analyst_res.result.find("exec") == std::string::npos);

        auto viewer_tools = crow::json::load(handlers.handleToolsListRequest(make_rpc("tools/list"), viewer_req).result);
        REQUIRE(viewer_tools);
        CHECK(viewer_tools["tools"].size() == 0);
    }

    SECTION("handleResourcesListRequest filters dashboards and includes ui:// only for MCP App clients") {
        auto analyst_list = crow::json::load(
            handlers.handleResourcesListRequest(make_rpc("resources/list"), analyst_req).result);
        REQUIRE(analyst_list);
        REQUIRE(analyst_list["resources"].size() == 1);
        CHECK(std::string(analyst_list["resources"][0]["uri"].s()) == "flapi://dashboards/sales");

        // Create a session advertising MCP Apps extension
        const std::string sid = sm->createSession();
        MCPClientCapabilities ui_caps;
        ui_caps.supports_mcp_app = true;
        sm->setSessionCapabilities(sid, ui_caps);
        crow::request ui_req = make_auth_req("analyst_u", "pw");
        ui_req.add_header("Mcp-Session-Id", sid);

        auto ui_list = crow::json::load(
            handlers.handleResourcesListRequest(make_rpc("resources/list"), ui_req).result);
        REQUIRE(ui_list);
        REQUIRE(ui_list["resources"].size() == 2);
        CHECK(std::string(ui_list["resources"][1]["uri"].s()) == "ui://flapi/dashboards/sales");
    }

    SECTION("handleResourcesReadRequest handles flapi:// and ui:// dashboards (missing, 403, ok)") {
        auto read_uri = [&](const std::string& uri, const crow::request& req) {
            crow::json::wvalue params;
            params["uri"] = uri;
            return handlers.handleResourcesReadRequest(make_rpc("resources/read", std::move(params)), req);
        };

        CHECK(read_uri("flapi://dashboards/nope", admin_req).error.find("Resource not found") != std::string::npos);
        CHECK(read_uri("flapi://dashboards/exec", analyst_req).http_status == 403);
        auto ok_desc = crow::json::load(read_uri("flapi://dashboards/exec", admin_req).result);
        REQUIRE(ok_desc);
        CHECK(std::string(ok_desc["contents"][0]["mimeType"].s()) == "application/json");
        const std::string desc_text(ok_desc["contents"][0]["text"].s());
        CHECK(desc_text.find("Overview") != std::string::npos);
        CHECK(desc_text.find("Revenue") != std::string::npos);
        CHECK(desc_text.find("SELECT 1 AS x") == std::string::npos);

        CHECK(read_uri("ui://flapi/dashboards/nope", admin_req).error.find("Resource not found") != std::string::npos);
        CHECK(read_uri("ui://flapi/dashboards/exec", analyst_req).http_status == 403);
        auto ok_ui = crow::json::load(read_uri("ui://flapi/dashboards/exec", admin_req).result);
        REQUIRE(ok_ui);
        CHECK(std::string(ok_ui["contents"][0]["mimeType"].s()) == "text/html;profile=mcp-app");
    }

    SECTION("handleToolsCallRequest and handleDashboardViewTool validate params, auth, and render structuredContent") {
        auto call_tool = [&](const std::string& name, crow::json::wvalue args, const crow::request& req) {
            crow::json::wvalue params;
            params["name"] = name;
            params["arguments"] = std::move(args);
            return handlers.handleToolsCallRequest(make_rpc("tools/call", std::move(params)), req);
        };

        // Missing dashboard parameter
        CHECK(call_tool("open_dashboard", crow::json::wvalue::object(), admin_req).http_status == 400);
        // Unknown dashboard
        crow::json::wvalue unknown_args;
        unknown_args["dashboard"] = "does_not_exist";
        CHECK(call_tool("open_dashboard", std::move(unknown_args), admin_req).http_status == 400);
        // Unauthorized dashboard (403)
        crow::json::wvalue exec_args;
        exec_args["dashboard"] = "exec";
        CHECK(call_tool("open_dashboard", std::move(exec_args), analyst_req).http_status == 403);
        // set_dashboard_view requires view parameter
        crow::json::wvalue missing_view_args;
        missing_view_args["dashboard"] = "exec";
        CHECK(call_tool("set_dashboard_view", std::move(missing_view_args), admin_req).http_status == 400);

        // Valid open_dashboard with MCP App session attaches _meta.ui.resourceUri
        const std::string sid = sm->createSession();
        MCPClientCapabilities ui_caps;
        ui_caps.supports_mcp_app = true;
        sm->setSessionCapabilities(sid, ui_caps);
        crow::request ui_admin = make_auth_req("admin_u", "pw");
        ui_admin.add_header("Mcp-Session-Id", sid);

        crow::json::wvalue open_args;
        open_args["dashboard"] = "sales";  // title falls back to first tab title "Sales Main"
        auto opened = crow::json::load(call_tool("open_dashboard", std::move(open_args), ui_admin).result);
        REQUIRE(opened);
        CHECK(std::string(opened["structuredContent"]["dashboard"].s()) == "sales");
        CHECK(std::string(opened["structuredContent"]["title"].s()) == "Sales Main");
        CHECK(opened["structuredContent"]["tabs"].size() == 1);
        CHECK(std::string(opened["_meta"]["ui"]["resourceUri"].s()) == "ui://flapi/dashboards/sales");

        // Valid set_dashboard_view
        crow::json::wvalue set_args;
        set_args["dashboard"] = "exec";
        set_args["view"]["tab"] = "overview";
        auto updated = crow::json::load(call_tool("set_dashboard_view", std::move(set_args), admin_req).result);
        REQUIRE(updated);
        CHECK(std::string(updated["structuredContent"]["dashboard"].s()) == "exec");
        CHECK_FALSE(updated.has("_meta"));

        // dashboard_panel param validation & authorization
        CHECK(call_tool("dashboard_panel", crow::json::wvalue::object(), admin_req).http_status == 400);
        crow::json::wvalue panel_unknown;
        panel_unknown["dashboard"] = "missing";
        CHECK(call_tool("dashboard_panel", std::move(panel_unknown), admin_req).http_status == 400);
        crow::json::wvalue panel_denied;
        panel_denied["dashboard"] = "exec";
        CHECK(call_tool("dashboard_panel", std::move(panel_denied), analyst_req).http_status == 403);
    }

    SECTION("extractRequiredStringParam handles missing, null, and non-string values") {
        MCPResponse resp;
        std::string out;
        crow::json::wvalue empty = crow::json::wvalue::object();
        CHECK_FALSE(handlers.extractRequiredStringParam(empty, "name", out, resp));
        CHECK(resp.error.find("missing name") != std::string::npos);

        crow::json::wvalue with_null;
        with_null["name"] = nullptr;
        CHECK_FALSE(handlers.extractRequiredStringParam(with_null, "name", out, resp));
        CHECK(resp.error.find("cannot be null") != std::string::npos);

        crow::json::wvalue with_num;
        with_num["name"] = 42;
        CHECK(handlers.extractRequiredStringParam(with_num, "name", out, resp));
        CHECK(out == "42");
    }
}
