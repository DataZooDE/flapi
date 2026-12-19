#include <catch2/catch_test_macros.hpp>
// Pre-include STL headers before the private-to-public hack
// to prevent "redeclared with different access" GCC errors
// when these headers are later included via crow/asio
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
// crow must be parsed with its real access specifiers and with the same
// CROW_ENABLE_COMPRESSION setting as every other TU, or crow::response's
// layout differs between this TU and libflapi-lib.
#include <crow.h>
#define private public
#include "../../src/include/request_handler.hpp"
#undef private
#include "../../src/include/config_manager.hpp"

#include "test_utils.hpp"
#define private public
#include "../../src/include/api_server.hpp"
#undef private

using namespace flapi;
using namespace flapi::test;

TEST_CASE("GET /health/live returns 200 without cache configuration", "[health]") {
    TempTestConfig temp("health_live");
    auto config_manager = temp.createConfigManager();
    auto db_manager = std::make_shared<DatabaseManager>();
    APIServer server(config_manager, db_manager);

    crow::response res = server.getLiveHealth();

    REQUIRE(res.code == 200);
    auto body = crow::json::load(res.body);
    REQUIRE(body);
    REQUIRE(std::string(body["status"].s()) == "live");
}

TEST_CASE("GET /health reports cache readiness counts", "[health]") {
    TempTestConfig temp("health_counts");
    temp.writeEndpoint("one.yaml", R"(
url-path: /one
method: GET
template-source: one.sql
connection: [test]
cache:
  enabled: true
  table: cache_one
)");
    temp.writeSqlTemplate("one.sql", "SELECT 1");
    temp.writeEndpoint("two.yaml", R"(
url-path: /two
method: GET
template-source: two.sql
connection: [test]
cache:
  enabled: true
  table: cache_two
)");
    temp.writeSqlTemplate("two.sql", "SELECT 2");
    auto config_manager = temp.createConfigManager();
    auto db_manager = std::make_shared<DatabaseManager>();
    auto cache_manager = std::make_shared<CacheManager>(std::shared_ptr<ICacheDatabaseAdapter>(nullptr));
    cache_manager->initializeReadiness(config_manager);
    cache_manager->markCacheReady(config_manager, config_manager->getEndpoints()->front());
    db_manager->cache_manager = cache_manager;
    APIServer server(config_manager, db_manager);

    crow::response res = server.getHealth();

    REQUIRE(res.code == 503);
    auto body = crow::json::load(res.body);
    REQUIRE(body);
    REQUIRE(std::string(body["status"].s()) == "starting");
    REQUIRE(static_cast<int>(body["caches"]["total"].i()) == 2);
    REQUIRE(static_cast<int>(body["caches"]["ready"].i()) == 1);
}

TEST_CASE("RequestHandler returns 503 while endpoint cache is warming", "[request_handler][cache]") {
    TempTestConfig temp("cache_warming_request");
    auto config_manager = temp.createConfigManager();
    auto db_manager = std::make_shared<DatabaseManager>();
    auto cache_manager = std::make_shared<CacheManager>(std::shared_ptr<ICacheDatabaseAdapter>(nullptr));
    db_manager->cache_manager = cache_manager;

    EndpointConfig endpoint;
    endpoint.urlPath = "/cached";
    endpoint.method = "GET";
    endpoint.cache.enabled = true;
    endpoint.cache.table = "cached_table";
    cache_manager->markCacheStarting(config_manager, endpoint);

    RequestHandler handler(db_manager, config_manager);
    crow::request req;
    req.method = crow::HTTPMethod::Get;
    req.url = "/cached";
    crow::response res;

    handler.handleRequest(req, res, endpoint, {}, {});

    REQUIRE(res.code == 503);
    REQUIRE(res.get_header_value("Retry-After") == "5");
    auto body = crow::json::load(res.body);
    REQUIRE(body);
    REQUIRE(std::string(body["error"].s()) == "cache_warming");
}

TEST_CASE("RequestHandler blocks write and delete methods while endpoint cache is warming", "[request_handler][cache]") {
    TempTestConfig temp("cache_warming_write_delete");
    auto config_manager = temp.createConfigManager();
    auto db_manager = std::make_shared<DatabaseManager>();
    auto cache_manager = std::make_shared<CacheManager>(std::shared_ptr<ICacheDatabaseAdapter>(nullptr));
    db_manager->cache_manager = cache_manager;

    EndpointConfig endpoint;
    endpoint.urlPath = "/cached";
    endpoint.cache.enabled = true;
    endpoint.cache.table = "cached_table";
    endpoint.operation.type = OperationConfig::Write;
    endpoint.operation.validate_before_write = false;
    cache_manager->markCacheStarting(config_manager, endpoint);

    RequestHandler handler(db_manager, config_manager);

    SECTION("POST") {
        crow::request req;
        req.method = crow::HTTPMethod::Post;
        req.url = "/cached";
        req.body = "{}";
        crow::response res;

        handler.handleRequest(req, res, endpoint, {}, {});

        REQUIRE(res.code == 503);
        REQUIRE(res.get_header_value("Retry-After") == "5");
        auto body = crow::json::load(res.body);
        REQUIRE(body);
        REQUIRE(std::string(body["error"].s()) == "cache_warming");
    }

    SECTION("DELETE") {
        crow::request req;
        req.method = crow::HTTPMethod::Delete;
        req.url = "/cached";
        crow::response res;

        handler.handleRequest(req, res, endpoint, {}, {});

        REQUIRE(res.code == 503);
        REQUIRE(res.get_header_value("Retry-After") == "5");
        auto body = crow::json::load(res.body);
        REQUIRE(body);
        REQUIRE(std::string(body["error"].s()) == "cache_warming");
    }
}

namespace {

EndpointConfig createWriteEndpoint() {
    EndpointConfig endpoint;
    endpoint.urlPath = "/test";
    endpoint.method = "POST";
    endpoint.operation.type = OperationConfig::Write;
    endpoint.operation.transaction = true;
    endpoint.operation.validate_before_write = true;

    RequestFieldConfig nameField;
    nameField.fieldName = "name";
    nameField.fieldIn = "body";
    nameField.description = "Name field";
    nameField.required = true;
    endpoint.request_fields.push_back(nameField);

    RequestFieldConfig emailField;
    emailField.fieldName = "email";
    emailField.fieldIn = "body";
    emailField.description = "Email field";
    emailField.required = false;
    emailField.defaultValue = "default@example.com";
    endpoint.request_fields.push_back(emailField);

    return endpoint;
}

} // namespace

TEST_CASE("RequestHandler: combineWriteParameters merges sources with precedence (path > body > query)", "[request_handler]") {
    TempTestConfig temp("request_handler_merge");
    auto config_manager = temp.createConfigManager();
    std::shared_ptr<DatabaseManager> db_manager; // not needed for parameter merging
    RequestHandler handler(db_manager, config_manager);

    EndpointConfig endpoint = createWriteEndpoint();

    crow::request req;
    req.method = crow::HTTPMethod::Post;
    req.body = R"({"name": "Body Name", "email": "body@example.com"})";
    req.url_params = std::string("?email=query@example.com&limit=50");

    std::map<std::string, std::string> pathParams = {{"name", "PathName"}, {"ignored", "value"}};

    auto params = handler.combineWriteParameters(req, pathParams, endpoint);

    REQUIRE(params.at("name") == "PathName"); // a path value is not overridable by the body (#192)
    REQUIRE(params.at("email") == "body@example.com"); // body overrides query parameter
    REQUIRE(params.at("offset") == "0"); // default from handler
    REQUIRE(params.at("limit") == "100"); // default preserved (query limit ignored)
    REQUIRE(params.at("ignored") == "value"); // path param retained when not overridden
}

TEST_CASE("RequestHandler: combineWriteParameters applies defaults for missing fields", "[request_handler]") {
    TempTestConfig temp("request_handler_defaults");
    auto config_manager = temp.createConfigManager();
    RequestHandler handler(nullptr, config_manager);
    EndpointConfig endpoint = createWriteEndpoint();

    crow::request req;
    req.method = crow::HTTPMethod::Post;
    req.body = R"({"name": "John"})";

    std::map<std::string, std::string> pathParams;
    auto params = handler.combineWriteParameters(req, pathParams, endpoint);

    REQUIRE(params.at("name") == "John");
    REQUIRE(params.at("email") == "default@example.com"); // default applied
}

TEST_CASE("RequestHandler: combineWriteParameters serializes complex JSON bodies", "[request_handler]") {
    TempTestConfig temp("request_handler_json");
    auto config_manager = temp.createConfigManager();
    RequestHandler handler(nullptr, config_manager);

    EndpointConfig endpoint = createWriteEndpoint();

    crow::request req;
    req.method = crow::HTTPMethod::Post;
    req.body = R"({
        "name": "Jane",
        "metadata": {"age": 30, "active": true},
        "tags": ["alpha", "beta"],
        "nickname": null
    })";

    std::map<std::string, std::string> pathParams;
    auto params = handler.combineWriteParameters(req, pathParams, endpoint);

    REQUIRE(params.at("name") == "Jane");

    auto metadataJson = crow::json::load(params.at("metadata"));
    REQUIRE(metadataJson["age"].i() == 30);
    REQUIRE(metadataJson["active"].b());

    auto tagsJson = crow::json::load(params.at("tags"));
    REQUIRE(tagsJson.size() == 2);
    REQUIRE(tagsJson[0].s() == "alpha");
    REQUIRE(tagsJson[1].s() == "beta");

    REQUIRE(params.find("nickname") != params.end());
    REQUIRE(params.at("nickname").empty()); // null serialized as empty string placeholder
}

TEST_CASE("RequestHandler: combineWriteParameters incorporates query parameters when body missing", "[request_handler]") {
    TempTestConfig temp("request_handler_query");
    auto config_manager = temp.createConfigManager();
    RequestHandler handler(nullptr, config_manager);
    EndpointConfig endpoint = createWriteEndpoint();

    crow::request req;
    req.method = crow::HTTPMethod::Post;
    req.body = R"({"name": "Query Backfill"})";
    req.url_params = std::string("?status=active&email=query@example.com");

    std::map<std::string, std::string> pathParams;
    auto params = handler.combineWriteParameters(req, pathParams, endpoint);

    REQUIRE(params.at("status") == "active");
    // Query email should not override default because body missing but default exists
    REQUIRE(params.at("email") == "default@example.com");
}

TEST_CASE("RequestHandler: combineWriteParameters preserves empty-string body values", "[request_handler]") {
    TempTestConfig temp("request_handler_empty_strings");
    auto config_manager = temp.createConfigManager();
    RequestHandler handler(nullptr, config_manager);

    EndpointConfig endpoint;
    endpoint.urlPath = "/test";
    endpoint.method = "PUT";
    endpoint.operation.type = OperationConfig::Write;

    // Define fields that can be empty strings
    RequestFieldConfig nameField;
    nameField.fieldName = "name";
    nameField.fieldIn = "body";
    nameField.required = false;
    endpoint.request_fields.push_back(nameField);

    RequestFieldConfig descField;
    descField.fieldName = "description";
    descField.fieldIn = "body";
    descField.required = false;
    endpoint.request_fields.push_back(descField);

    RequestFieldConfig statusField;
    statusField.fieldName = "status";
    statusField.fieldIn = "body";
    statusField.required = false;
    endpoint.request_fields.push_back(statusField);

    SECTION("Empty string from JSON body is preserved") {
        crow::request req;
        req.method = crow::HTTPMethod::Put;
        req.body = R"({"name": "", "description": "Some description"})";

        std::map<std::string, std::string> pathParams;
        auto params = handler.combineWriteParameters(req, pathParams, endpoint);

        // Empty string should be preserved, not treated as missing
        REQUIRE(params.find("name") != params.end());
        REQUIRE(params.at("name") == "");
        REQUIRE(params.at("description") == "Some description");
    }

    SECTION("Multiple empty strings are all preserved") {
        crow::request req;
        req.method = crow::HTTPMethod::Put;
        req.body = R"({"name": "", "description": "", "status": ""})";

        std::map<std::string, std::string> pathParams;
        auto params = handler.combineWriteParameters(req, pathParams, endpoint);

        REQUIRE(params.at("name") == "");
        REQUIRE(params.at("description") == "");
        REQUIRE(params.at("status") == "");
    }

    SECTION("Empty string is different from missing field") {
        crow::request req;
        req.method = crow::HTTPMethod::Put;
        req.body = R"({"name": ""})";  // description not present at all

        std::map<std::string, std::string> pathParams;
        auto params = handler.combineWriteParameters(req, pathParams, endpoint);

        // name should be present with empty value
        REQUIRE(params.find("name") != params.end());
        REQUIRE(params.at("name") == "");

        // description was never sent in the body
        // It might not be in params at all, or it might be from defaults
        // The key point is that empty string from body is preserved as empty
    }

    SECTION("Empty string body value triggers validation error if required") {
        RequestValidator validator;

        RequestFieldConfig requiredField;
        requiredField.fieldName = "required_name";
        requiredField.fieldIn = "body";
        requiredField.required = true;

        ValidatorConfig stringValidator;
        stringValidator.type = "string";
        stringValidator.min = 1;  // Require at least 1 character
        stringValidator.preventSqlInjection = false;
        requiredField.validators.push_back(stringValidator);

        std::vector<RequestFieldConfig> fields = {requiredField};

        // Test that empty string fails validation when min length is set
        std::map<std::string, std::string> params = {{"required_name", ""}};
        auto errors = validator.validateRequestParameters(fields, params);

        REQUIRE(errors.size() == 1);
        REQUIRE(errors[0].fieldName == "required_name");
        REQUIRE(errors[0].errorMessage.rfind("String is shorter than the minimum allowed length (", 0) == 0);
    }

    SECTION("Whitespace-only string is preserved (not trimmed)") {
        crow::request req;
        req.method = crow::HTTPMethod::Put;
        req.body = R"({"name": "   ", "description": "\t\n"})";

        std::map<std::string, std::string> pathParams;
        auto params = handler.combineWriteParameters(req, pathParams, endpoint);

        // Whitespace-only strings should be preserved as-is
        REQUIRE(params.at("name") == "   ");
        REQUIRE(params.at("description") == "\t\n");
    }
}

TEST_CASE("RequestHandler rejects malformed and non-object JSON bodies on POST Read (CC-04)",
          "[request_handler][post_read][cc04]") {
    TempTestConfig temp(
        "project-name: test\nproject-description: test\ntemplate:\n  path: ./sqls\n"
        "connections:\n  test:\n    properties:\n      database: ':memory:'\n",
        "req_handler_cc04");
    auto tpl_path = temp.writeSqlTemplate("q.sql", "SELECT 1 AS id, 'alice' AS name");
    auto config_manager = temp.createConfigManager();
    auto db_manager = std::make_shared<DatabaseManager>();
    db_manager->initializeDBManagerFromConfig(config_manager);

    EndpointConfig endpoint;
    endpoint.urlPath = "/search";
    endpoint.method = "POST";
    endpoint.operation.type = OperationConfig::Read;
    endpoint.templateSource = tpl_path.string();
    endpoint.connection.push_back("test");

    RequestHandler handler(db_manager, config_manager);

    for (const std::string& bad_body : {std::string("{bad json"), std::string("[1, 2]"), std::string("\"str\""), std::string("123")}) {
        crow::request req;
        req.method = crow::HTTPMethod::Post;
        req.url = "/search";
        req.body = bad_body;
        crow::response res;

        handler.handleRequest(req, res, endpoint, {}, {});
        INFO("body: " << bad_body << " -> " << res.code << ": " << res.body);
        REQUIRE(res.code == 400);
    }

    db_manager->reset();
}

TEST_CASE("RequestHandler POST Read next link excludes undeclared body/header params and URL-encodes query (CC-03)",
          "[request_handler][post_read][cc03]") {
    TempTestConfig temp(
        "project-name: test\nproject-description: test\ntemplate:\n  path: ./sqls\n"
        "connections:\n  test:\n    properties:\n      database: ':memory:'\n",
        "req_handler_cc03");
    auto tpl_path = temp.writeSqlTemplate("q.sql", "SELECT range AS id FROM range(5) ORDER BY id");
    auto config_manager = temp.createConfigManager();
    auto db_manager = std::make_shared<DatabaseManager>();
    db_manager->initializeDBManagerFromConfig(config_manager);

    EndpointConfig endpoint;
    endpoint.urlPath = "/search";
    endpoint.method = "POST";
    endpoint.operation.type = OperationConfig::Read;
    endpoint.with_pagination = true;
    endpoint.templateSource = tpl_path.string();
    endpoint.connection.push_back("test");

    RequestFieldConfig qField;
    qField.fieldName = "q";
    qField.fieldIn = "query";
    endpoint.request_fields.push_back(qField);

    RequestFieldConfig bodyField;
    bodyField.fieldName = "secret_filter";
    bodyField.fieldIn = "body";
    endpoint.request_fields.push_back(bodyField);

    RequestFieldConfig headerField;
    headerField.fieldName = "x-tenant";
    headerField.fieldIn = "header";
    endpoint.request_fields.push_back(headerField);

    RequestHandler handler(db_manager, config_manager);
    crow::request req;
    req.method = crow::HTTPMethod::Post;
    req.url = "/search";
    req.url_params = crow::query_string("?limit=2&offset=0&q=a%26b%3Dc");
    req.headers.emplace("x-tenant", "tenant-secret");
    req.body = R"({"secret_filter": "body-secret", "undeclared_secret": "extra-secret"})";
    crow::response res;

    handler.handleRequest(req, res, endpoint, {}, {});
    REQUIRE(res.code == 200);
    auto body = crow::json::load(res.body);
    REQUIRE(body);
    const std::string next_url = body["next"].s();
    const std::string x_next = res.get_header_value("X-Next");
    for (const auto& link : {next_url, x_next}) {
        CHECK(link.find("offset=2") != std::string::npos);
        CHECK(link.find("limit=2") != std::string::npos);
        CHECK(link.find("q=a%26b%3Dc") != std::string::npos);
        CHECK(link.find("secret_filter") == std::string::npos);
        CHECK(link.find("body-secret") == std::string::npos);
        CHECK(link.find("undeclared_secret") == std::string::npos);
        CHECK(link.find("extra-secret") == std::string::npos);
        CHECK(link.find("x-tenant") == std::string::npos);
        CHECK(link.find("tenant-secret") == std::string::npos);
    }

    db_manager->reset();
}
