#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include "config_service.hpp"
#include "config_manager.hpp"
#include "path_utils.hpp"
#include <filesystem>
#include <fstream>
#include <chrono>
#include <thread>
#include "shared_database_manager.hpp"

using namespace flapi;
namespace fs = std::filesystem;

namespace {

/**
 * Test fixture for slug/path conversion tests
 */
class SlugTestFixture {
public:
    SlugTestFixture() {
        // Create unique temp directory using high-resolution timestamp and thread ID
        auto timestamp = std::chrono::high_resolution_clock::now().time_since_epoch().count();
        auto thread_id = std::hash<std::thread::id>{}(std::this_thread::get_id());
        temp_dir_ = fs::temp_directory_path() / 
                    ("flapi_slug_test_" + std::to_string(timestamp) + "_" + std::to_string(thread_id));
        fs::create_directories(temp_dir_);
    }
    
    ~SlugTestFixture() {
        if (fs::exists(temp_dir_)) {
            fs::remove_all(temp_dir_);
        }
    }
    
    std::string createMainConfig() {
        auto config_path = temp_dir_ / "flapi.yaml";
        std::ofstream config_file(config_path);
        config_file << "project-name: slug-test\n";
        config_file << "project-description: Test slug conversion\n";
        config_file << "template:\n";
        config_file << "  path: " << temp_dir_.string() << "\n";
        config_file << "connections:\n";
        config_file << "  default:\n";
        config_file << "    init: ':memory:'\n";
        config_file.close();
        return config_path.string();
    }
    
    std::string createSqlTemplate(const std::string& name) {
        auto template_path = temp_dir_ / (name + ".sql");
        std::ofstream template_file(template_path);
        template_file << "SELECT * FROM " << name << " WHERE id = {{params.id}}";
        template_file.close();
        return template_path.string();
    }
    
    std::string createRestEndpoint(const std::string& yaml_name, const std::string& url_path, const std::string& template_path) {
        auto endpoint_path = temp_dir_ / (yaml_name + ".yaml");
        std::ofstream endpoint_file(endpoint_path);
        endpoint_file << "url-path: " << url_path << "\n";
        endpoint_file << "method: GET\n";
        endpoint_file << "template-source: " << template_path << "\n";
        endpoint_file << "connection:\n";
        endpoint_file << "  - default\n";
        endpoint_file.close();
        return endpoint_path.string();
    }
    
    std::string createMcpToolEndpoint(const std::string& yaml_name, const std::string& tool_name, const std::string& template_path) {
        auto endpoint_path = temp_dir_ / (yaml_name + ".yaml");
        std::ofstream endpoint_file(endpoint_path);
        endpoint_file << "mcp-tool:\n";
        endpoint_file << "  name: " << tool_name << "\n";
        endpoint_file << "  description: Test MCP tool\n";
        endpoint_file << "template-source: " << template_path << "\n";
        endpoint_file << "connection:\n";
        endpoint_file << "  - default\n";
        endpoint_file.close();
        return endpoint_path.string();
    }
    
    std::string createMcpResourceEndpoint(const std::string& yaml_name, const std::string& resource_name, const std::string& template_path) {
        auto endpoint_path = temp_dir_ / (yaml_name + ".yaml");
        std::ofstream endpoint_file(endpoint_path);
        endpoint_file << "mcp-resource:\n";
        endpoint_file << "  name: " << resource_name << "\n";
        endpoint_file << "  description: Test MCP resource\n";
        endpoint_file << "template-source: " << template_path << "\n";
        endpoint_file << "connection:\n";
        endpoint_file << "  - default\n";
        endpoint_file.close();
        return endpoint_path.string();
    }
    
    fs::path temp_dir_;
};

} // namespace

// NOTE ON THE EXPECTATIONS IN THIS FILE (#123)
//
// The slug codec changed, so the literal slugs here changed with it. The old
// encoding was not injective: it mapped every internal '/' to '-', every
// non-alphanumeric to '-', collapsed runs and stripped the edges, so "/a-b"
// and "/a/b" both became "a-b" and both decoded to "/a/b" - an endpoint whose
// URL contained a hyphen was addressed as, and rewritten to, a different one.
// "/" and "" likewise both became "empty".
//
// These assertions were therefore pinning the defect, not the contract. They
// are updated rather than kept. What they test - round trips, lookup by slug,
// uniqueness across endpoints - is unchanged.

// ============================================================================
// PathUtils Tests
// ============================================================================

TEST_CASE("PathUtils: Path to slug conversion - simple paths", "[slug][path_utils]") {
    REQUIRE(PathUtils::pathToSlug("/customers/") == "-customers-");
    REQUIRE(PathUtils::pathToSlug("/api/v1/data/") == "-api-v1-data-");
    REQUIRE(PathUtils::pathToSlug("/sap/functions") == "-sap-functions");
    // "/" and "" used to BOTH encode to "empty" - a collision, and one of
    // the reasons the codec was not injective. They are now distinct.
    REQUIRE(PathUtils::pathToSlug("/") == "-");
}

TEST_CASE("PathUtils: Path to slug conversion - edge cases", "[slug][path_utils]") {
    REQUIRE(PathUtils::pathToSlug("") == "empty");  // Empty string becomes "empty"
    REQUIRE(PathUtils::pathToSlug("/single") == "-single");
    REQUIRE(PathUtils::pathToSlug("/multiple/nested/path/") == "-multiple-nested-path-");
}

TEST_CASE("PathUtils: Slug to path conversion - round trip", "[slug][path_utils]") {
    std::vector<std::string> test_paths = {
        "/customers/",
        "/api/v1/data/",
        "/sap/functions",
        "/single",
        "/multiple/nested/path/"
    };
    
    for (const auto& original_path : test_paths) {
        std::string slug = PathUtils::pathToSlug(original_path);
        std::string reconstructed_path = PathUtils::slugToPath(slug);
        REQUIRE(reconstructed_path == original_path);
    }
    
    // Special case: "/" and "" both become "empty" and reconstruct to ""
    REQUIRE(PathUtils::pathToSlug("/") == "-");
    REQUIRE(PathUtils::slugToPath("empty") == "");
}

// ============================================================================
// EndpointConfig::getSlug() Tests
// ============================================================================

TEST_CASE("EndpointConfig: getSlug() for REST endpoints", "[slug][endpoint_config]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("test");
    fixture.createRestEndpoint("test-endpoint", "/customers/", template_path);
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    const auto endpoints = config_manager->getEndpoints();   // pinned snapshot
    REQUIRE(endpoints->size() == 1);
    
    const auto& endpoint = (*endpoints)[0];
    REQUIRE(endpoint.urlPath == "/customers/");
    REQUIRE(endpoint.getSlug() == "-customers-");
}

TEST_CASE("EndpointConfig: getSlug() for MCP tool", "[slug][endpoint_config]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("test");
    fixture.createMcpToolEndpoint("mcp-tool", "customer_lookup", template_path);
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    const auto endpoints = config_manager->getEndpoints();   // pinned snapshot
    REQUIRE(endpoints->size() == 1);
    
    const auto& endpoint = (*endpoints)[0];
    REQUIRE(endpoint.mcp_tool.has_value());
    REQUIRE(endpoint.mcp_tool->name == "customer_lookup");
    REQUIRE(endpoint.getSlug() == "customer_lookup");  // MCP names used as-is
}

TEST_CASE("EndpointConfig: getSlug() for MCP resource", "[slug][endpoint_config]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("test");
    fixture.createMcpResourceEndpoint("mcp-resource", "data_resource", template_path);
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    const auto endpoints = config_manager->getEndpoints();   // pinned snapshot
    REQUIRE(endpoints->size() == 1);
    
    const auto& endpoint = (*endpoints)[0];
    REQUIRE(endpoint.mcp_resource.has_value());
    REQUIRE(endpoint.mcp_resource->name == "data_resource");
    REQUIRE(endpoint.getSlug() == "data_resource");  // MCP names used as-is
}

TEST_CASE("EndpointConfig: getSlug() consistency - multiple REST endpoints", "[slug][endpoint_config]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("test");
    fixture.createRestEndpoint("endpoint1", "/api/v1/customers/", template_path);
    fixture.createRestEndpoint("endpoint2", "/api/v2/products", template_path);
    fixture.createRestEndpoint("endpoint3", "/root", template_path);  // Use "/root" instead of "/"
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    const auto endpoints = config_manager->getEndpoints();   // pinned snapshot
    REQUIRE(endpoints->size() == 3);
    
    // Verify each endpoint has correct slug
    std::map<std::string, std::string> expected_slugs = {
        {"/api/v1/customers/", "-api-v1-customers-"},
        {"/api/v2/products", "-api-v2-products"},
        {"/root", "-root"}
    };
    
    for (const auto& endpoint : *endpoints) {
        auto it = expected_slugs.find(endpoint.urlPath);
        REQUIRE(it != expected_slugs.end());
        REQUIRE(endpoint.getSlug() == it->second);
    }
}

// ============================================================================
// Slug-Based API Lookup Tests
// ============================================================================

TEST_CASE("ConfigService: Slug-based endpoint lookup - REST", "[slug][config_service]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("customers");
    fixture.createRestEndpoint("customers-rest", "/customers/", template_path);
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    EndpointConfigHandler handler(config_manager);
    
    crow::request req;
    auto response = handler.getEndpointConfigBySlug(req, "-customers-");
    
    REQUIRE(response.code == 200);
    
    auto json = crow::json::load(response.body);
    REQUIRE(json);
    REQUIRE(json.has("url-path"));
    REQUIRE(json["url-path"].s() == "/customers/");
}

TEST_CASE("ConfigService: Slug-based endpoint lookup - MCP tool", "[slug][config_service]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("customers");
    fixture.createMcpToolEndpoint("customers-mcp", "customer_lookup", template_path);
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    EndpointConfigHandler handler(config_manager);
    
    crow::request req;
    auto response = handler.getEndpointConfigBySlug(req, "customer_lookup");  // Use MCP name as-is
    
    REQUIRE(response.code == 200);
    
    auto json = crow::json::load(response.body);
    REQUIRE(json);
    REQUIRE(json.has("mcp-tool"));
    REQUIRE(json["mcp-tool"]["name"].s() == "customer_lookup");
}

TEST_CASE("ConfigService: Slug-based endpoint lookup - not found", "[slug][config_service]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("customers");
    fixture.createRestEndpoint("customers-rest", "/customers/", template_path);
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    EndpointConfigHandler handler(config_manager);
    
    crow::request req;
    auto response = handler.getEndpointConfigBySlug(req, "nonexistent-slug");
    
    REQUIRE(response.code == 404);
}

TEST_CASE("ConfigService: Slug-based vs path-based lookup consistency", "[slug][config_service]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("test");
    fixture.createRestEndpoint("test-endpoint", "/api/v1/test/", template_path);
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    EndpointConfigHandler handler(config_manager);
    crow::request req;
    
    // Get via slug
    auto slug_response = handler.getEndpointConfigBySlug(req, "-api-v1-test-");
    REQUIRE(slug_response.code == 200);
    auto slug_json = crow::json::load(slug_response.body);
    
    // Get via legacy path
    auto path_response = handler.getEndpointConfig(req, "/api/v1/test/");
    REQUIRE(path_response.code == 200);
    auto path_json = crow::json::load(path_response.body);
    
    // Both should return the same endpoint
    REQUIRE(slug_json["url-path"].s() == path_json["url-path"].s());
    REQUIRE(slug_json["method"].s() == path_json["method"].s());
}

// ============================================================================
// Mixed REST and MCP Slug Uniqueness Tests
// ============================================================================

TEST_CASE("ConfigService: Slug uniqueness - REST and MCP can coexist", "[slug][config_service]") {
    SlugTestFixture fixture;
    
    std::string template_path1 = fixture.createSqlTemplate("customers_rest");
    std::string template_path2 = fixture.createSqlTemplate("customers_mcp");
    
    // Create REST endpoint with slug "-customers-"
    fixture.createRestEndpoint("customers-rest", "/customers/", template_path1);
    
    // Create MCP tool with name "customer_lookup" (different slug)
    fixture.createMcpToolEndpoint("customers-mcp", "customer_lookup", template_path2);
    
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    EndpointConfigHandler handler(config_manager);
    crow::request req;
    
    // Both endpoints should be accessible via their respective slugs
    auto rest_response = handler.getEndpointConfigBySlug(req, "-customers-");
    REQUIRE(rest_response.code == 200);
    auto rest_json = crow::json::load(rest_response.body);
    REQUIRE(rest_json["url-path"].s() == "/customers/");
    
    auto mcp_response = handler.getEndpointConfigBySlug(req, "customer_lookup");
    REQUIRE(mcp_response.code == 200);
    auto mcp_json = crow::json::load(mcp_response.body);
    REQUIRE(mcp_json["mcp-tool"]["name"].s() == "customer_lookup");
}

TEST_CASE("ConfigService: Complex path slugging", "[slug][config_service]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("complex");
    
    // Create endpoints with various complex paths
    fixture.createRestEndpoint("endpoint1", "/api/v1/customers/orders/", template_path);
    fixture.createRestEndpoint("endpoint2", "/sap/erp/functions/materialize", template_path);
    
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    EndpointConfigHandler handler(config_manager);
    crow::request req;
    
    // Test complex slugs
    auto response1 = handler.getEndpointConfigBySlug(req, "-api-v1-customers-orders-");
    REQUIRE(response1.code == 200);
    auto json1 = crow::json::load(response1.body);
    REQUIRE(json1["url-path"].s() == "/api/v1/customers/orders/");
    
    auto response2 = handler.getEndpointConfigBySlug(req, "-sap-erp-functions-materialize");
    REQUIRE(response2.code == 200);
    auto json2 = crow::json::load(response2.body);
    REQUIRE(json2["url-path"].s() == "/sap/erp/functions/materialize");
}

// ============================================================================
// Template Handler Slug-Based Tests
// ============================================================================

TEST_CASE("TemplateHandler: Slug-based template expand - REST endpoint", "[slug][template_handler]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("test");
    fixture.createRestEndpoint("test-endpoint", "/test/", template_path);
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    TemplateHandler handler(config_manager, flapi::test::SharedDatabaseManager());
    
    crow::request req;
    req.body = R"({"parameters": {"id": {"value": "123"}}})";
    
    auto response = handler.expandTemplateBySlug(req, "-test-");
    
    REQUIRE(response.code == 200);
    auto json = crow::json::load(response.body);
    REQUIRE(json);
    REQUIRE(json.has("expanded"));
}

TEST_CASE("TemplateHandler: Slug-based template expand - MCP tool", "[slug][template_handler]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("test");
    fixture.createMcpToolEndpoint("test-mcp", "test_tool", template_path);
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    TemplateHandler handler(config_manager, flapi::test::SharedDatabaseManager());
    
    crow::request req;
    req.body = R"({"parameters": {"id": {"value": "456"}}})";
    
    auto response = handler.expandTemplateBySlug(req, "test_tool");  // Use MCP name as-is
    
    REQUIRE(response.code == 200);
    auto json = crow::json::load(response.body);
    REQUIRE(json);
    REQUIRE(json.has("expanded"));
}

TEST_CASE("TemplateHandler: Slug-based template test - not found", "[slug][template_handler]") {
    SlugTestFixture fixture;
    
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    TemplateHandler handler(config_manager, flapi::test::SharedDatabaseManager());
    
    crow::request req;
    req.body = R"({"parameters": {}})";
    
    auto response = handler.expandTemplateBySlug(req, "nonexistent");
    
    REQUIRE(response.code == 404);
}

// ============================================================================
// Integration Tests
// ============================================================================

TEST_CASE("Integration: End-to-end slug workflow - REST", "[slug][integration]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("customers");
    fixture.createRestEndpoint("customers-rest", "/api/customers/", template_path);
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    // 1. Find slug from endpoint
    const auto endpoints = config_manager->getEndpoints();   // pinned snapshot
    REQUIRE(endpoints->size() == 1);
    std::string slug = (*endpoints)[0].getSlug();
    REQUIRE(slug == "-api-customers-");
    
    // 2. Use slug to get config
    EndpointConfigHandler endpoint_handler(config_manager);
    crow::request req;
    auto config_response = endpoint_handler.getEndpointConfigBySlug(req, slug);
    REQUIRE(config_response.code == 200);
    
    // 3. Use slug to expand template
    TemplateHandler template_handler(config_manager, flapi::test::SharedDatabaseManager());
    req.body = R"({"parameters": {"id": {"value": "100"}}})";
    auto expand_response = template_handler.expandTemplateBySlug(req, slug);
    REQUIRE(expand_response.code == 200);
}

TEST_CASE("Integration: End-to-end slug workflow - MCP", "[slug][integration]") {
    SlugTestFixture fixture;
    
    std::string template_path = fixture.createSqlTemplate("data");
    fixture.createMcpToolEndpoint("data-mcp", "data_fetcher", template_path);
    std::string config_file = fixture.createMainConfig();
    
    auto config_manager = std::make_shared<ConfigManager>(fs::path(config_file));
    config_manager->loadConfig();
    
    // 1. Find slug from endpoint
    const auto endpoints = config_manager->getEndpoints();   // pinned snapshot
    REQUIRE(endpoints->size() == 1);
    std::string slug = (*endpoints)[0].getSlug();
    REQUIRE(slug == "data_fetcher");  // MCP name used as-is
    
    // 2. Use slug to get config
    EndpointConfigHandler endpoint_handler(config_manager);
    crow::request req;
    auto config_response = endpoint_handler.getEndpointConfigBySlug(req, slug);
    REQUIRE(config_response.code == 200);
    auto json = crow::json::load(config_response.body);
    REQUIRE(json["mcp-tool"]["name"].s() == "data_fetcher");
    
    // 3. Use slug to expand template
    TemplateHandler template_handler(config_manager, flapi::test::SharedDatabaseManager());
    req.body = R"({"parameters": {"id": {"value": "200"}}})";
    auto expand_response = template_handler.expandTemplateBySlug(req, slug);
    REQUIRE(expand_response.code == 200);
}


// ============================================================================
// #123 - the codec must be injective
// ============================================================================

TEST_CASE("a hyphen in a path is not confused with a slash", "[slug][path_utils][gh123]") {
    // The defect. "/a-b" and "/a/b" both encoded to "a-b", so they shared a
    // config-service URL - and slugToPath turned both back into "/a/b", so a
    // GET -> PUT round trip through /api/v1/_config/endpoints/{slug} silently
    // REWROTE "/order-items" to "/order/items".
    REQUIRE(PathUtils::pathToSlug("/a-b") != PathUtils::pathToSlug("/a/b"));
    REQUIRE(PathUtils::slugToPath(PathUtils::pathToSlug("/a-b")) == "/a-b");
    REQUIRE(PathUtils::slugToPath(PathUtils::pathToSlug("/a/b")) == "/a/b");

    // The realistic shape: hyphens in REST paths are entirely ordinary.
    REQUIRE(PathUtils::slugToPath(PathUtils::pathToSlug("/order-items")) == "/order-items");
    REQUIRE(PathUtils::pathToSlug("/order-items") != PathUtils::pathToSlug("/order/items"));
}

TEST_CASE("the root path and the empty path are distinct", "[slug][path_utils][gh123]") {
    // Both used to encode to "empty".
    REQUIRE(PathUtils::pathToSlug("/") != PathUtils::pathToSlug(""));
    REQUIRE(PathUtils::slugToPath(PathUtils::pathToSlug("/")) == "/");
    REQUIRE(PathUtils::slugToPath(PathUtils::pathToSlug("")) == "");
}

TEST_CASE("every path round-trips, including the awkward ones",
          "[slug][path_utils][gh123]") {
    const std::vector<std::string> paths = {
        "/customers/", "/publicis", "/sap/functions", "/", "",
        "/a-b", "/a/b", "//x", "/a%b", "/order-items", "/a/b-c/d",
        "/%2D", "/trailing-", "/-leading", "/a--b",
    };
    for (const auto& path : paths) {
        INFO("path: " << path);
        REQUIRE(PathUtils::slugToPath(PathUtils::pathToSlug(path)) == path);
    }
}

TEST_CASE("distinct paths get distinct slugs", "[slug][path_utils][gh123]") {
    // Injectivity is the property that makes the slug a usable address at all.
    const std::vector<std::string> paths = {
        "/customers/", "/customers", "/a-b", "/a/b", "/", "",
        "/order-items", "/order/items", "/a%b", "/a%2Db", "//x", "/-x",
    };
    std::map<std::string, std::string> seen;
    for (const auto& path : paths) {
        const auto slug = PathUtils::pathToSlug(path);
        const auto existing = seen.find(slug);
        INFO("slug " << slug << " for " << path);
        REQUIRE(existing == seen.end());
        seen[slug] = path;
    }
}

TEST_CASE("the slug alphabet survives the transport", "[slug][path_utils][gh123]") {
    // The first fix for #123 escaped literals as "%2D" / "%25". That is
    // injective on its own, but it collides with the transport's OWN
    // percent-encoding: the CLI sends encodeURIComponent(slug), which turns
    // "%2D" into "%252D", and RFC 3986 6.2.2.2 lets any normaliser decode
    // "%2D" - an unreserved character - back to '-'. A proxy doing that turns
    // "-order%2Ditems" into "-order-items", i.e. "/order/items", and #123's
    // collision reappears behind ordinary infrastructure.
    //
    // The alphabet therefore contains no '%' at all.
    REQUIRE(PathUtils::pathToSlug("/order-items").find('%') == std::string::npos);
    REQUIRE(PathUtils::pathToSlug("/a~b").find('%') == std::string::npos);
    REQUIRE(PathUtils::pathToSlug("/a-b/c-d").find('%') == std::string::npos);

    // And a '-' in a slug still means '/', unambiguously.
    REQUIRE(PathUtils::pathToSlug("/order-items") == "-order~1items");
    REQUIRE(PathUtils::pathToSlug("/order/items") == "-order-items");
    REQUIRE(PathUtils::slugToPath("-order~1items") == "/order-items");
    REQUIRE(PathUtils::slugToPath("-order-items") == "/order/items");

    // A literal tilde round-trips too, or the escape character itself would be
    // the one value the codec could not carry.
    REQUIRE(PathUtils::slugToPath(PathUtils::pathToSlug("/a~b")) == "/a~b");
    REQUIRE(PathUtils::slugToPath(PathUtils::pathToSlug("/~1")) == "/~1");
}

TEST_CASE("slug and path are two explicit forms, not one tolerant decoder",
          "[slug][path_utils][gh123]") {
    // An earlier version made slugToPath prepend a leading '/' when the decode
    // did not start with one, so that a percent-decoded url-path would also
    // resolve. That made 'x' and '-x' BOTH address '/x' - every endpoint had
    // two config-service names again, which is the ambiguity #123 removed.
    //
    // The two forms are now told apart by a property that cannot overlap: a
    // slug never contains '/', because the encoder maps every '/' to '-'.
    REQUIRE(PathUtils::looksLikePath("northwind/products/"));
    REQUIRE_FALSE(PathUtils::looksLikePath("-northwind-products-"));

    SECTION("a slug decodes as a slug") {
        REQUIRE(PathUtils::identifierToPath("-customers-") == "/customers/");
        // Strictly: no leading slash is invented for a slug that did not encode one.
        REQUIRE(PathUtils::identifierToPath("x") == "x");
        REQUIRE(PathUtils::identifierToPath("-x") == "/x");
        REQUIRE(PathUtils::identifierToPath("x") != PathUtils::identifierToPath("-x"));
    }

    SECTION("there is no second, path-shaped name") {
        // identifierToPath used to treat a '/'-bearing identifier as a
        // percent-decoded url-path, and this section asserted that
        // "northwind/products/" resolved to "/northwind/products/". It passed
        // against an input the HTTP surface cannot deliver: the config-service
        // routes are `<string>`, which matches ONE path segment, and Crow
        // percent-decodes before matching - so `customers%2F` 404s before any
        // decoding runs. The tavern case asserting otherwise never passed.
        //
        // One endpoint, one name. Anything containing '/' is not a slug and
        // decodes as the literal characters it contains, not as a path.
        REQUIRE(PathUtils::identifierToPath("northwind/products/") != "/northwind/products/");
    }
}

TEST_CASE("the server agrees with the CLI on every shared case",
          "[slug][path_utils][gh123][fixture]") {
    // test/fixtures/slug_codec.json is read by BOTH this suite and
    // cli/test/unit/url.spec.ts.
    //
    // It exists because the two implementations drifted unnoticed: the CLI
    // shipped '-slash-' while the server used '-slash', and when the server's
    // codec changed the CLI was not updated at all - so every `flapii`
    // config command would have 404'd against the new server. Both binaries
    // ship in the same flapi-io wheel, so the release would have broken its
    // own client.
    //
    // A shared fixture is the cheapest thing that makes that drift a test
    // failure instead of a support ticket.
    const auto fixture_path =
        std::filesystem::path(__FILE__).parent_path().parent_path() /
        "fixtures" / "slug_codec.json";
    INFO("fixture: " << fixture_path.string());
    REQUIRE(std::filesystem::exists(fixture_path));

    std::ifstream in(fixture_path);
    std::stringstream buffer;
    buffer << in.rdbuf();
    auto doc = crow::json::load(buffer.str());
    REQUIRE(doc);
    REQUIRE(doc.has("cases"));

    std::map<std::string, std::string> seen;
    for (const auto& item : doc["cases"]) {
        const std::string path = item["path"].s();
        const std::string slug = item["slug"].s();
        INFO("case: " << path << " <-> " << slug);

        REQUIRE(PathUtils::pathToSlug(path) == slug);
        REQUIRE(PathUtils::slugToPath(slug) == path);

        // No '%' anywhere: the CLI percent-encodes the slug for transport.
        REQUIRE(slug.find('%') == std::string::npos);

        // And injective across the whole fixture.
        const auto clash = seen.find(slug);
        REQUIRE(clash == seen.end());
        seen[slug] = path;
    }
}

TEST_CASE("RemoveEndpointFile preserves .sql referenced by unloaded on-disk YAML (CC-05)",
          "[config_service][cc05]") {
    SlugTestFixture fixture;
    const std::string shared_sql = fixture.createSqlTemplate("shared_q");
    const std::string active_yaml = fixture.createRestEndpoint("active", "/active", "shared_q.sql");
    const std::string config_file = fixture.createMainConfig();
    auto cm = std::make_shared<ConfigManager>(fs::path(config_file));
    cm->loadConfig();

    // Write a second YAML AFTER loadConfig so it is present on disk but NOT in ConfigManager's loaded table.
    {
        std::ofstream unloaded(fixture.temp_dir_ / "unloaded_disabled.yaml");
        unloaded << "url-path: /other\n"
                 << "method: GET\n"
                 << "template-source: shared_q.sql\n"
                 << "connection:\n  - default\n";
    }
    auto ep = cm->getEndpointForPathAndMethod("/active", "GET");
    REQUIRE(ep);
    cm->removeEndpoint(*ep);

    const std::string warning = endpoint_files::RemoveEndpointFile(*cm, active_yaml, "shared_q.sql");
    REQUIRE(warning.empty());
    REQUIRE_FALSE(fs::exists(active_yaml));
    REQUIRE(fs::exists(shared_sql));
}

TEST_CASE("RemoveEndpointFile deletes unreferenced .sql, handles refs, and reports errors",
          "[config_service][remove_endpoint]") {
    SlugTestFixture fixture;
    const std::string config_file = fixture.createMainConfig();
    auto cm = std::make_shared<ConfigManager>(fs::path(config_file));

    SECTION("unreferenced template is removed along with the YAML") {
        const std::string solo_sql = fixture.createSqlTemplate("solo_q");
        const std::string solo_yaml = fixture.createRestEndpoint("solo", "/solo", "solo_q.sql");
        cm->loadConfig();
        auto ep = cm->getEndpointForPathAndMethod("/solo", "GET");
        REQUIRE(ep);
        cm->removeEndpoint(*ep);

        const std::string warning = endpoint_files::RemoveEndpointFile(*cm, solo_yaml, "solo_q.sql");
        REQUIRE(warning.empty());
        REQUIRE_FALSE(fs::exists(solo_yaml));
        REQUIRE_FALSE(fs::exists(solo_sql));
    }

    SECTION("template referenced by another loaded endpoint is preserved") {
        const std::string shared_sql = fixture.createSqlTemplate("loaded_shared");
        const std::string ep1_yaml = fixture.createRestEndpoint("ep1", "/ep1", "loaded_shared.sql");
        fixture.createRestEndpoint("ep2", "/ep2", "loaded_shared.sql");
        cm->loadConfig();
        auto ep1 = cm->getEndpointForPathAndMethod("/ep1", "GET");
        REQUIRE(ep1);
        cm->removeEndpoint(*ep1);

        const std::string warning = endpoint_files::RemoveEndpointFile(*cm, ep1_yaml, "loaded_shared.sql");
        REQUIRE(warning.empty());
        REQUIRE_FALSE(fs::exists(ep1_yaml));
        REQUIRE(fs::exists(shared_sql));
    }

    SECTION("template referenced by unloaded YAML cache.template-file is preserved") {
        const std::string cache_sql = fixture.createSqlTemplate("cache_ref_q");
        const std::string ep_yaml = fixture.createRestEndpoint("cache_ep", "/cache-ep", "cache_ref_q.sql");
        cm->loadConfig();
        {
            std::ofstream unloaded(fixture.temp_dir_ / "other_cache.yaml");
            unloaded << "url-path: /other-cache\n"
                     << "method: GET\n"
                     << "template-source: dummy.sql\n"
                     << "cache:\n"
                     << "  enabled: true\n"
                     << "  table: t\n"
                     << "  template-file: cache_ref_q.sql\n";
        }
        auto ep = cm->getEndpointForPathAndMethod("/cache-ep", "GET");
        REQUIRE(ep);
        cm->removeEndpoint(*ep);

        const std::string warning = endpoint_files::RemoveEndpointFile(*cm, ep_yaml, "cache_ref_q.sql");
        REQUIRE(warning.empty());
        REQUIRE_FALSE(fs::exists(ep_yaml));
        REQUIRE(fs::exists(cache_sql));
    }

    SECTION("template filename appearing in malformed YAML on disk is preserved") {
        const std::string fragile_sql = fixture.createSqlTemplate("fragile_q");
        const std::string ep_yaml = fixture.createRestEndpoint("fragile_ep", "/fragile", "fragile_q.sql");
        cm->loadConfig();
        {
            std::ofstream broken(fixture.temp_dir_ / "broken.yaml");
            broken << "url-path: [unclosed\ntemplate-source: fragile_q.sql\n";
        }
        auto ep = cm->getEndpointForPathAndMethod("/fragile", "GET");
        REQUIRE(ep);
        cm->removeEndpoint(*ep);

        const std::string warning = endpoint_files::RemoveEndpointFile(*cm, ep_yaml, "fragile_q.sql");
        REQUIRE(warning.empty());
        REQUIRE_FALSE(fs::exists(ep_yaml));
        REQUIRE(fs::exists(fragile_sql));
    }

    SECTION("empty path or path outside template directory is a no-op") {
        cm->loadConfig();
        REQUIRE(endpoint_files::RemoveEndpointFile(*cm, "", "x.sql").empty());

        const fs::path outside_dir = fs::temp_directory_path() / "flapi_outside_remove_test";
        fs::create_directories(outside_dir);
        const fs::path outside_yaml = outside_dir / "outside.yaml";
        std::ofstream(outside_yaml) << "url-path: /outside\n";
        REQUIRE(endpoint_files::RemoveEndpointFile(*cm, outside_yaml.string(), "").empty());
        REQUIRE(fs::exists(outside_yaml));
        fs::remove_all(outside_dir);
    }

    SECTION("remove failure on non-empty directory returns warning") {
        cm->loadConfig();
        const fs::path non_empty_dir = fixture.temp_dir_ / "not_a_file.yaml";
        fs::create_directories(non_empty_dir);
        std::ofstream(non_empty_dir / "child.txt") << "x";

        const std::string warning = endpoint_files::RemoveEndpointFile(*cm, non_empty_dir.string(), "");
        REQUIRE_FALSE(warning.empty());
        REQUIRE(warning.find("could not delete") != std::string::npos);
    }
}
