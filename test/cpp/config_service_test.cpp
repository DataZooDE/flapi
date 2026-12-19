#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <any>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
// crow must be parsed with its real access specifiers: including it under the
// hack below changes crow::response's layout in this TU only, so a default-
// constructed response disagrees with the one request_handler.cpp sees.
#include <crow.h>
#define private public
#include "database_manager.hpp"
#undef private
#include "cache_database_adapter.hpp"
#include "config_manager.hpp"
#include "config_service.hpp"
#include "query_executor.hpp"
#include "shared_database_manager.hpp"

using namespace flapi;

namespace {

std::pair<std::filesystem::path, std::filesystem::path> createTestConfig(bool with_cache = true) {
    auto temp_dir = std::filesystem::temp_directory_path() / std::filesystem::path("config_service_tests");
    std::filesystem::create_directories(temp_dir);

    auto config_path = temp_dir / "config.yaml";
    std::ofstream config_file(config_path);
    config_file << "project-name: test\nproject-description: desc\ntemplate:\n  path: " << temp_dir << "\n";
    config_file.close();

    auto endpoint_path = temp_dir / "endpoint.yaml";
    std::ofstream endpoint_file(endpoint_path);
    endpoint_file << "url-path: /test\n";
    endpoint_file << "template-source: test.sql\n";
    endpoint_file << "method: GET\n";
    if (with_cache) {
        endpoint_file << "cache:\n  enabled: true\n  table: test_cache\n  schema: cache\n";
    }
    endpoint_file.close();

    return {config_path, endpoint_path};
} 

class SuccessfulCacheAdapter : public ICacheDatabaseAdapter {
public:
    std::string renderCacheTemplate(const EndpointConfig& endpoint,
                                    const CacheConfig& cacheConfig,
                                    std::map<std::string, std::string>& params) override {
        (void)endpoint;
        (void)cacheConfig;
        (void)params;
        return "SELECT 1";
    }

    void executeDuckLakeQuery(const std::string& query,
                              const std::map<std::string, std::string>& params = {}) override {
        (void)query;
        (void)params;
    }

    QueryResult executeDuckLakeQueryWithResult(const std::string& query) override {
        (void)query;
        QueryResult result;
        result.data = crow::json::wvalue::list();
        return result;
    }
};

}

TEST_CASE("ConfigService: Get cache config when disabled", "[config_service]") {
    auto [config_path, endpoint_path] = createTestConfig(false);

    auto config_mgr = std::make_shared<ConfigManager>(config_path);
    config_mgr->loadConfig();
    config_mgr->loadEndpointConfig(endpoint_path);

    ConfigService service(config_mgr, flapi::test::SharedDatabaseManager());

    auto response = service.getCacheConfig(crow::request{}, "/test");
    REQUIRE(response.code == crow::status::OK);
    auto json = crow::json::load(response.body);
    REQUIRE(json["enabled"].b() == false);
}

TEST_CASE("ConfigService: manual cache refresh updates shared readiness state", "[config_service][cache][readiness]") {
    auto [config_path, endpoint_path] = createTestConfig(true);

    auto config_mgr = std::make_shared<ConfigManager>(config_path);
    config_mgr->loadConfig();
    config_mgr->loadEndpointConfig(endpoint_path);
    auto endpoint = config_mgr->getEndpointForPath("/test");
    REQUIRE(endpoint != nullptr);

    auto db_manager = flapi::test::SharedDatabaseManager();
    db_manager->reset();
    auto shared_cache_manager = std::make_shared<CacheManager>(std::make_shared<SuccessfulCacheAdapter>());
    db_manager->cache_manager = shared_cache_manager;

    shared_cache_manager->initializeReadiness(config_mgr);
    shared_cache_manager->markCacheFailed(config_mgr, *endpoint, "warmup failed");

    CacheConfigHandler handler(config_mgr, flapi::test::SharedDatabaseManager());
    auto response = handler.refreshCache(crow::request{}, "/test");

    REQUIRE(response.code == crow::status::OK);
    auto readiness = shared_cache_manager->getEndpointReadiness(config_mgr, *endpoint);
    REQUIRE(readiness.state == CacheManager::ReadinessState::Ready);
}

TEST_CASE("ConfigService: a cache-config update installs a new snapshot",
          "[config_service][cache][snapshot]") {
    // updateCacheConfig used to `const_cast` the constness off the endpoint it
    // had just looked up and write through it. That wrote into a copy-on-write
    // snapshot other threads were iterating, so a reader could observe a
    // half-applied config - table updated, schema not yet - and it bypassed the
    // discipline documented at config_manager.hpp:631 entirely.
    //
    // It now edits a copy and installs it with replaceEndpoint. The observable
    // result is the same, which is what this pins: the update takes effect, and
    // a snapshot taken BEFORE it is unchanged by it.
    //
    // There was no coverage of this handler's update path at all - the tavern
    // suite exercises GET on .../cache and never PUT - so this is new ground
    // rather than a rewritten assertion.
    auto [config_path, endpoint_path] = createTestConfig(true);

    auto config_mgr = std::make_shared<ConfigManager>(config_path);
    config_mgr->loadConfig();
    config_mgr->loadEndpointConfig(endpoint_path);

    const auto before = config_mgr->endpointsSnapshot();
    const EndpointConfig* pinned = ConfigManager::findEndpoint(*before, "/test", "GET");
    REQUIRE(pinned != nullptr);
    const std::string schema_before = pinned->cache.schema;

    crow::request req;
    req.body = R"({"enabled":true,"table":"t_after","schema":"s_after","schedule":"12h"})";

    CacheConfigHandler handler(config_mgr, flapi::test::SharedDatabaseManager());
    auto response = handler.updateCacheConfig(req, "/test");
    REQUIRE(response.code == crow::status::OK);

    SECTION("the update is visible through a fresh lookup") {
        auto updated = config_mgr->getEndpointForPath("/test");
        REQUIRE(updated != nullptr);
        REQUIRE(updated->cache.table == "t_after");
        REQUIRE(updated->cache.schema == "s_after");
        REQUIRE(updated->cache.schedule.has_value());
        REQUIRE(updated->cache.schedule.value() == "12h");
    }

    SECTION("a snapshot taken before the update is untouched by it") {
        // This is the property the const_cast violated.
        REQUIRE(pinned->cache.schema == schema_before);
        REQUIRE(pinned->cache.table != "t_after");
    }
}

TEST_CASE("ConfigService: initializes currentLogLevel from ConfigManager log level",
          "[config_service][observability]") {
    auto temp_dir = std::filesystem::temp_directory_path() / "config_service_log_level_test";
    std::filesystem::create_directories(temp_dir);
    auto config_path = temp_dir / "flapi.yaml";
    {
        std::ofstream f(config_path);
        f << "project-name: log-level-test\n"
          << "project-description: desc\n"
          << "log-level: debug\n"
          << "template:\n  path: " << temp_dir << "\n";
    }

    auto config_mgr = std::make_shared<ConfigManager>(config_path);
    config_mgr->loadConfig();
    ConfigService service(config_mgr, flapi::test::SharedDatabaseManager());
    REQUIRE(service.currentLogLevel() == "debug");

    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
}

TEST_CASE("ConfigService: auth: null preserves inherited global auth on load and PUT patch (CC-01)",
          "[config_service][auth][cc01]") {
    const auto temp_dir = std::filesystem::temp_directory_path() / "config_service_auth_null_cc01";
    std::filesystem::remove_all(temp_dir);
    std::filesystem::create_directories(temp_dir / "sqls");
    {
        std::ofstream(temp_dir / "sqls" / "q.sql") << "SELECT 1 AS n";
        std::ofstream(temp_dir / "sqls" / "ep.yaml")
            << "url-path: /secret\n"
            << "method: GET\n"
            << "template-source: q.sql\n"
            << "connection: [default]\n"
            << "auth:\n"
            << "  enabled: true\n"
            << "  type: basic\n"
            << "  users:\n"
            << "    - username: alice\n"
            << "      password: pw\n";
        std::ofstream(temp_dir / "sqls" / "null_auth.yaml")
            << "url-path: /null-auth\n"
            << "method: GET\n"
            << "template-source: q.sql\n"
            << "connection: [default]\n"
            << "auth: null\n";
        std::ofstream(temp_dir / "flapi.yaml")
            << "project-name: auth-null-test\n"
            << "project-description: desc\n"
            << "template:\n  path: " << (temp_dir / "sqls").string() << "\n"
            << "auth:\n"
            << "  enabled: true\n"
            << "  type: basic\n"
            << "  users:\n"
            << "    - username: global\n"
            << "      password: gpw\n"
            << "connections:\n  default:\n    init: 'SELECT 1;'\n";
    }

    auto cm = std::make_shared<ConfigManager>(temp_dir / "flapi.yaml");
    cm->loadConfig();

    // YAML `auth: null` must inherit global auth, NOT disable it.
    auto null_ep = cm->getEndpointForPathAndMethod("/null-auth", "GET");
    REQUIRE(null_ep);
    REQUIRE(null_ep->auth.enabled == true);
    REQUIRE(null_ep->auth.inherited == true);

    // PUT patch `{"auth": null}` on an endpoint with its own auth override must
    // reset to inheriting global auth, NOT publish unauthenticated.
    auto ep = cm->getEndpointForPathAndMethod("/secret", "GET");
    REQUIRE(ep);
    YAML::Node patch = YAML::Load(R"({"auth": null})");
    auto outcome = endpoint_files::UpdateFromPatch(*cm, *ep, patch);
    REQUIRE(outcome.ok);
    auto updated = cm->getEndpointForPathAndMethod("/secret", "GET");
    REQUIRE(updated);
    REQUIRE(updated->auth.enabled == true);
    REQUIRE(updated->auth.inherited == true);

    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
}

TEST_CASE("ConfigService: updateCacheConfig rejects write endpoint without template-file (CC-08)",
          "[config_service][cache][cc08]") {
    const auto temp_dir = std::filesystem::temp_directory_path() / "config_service_cc08";
    std::filesystem::remove_all(temp_dir);
    std::filesystem::create_directories(temp_dir);
    {
        std::ofstream(temp_dir / "w.sql") << "INSERT INTO t VALUES (1)";
        std::ofstream(temp_dir / "w.yaml")
            << "url-path: /write-ep\nmethod: POST\ntemplate-source: w.sql\n"
            << "operation:\n  type: write\n";
        std::ofstream(temp_dir / "flapi.yaml")
            << "project-name: cc08\nproject-description: d\ntemplate:\n  path: " << temp_dir << "\n";
    }
    auto cm = std::make_shared<ConfigManager>(temp_dir / "flapi.yaml");
    cm->loadConfig();

    CacheConfigHandler handler(cm, flapi::test::SharedDatabaseManager());
    crow::request req;
    req.body = R"({"enabled": true, "table": "w_cache", "schema": "main"})";
    auto res = handler.updateCacheConfig(req, "/write-ep");
    REQUIRE(res.code == 400);

    crow::request req_null_tpl;
    req_null_tpl.body = R"({"enabled": true, "table": "w_cache", "template-file": null})";
    auto res2 = handler.updateCacheConfig(req_null_tpl, "/write-ep");
    REQUIRE(res2.code == 400);

    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
}

TEST_CASE("ConfigService: updateExisting accepts raw YAML and preserves comments (CC-15)",
          "[config_service][yaml][cc15]") {
    const auto temp_dir = std::filesystem::temp_directory_path() / "config_service_cc15";
    std::filesystem::remove_all(temp_dir);
    std::filesystem::create_directories(temp_dir);
    {
        std::ofstream(temp_dir / "ep.sql") << "SELECT 1 AS a";
        std::ofstream(temp_dir / "ep.yaml")
            << "# keep me\nurl-path: /ep\nmethod: GET\ntemplate-source: ep.sql\nwith-pagination: true\n";
        std::ofstream(temp_dir / "flapi.yaml")
            << "project-name: cc15\nproject-description: d\ntemplate:\n  path: " << temp_dir << "\n";
    }
    auto cm = std::make_shared<ConfigManager>(temp_dir / "flapi.yaml");
    cm->loadConfig();

    EndpointConfigHandler handler(cm);
    crow::request req;
    req.body = "url-path: /ep\nmethod: GET\ntemplate-source: ep.sql\nwith-pagination: false\n";
    auto res = handler.updateEndpointConfigBySlug(req, "-ep");
    REQUIRE(res.code == 200);
    auto updated = cm->getEndpointForPathAndMethod("/ep", "GET");
    REQUIRE(updated);
    REQUIRE(updated->with_pagination == false);

    std::ifstream in(temp_dir / "ep.yaml");
    std::string disk((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE(disk.find("# keep me") != std::string::npos);

    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
}

TEST_CASE("ConfigService: currentLogLevel reflects live crow::logger changes (CC-07)",
          "[config_service][observability][cc07]") {
    const auto prev = crow::logger::get_current_log_level();
    crow::logger::setLogLevel(crow::LogLevel::Info);

    auto temp_dir = std::filesystem::temp_directory_path() / "config_service_cc07";
    std::filesystem::remove_all(temp_dir);
    std::filesystem::create_directories(temp_dir);
    {
        std::ofstream(temp_dir / "flapi.yaml")
            << "project-name: cc07\nproject-description: d\nlog-level: info\n"
            << "template:\n  path: " << temp_dir << "\n";
    }
    auto cm = std::make_shared<ConfigManager>(temp_dir / "flapi.yaml");
    cm->loadConfig();
    ConfigService service(cm, flapi::test::SharedDatabaseManager());
    REQUIRE(service.currentLogLevel() == "info");

    crow::logger::setLogLevel(crow::LogLevel::Warning);
    REQUIRE(service.currentLogLevel() == "warning");

    crow::logger::setLogLevel(prev);
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
}
