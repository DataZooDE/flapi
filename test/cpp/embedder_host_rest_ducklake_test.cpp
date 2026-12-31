#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "api_server.hpp"
#include "config_manager.hpp"
#include "database_manager.hpp"
#include "duckdb.hpp"
#include "embedder.hpp"
#include "http_client.hpp"
#include "test_utils.hpp"

using namespace flapi;
using flapi::test::TempDirectory;
using flapi::test::TempTestConfig;
using Catch::Matchers::ContainsSubstring;
namespace fs = std::filesystem;

namespace {

int freePort() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    const int port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

std::map<std::string, std::string> basicAuth(const std::string& user, const std::string& password) {
    const std::string raw = user + ":" + password;
    return {{"Authorization", "Basic " + crow::utility::base64encode(raw, raw.size())}};
}

const char* kRestAuthConfig = R"(
project-name: embed-rest-authz-test
template:
  path: ./sqls
connections:
  host:
    properties: {}
duckdb:
  default-extensions: []
)";

struct ServedEmbedder {
    duckdb::DuckDB db;
    std::unique_ptr<Embedder> embedder;
    std::thread thread;
    std::string base;
    int port = 0;

    explicit ServedEmbedder(const std::string& config_file, Embedder::Options options)
        : db(nullptr) {
        init(config_file, std::move(options));
    }

    ServedEmbedder(duckdb::DuckDB& existing_db, bool /*unused*/, const std::string& config_file,
                   Embedder::Options options) = delete;

    static void startAndWait(Embedder& emb, std::thread& t, const std::string& base) {
        t = std::thread([&emb] { emb.serve(); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (std::chrono::steady_clock::now() < deadline) {
            if (auto r = HTTPClient::get(base + "/health"); r && (r->status_code == 200 || r->status_code == 503)) {
                return;
            }
            if (auto r = HTTPClient::get(base + "/health/live"); r && r->status_code == 200) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        FAIL("embedded server did not come up");
    }

    void init(const std::string& config_file, Embedder::Options options) {
        options.config_file = config_file;
        options.port = freePort();
        port = options.port;
        options.host = "127.0.0.1";
        options.persist_mcp_tasks = false;
        options.load_cloud_credentials = false;
        base = "http://127.0.0.1:" + std::to_string(port);
        embedder = std::make_unique<Embedder>(db, std::move(options));
        startAndWait(*embedder, thread, base);
    }

    ~ServedEmbedder() {
        if (embedder) {
            embedder->stop();
        }
        if (thread.joinable()) {
            thread.join();
        }
        embedder.reset();
    }
};

struct FinishedRecord {
    std::string method;
    std::string path;
    std::string route_template;
    bool authenticated = false;
    std::string subject;
    std::string auth_type;
    bool is_heartbeat = false;
    int status_code = 0;
    std::int64_t rows = -1;
    std::int64_t duration_ms = -1;
};

struct ExternalDbServed {
    duckdb::DuckDB& db;
    std::unique_ptr<Embedder> embedder;
    std::thread thread;
    std::string base;
    int port = 0;

    ExternalDbServed(duckdb::DuckDB& host_db, const std::string& config_file, Embedder::Options options)
        : db(host_db) {
        options.config_file = config_file;
        options.port = freePort();
        port = options.port;
        options.host = "127.0.0.1";
        options.persist_mcp_tasks = false;
        options.load_cloud_credentials = false;
        base = "http://127.0.0.1:" + std::to_string(port);
        embedder = std::make_unique<Embedder>(db, std::move(options));
        ServedEmbedder::startAndWait(*embedder, thread, base);
    }

    ~ExternalDbServed() {
        if (embedder) {
            embedder->stop();
        }
        if (thread.joinable()) {
            thread.join();
        }
        embedder.reset();
    }
};

}  // namespace

// Case (c): fail-closed constructor throw when host_authorizes_rest_calls=true without authorize_rest_call
TEST_CASE("Embedder and APIServer refuse host_authorizes_rest_calls without authorize_rest_call",
          "[embedder][rest_authz]") {
    TempTestConfig cfg{kRestAuthConfig, "flapi_rest_fail_closed"};
    cfg.writeSqlTemplate("one.sql", "SELECT 1 AS one");
    cfg.writeEndpoint("one.yaml",
                      "url-path: /api/v1/one\n"
                      "template-source: one.sql\n"
                      "connection: [host]\n");

    duckdb::DuckDB db(nullptr);
    Embedder::Options opts;
    opts.config_file = cfg.configPath();
    opts.port = freePort();
    opts.host = "127.0.0.1";
    opts.persist_mcp_tasks = false;
    opts.load_cloud_credentials = false;
    opts.host_authorizes_rest_calls = true;
    // authorize_rest_call intentionally empty

    REQUIRE_THROWS_AS(Embedder(db, opts), std::invalid_argument);

    auto cm = std::make_shared<ConfigManager>(fs::path(cfg.configPath()));
    cm->loadConfig();
    auto dm = std::make_shared<DatabaseManager>();
    dm->initializeDBManagerFromHostDatabase(cm, db);
    APIServer::HostOptions host;
    host.host_authorizes_rest_calls = true;
    host.persist_mcp_tasks = false;
    REQUIRE_THROWS_AS(APIServer(cm, dm, false, "", std::move(host)), std::invalid_argument);
    dm->reset();
}

// Case (a): REST endpoint denied when authorize_rest_call refuses (and when it throws)
TEST_CASE("REST endpoint is denied when authorize_rest_call refuses or throws and query never executes",
          "[embedder][rest_authz]") {
    TempTestConfig cfg{kRestAuthConfig, "flapi_rest_deny"};
    // If executed, this query throws an internal DuckDB error (HTTP 500).
    cfg.writeSqlTemplate("boom.sql", "SELECT error('MUST_NOT_EXECUTE') AS x");
    cfg.writeEndpoint("boom.yaml",
                      "url-path: /api/v1/boom\n"
                      "method: GET\n"
                      "template-source: boom.sql\n"
                      "connection: [host]\n");

    std::atomic<int> authz_calls{0};
    std::atomic<int> finished_calls{0};
    std::atomic<bool> throw_mode{false};

    Embedder::Options opts;
    opts.authorize_rest_call = [&](const RestCall& call) -> std::optional<RestCallRefusal> {
        authz_calls.fetch_add(1);
        if (throw_mode.load()) {
            throw std::runtime_error("TOP-SECRET-INTERNAL-DETAIL");
        }
        if (call.route_template == "/api/v1/boom") {
            return RestCallRefusal{429, "application/json", R"({"code":"HOST_DENY","msg":"blocked by policy"})"};
        }
        return std::nullopt;
    };
    opts.rest_call_finished = [&](const RestCall&, int, std::int64_t, std::int64_t) {
        finished_calls.fetch_add(1);
    };

    ServedEmbedder srv(cfg.configPath(), std::move(opts));

    const auto denied = HTTPClient::get(srv.base + "/api/v1/boom");
    REQUIRE(denied);
    CHECK(denied->status_code == 429);
    CHECK(denied->body == R"({"code":"HOST_DENY","msg":"blocked by policy"})");
    CHECK(authz_calls.load() == 1);
    CHECK(finished_calls.load() == 0);

    throw_mode.store(true);
    const auto threw = HTTPClient::get(srv.base + "/api/v1/boom");
    REQUIRE(threw);
    CHECK(threw->status_code == 500);
    CHECK_THAT(threw->body, ContainsSubstring("The host could not authorize this request."));
    CHECK(threw->body.find("TOP-SECRET-INTERNAL-DETAIL") == std::string::npos);
    CHECK(authz_calls.load() == 2);
    CHECK(finished_calls.load() == 0);
}

// Case (b): REST endpoint allowed, host_authorizes_rest_calls skips role check while keeping auth,
// rest_call_finished fires with caller/status/rows/duration, and generateOpenAPIDoc() works.
TEST_CASE("REST endpoint allowed with host_authorizes_rest_calls fires rest_call_finished and skips role check",
          "[embedder][rest_authz]") {
    TempTestConfig cfg{kRestAuthConfig, "flapi_rest_allow"};
    cfg.writeSqlTemplate("items.sql",
                         "SELECT * FROM (VALUES (1, 'a'), (2, 'b'), (3, 'c')) AS t(id, name)");
    cfg.writeEndpoint("items.yaml",
                      "url-path: /api/v1/items/:group\n"
                      "method: GET\n"
                      "template-source: items.sql\n"
                      "connection: [host]\n"
                      "with-pagination: false\n"
                      "auth:\n"
                      "  enabled: true\n"
                      "  type: basic\n"
                      "  roles: [admin]\n"
                      "  users:\n"
                      "    - username: bob\n"
                      "      password: bob-pw\n"
                      "      roles: [analyst]\n");
    cfg.writeEndpoint("hb.yaml",
                      "url-path: /api/v1/hb\n"
                      "method: GET\n"
                      "template-source: items.sql\n"
                      "connection: [host]\n"
                      "with-pagination: false\n");

    std::mutex mu;
    std::vector<FinishedRecord> finished;
    std::vector<std::string> authorized_subjects;

    Embedder::Options opts;
    opts.host_authorizes_rest_calls = true;
    opts.service_routes = false;
    opts.authorize_rest_call = [&](const RestCall& call) -> std::optional<RestCallRefusal> {
        std::lock_guard<std::mutex> lock(mu);
        authorized_subjects.push_back(call.method + " " + call.route_template + " " +
                                        (call.principal.authenticated ? call.principal.subject : "anon"));
        if (call.route_template == "/api/v1/items/:group") {
            CHECK(call.path == "/api/v1/items/sales");
            CHECK(call.path_params.at("group") == "sales");
            CHECK(call.principal.authenticated);
            CHECK(call.principal.subject == "bob");
            CHECK(call.principal.auth_type == "basic");
            CHECK(call.endpoint != nullptr);
            CHECK_FALSE(call.is_heartbeat);
        }
        return std::nullopt;
    };
    opts.rest_call_finished = [&](const RestCall& call, int status, std::int64_t rows, std::int64_t duration_ms) {
        std::lock_guard<std::mutex> lock(mu);
        finished.push_back(FinishedRecord{
            call.method,
            call.path,
            call.route_template,
            call.principal.authenticated,
            call.principal.subject,
            call.principal.auth_type,
            call.is_heartbeat,
            status,
            rows,
            duration_ms,
        });
    };

    duckdb::DuckDB db(nullptr);
    opts.config_file = cfg.configPath();
    opts.port = freePort();
    opts.host = "127.0.0.1";
    opts.persist_mcp_tasks = false;
    opts.load_cloud_credentials = false;
    const std::string base = "http://127.0.0.1:" + std::to_string(opts.port);
    auto emb = std::make_unique<Embedder>(db, opts);

    // generateOpenAPIDoc(false) (default) works with service_routes = false and skips DESCRIBE SQL
    const std::string yaml_no_desc = emb->generateOpenAPIDoc();
    CHECK_THAT(yaml_no_desc, ContainsSubstring("openapi:"));
    CHECK_THAT(yaml_no_desc, ContainsSubstring("/api/v1/items/:group"));
    {
        YAML::Node parsed = YAML::Load(yaml_no_desc);
        auto items_node =
            parsed["paths"]["/api/v1/items/:group"]["get"]["responses"]["200"]["content"]["application/json"]["schema"]
                  ["items"];
        CHECK_FALSE(items_node["properties"].IsDefined());
    }

    // generateOpenAPIDoc(true) runs DESCRIBE and includes inferred column properties
    const std::string yaml_desc = emb->generateOpenAPIDoc(true);
    {
        YAML::Node parsed = YAML::Load(yaml_desc);
        auto props =
            parsed["paths"]["/api/v1/items/:group"]["get"]["responses"]["200"]["content"]["application/json"]["schema"]
                  ["items"]["properties"];
        CHECK(props.IsMap());
        CHECK(props["id"].IsDefined());
        CHECK(props["name"].IsDefined());
    }

    std::thread server([&emb] { emb->serve(); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto r = HTTPClient::get(base + "/api/v1/items/sales", basicAuth("bob", "bob-pw"));
            r && r->status_code == 200) {
            // Check 401 still enforced when credentials missing
            auto unauth = HTTPClient::get(base + "/api/v1/items/sales");
            REQUIRE(unauth);
            CHECK(unauth->status_code == 401);
            // Service routes are off
            auto doc_route = HTTPClient::get(base + "/doc.yaml");
            REQUIRE(doc_route);
            CHECK(doc_route->status_code == 404);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

    emb->stop();
    server.join();
    emb.reset();

    std::lock_guard<std::mutex> lock(mu);
    REQUIRE(finished.size() >= 1);
    bool saw_items = false;
    for (const auto& rec : finished) {
        if (rec.route_template == "/api/v1/items/:group") {
            saw_items = true;
            CHECK(rec.method == "GET");
            CHECK(rec.path == "/api/v1/items/sales");
            CHECK(rec.authenticated);
            CHECK(rec.subject == "bob");
            CHECK(rec.auth_type == "basic");
            CHECK_FALSE(rec.is_heartbeat);
            CHECK(rec.status_code == 200);
            CHECK(rec.rows == 3);
            CHECK(rec.duration_ms >= 0);
        }
    }
    CHECK(saw_items);
}

// Heartbeat warmEndpoint() must also pass through authorize_rest_call with is_heartbeat = true
TEST_CASE("heartbeat warmEndpoint is gated through authorize_rest_call and rest_call_finished",
          "[embedder][rest_authz][heartbeat]") {
    TempDirectory tmp("flapi_rest_hb");
    tmp.createSubdir("sqls");
    auto config_path = tmp.writeFile("flapi.yaml", R"(
project-name: embed-rest-hb-test
template:
  path: ./sqls
connections:
  host:
    properties: {}
duckdb:
  default-extensions: []
heartbeat:
  enabled: true
  worker-interval: 1
)");
    tmp.writeFile("sqls/hb.sql", "SELECT 42 AS answer");
    tmp.writeFile("sqls/hb.yaml",
                  "url-path: /api/v1/hb\n"
                  "method: GET\n"
                  "template-source: hb.sql\n"
                  "connection: [host]\n"
                  "with-pagination: false\n"
                  "heartbeat:\n"
                  "  enabled: true\n");

    std::atomic<int> hb_authz{0};
    std::atomic<int> hb_finished{0};
    std::atomic<bool> saw_unauth_hb{false};

    Embedder::Options opts;
    opts.config_file = config_path.string();
    opts.port = freePort();
    opts.host = "127.0.0.1";
    opts.persist_mcp_tasks = false;
    opts.load_cloud_credentials = false;
    opts.authorize_rest_call = [&](const RestCall& call) -> std::optional<RestCallRefusal> {
        if (call.is_heartbeat && call.route_template == "/api/v1/hb") {
            hb_authz.fetch_add(1);
            if (!call.principal.authenticated) {
                saw_unauth_hb.store(true);
            }
        }
        return std::nullopt;
    };
    opts.rest_call_finished = [&](const RestCall& call, int status, std::int64_t, std::int64_t duration_ms) {
        if (call.is_heartbeat && call.route_template == "/api/v1/hb" && status == 200 && duration_ms >= 0) {
            hb_finished.fetch_add(1);
        }
    };

    duckdb::DuckDB db(nullptr);
    auto emb = std::make_unique<Embedder>(db, std::move(opts));
    std::thread server([&emb] { emb->serve(); });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline && hb_finished.load() == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    emb->stop();
    server.join();
    emb.reset();

    CHECK(hb_authz.load() >= 1);
    CHECK(saw_unauth_hb.load());
    CHECK(hb_finished.load() >= 1);
}

// Case (d): cache_refresh_hook gates background cache refreshes
TEST_CASE("cache_refresh_hook gates refreshes, fails closed on missing run or throw, and leaves cache untouched",
          "[embedder][cache_hook]") {
    TempDirectory tmp("flapi_cache_hook");
    auto sqls = tmp.createSubdir("sqls");
    auto config_path = tmp.writeFile("flapi.yaml", R"(
project-name: cache-hook-test
template:
  path: ./sqls
connections:
  host:
    properties: {}
duckdb:
  default-extensions: []
cache:
  backend: native
  warmup: never
  scheduler:
    enabled: false
)");
    tmp.writeFile("sqls/items.sql", "SELECT val FROM memory.main.items_cache");
    tmp.writeFile("sqls/populate.sql",
                  "CREATE OR REPLACE TABLE {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS "
                  "SELECT '{{#cache.full}}FULL{{/cache.full}}updated' AS val");
    tmp.writeFile("sqls/items.yaml",
                  "url-path: /api/v1/cached\n"
                  "method: GET\n"
                  "template-source: items.sql\n"
                  "connection: [host]\n"
                  "cache:\n"
                  "  enabled: true\n"
                  "  schema: main\n"
                  "  table: items_cache\n"
                  "  template-file: populate.sql\n");

    duckdb::DuckDB db(nullptr);
    duckdb::Connection conn(db);

    auto cm = std::make_shared<ConfigManager>(config_path);
    cm->loadConfig();
    auto dm = std::make_shared<DatabaseManager>();
    dm->initializeDBManagerFromHostDatabase(cm, db);
    auto cache_mgr = dm->getCacheManager();
    REQUIRE(cache_mgr);

    const auto endpoints = cm->getEndpoints();
    REQUIRE(endpoints->size() == 1);
    const EndpointConfig ep = (*endpoints)[0];
    std::map<std::string, std::string> params;

    // Seed table via flAPI itself so native requireOwnTable recognizes ownership,
    // then overwrite its value to 'initial' so we can prove refused refreshes leave it untouched.
    REQUIRE(cache_mgr->refreshCache(cm, ep, params));
    REQUIRE_FALSE(conn.Query("UPDATE items_cache SET val = 'initial'")->HasError());

    enum class Mode { Refuse, AllowWithoutRun, ThrowBeforeRun, AllowAndRun };
    std::atomic<Mode> mode{Mode::Refuse};
    std::atomic<int> hook_calls{0};
    std::string seen_table;
    bool seen_full = false;

    cache_mgr->setRefreshHook(
        [&](const CacheRefreshContext& ctx, const std::function<void()>& run) -> std::optional<CacheRefreshRefusal> {
            hook_calls.fetch_add(1);
            seen_table = ctx.table;
            seen_full = ctx.full;
            switch (mode.load()) {
                case Mode::Refuse:
                    return CacheRefreshRefusal{"denied by RouteGuard"};
                case Mode::AllowWithoutRun:
                    return std::nullopt;
                case Mode::ThrowBeforeRun:
                    throw std::runtime_error("hook boom");
                case Mode::AllowAndRun:
                    run();
                    return std::nullopt;
            }
            return std::nullopt;
        });

    auto current_val = [&]() -> std::string {
        auto res = conn.Query("SELECT val FROM items_cache");
        REQUIRE_FALSE(res->HasError());
        auto chunk = res->Fetch();
        REQUIRE(chunk);
        REQUIRE(chunk->size() == 1);
        return chunk->GetValue(0, 0).ToString();
    };

    // Refused refresh: throws, does not touch cache
    REQUIRE_THROWS_WITH(cache_mgr->refreshCache(cm, ep, params), ContainsSubstring("denied by RouteGuard"));
    CHECK(seen_table == "items_cache");
    CHECK(current_val() == "initial");

    // Returning nullopt without calling run(): fails closed
    mode.store(Mode::AllowWithoutRun);
    REQUIRE_THROWS_AS(cache_mgr->refreshCache(cm, ep, params), std::runtime_error);
    CHECK(current_val() == "initial");

    // Throwing before run(): fails closed
    mode.store(Mode::ThrowBeforeRun);
    REQUIRE_THROWS_AS(cache_mgr->refreshCache(cm, ep, params), std::runtime_error);
    CHECK(current_val() == "initial");

    // Allowed refresh: runs populate and updates table
    mode.store(Mode::AllowAndRun);
    CacheRefreshRequest req;
    req.full = true;
    CHECK(cache_mgr->refreshCache(cm, ep, params, req));
    CHECK(seen_full);
    CHECK(current_val() != "initial");
    CHECK(hook_calls.load() == 4);

    // Also verify warmUpCaches does not hang when hook refuses an unbuilt cache
    REQUIRE_FALSE(conn.Query("DROP TABLE items_cache")->HasError());
    cache_mgr->initializeReadiness(cm);
    mode.store(Mode::Refuse);
    auto cfg_always = std::make_shared<ConfigManager>(config_path);
    cfg_always->loadConfig();
    cfg_always->setCacheWarmupOverride(CacheWarmupMode::Always);
    cache_mgr->warmUpCaches(cfg_always);
    CHECK(cache_mgr->getEndpointReadiness(cfg_always, ep).state == CacheManager::ReadinessState::Failed);

    dm->reset();
}

// Case (e): Pre-attached DuckLake catalog alias is reused without re-attaching or detaching on teardown
TEST_CASE("Embedder reuses host pre-attached DuckLake alias without re-attaching or detaching",
          "[embedder][ducklake]") {
    TempDirectory tmp("flapi_host_ducklake");
    auto sqls = tmp.createSubdir("sqls");
    auto meta_path = tmp.fsPath() / "host.ducklake";
    auto data_path = tmp.createSubdir("data");

    // Config intentionally omits metadata-path and data-path!
    auto config_path = tmp.writeFile("flapi.yaml", R"(
project-name: host-ducklake-test
template:
  path: ./sqls
connections:
  host:
    properties: {}
duckdb:
  default-extensions: []
cache:
  backend: ducklake
  warmup: never
  scheduler:
    enabled: false
)");
    tmp.writeFile("sqls/q.sql", "SELECT v FROM host_lake.main.seeded");
    tmp.writeFile("sqls/q.yaml",
                  "url-path: /api/v1/seeded\n"
                  "method: GET\n"
                  "template-source: q.sql\n"
                  "connection: [host]\n"
                  "with-pagination: false\n");

    duckdb::DuckDB host_db(nullptr);
    duckdb::Connection host_conn(host_db);
    // Load local ducklake extension if needed and pre-attach under host_lake.
    auto load_res = host_conn.Query("LOAD ducklake");
    if (load_res->HasError()) {
        SKIP("ducklake extension not loadable in this environment: " + load_res->GetError());
    }
    const std::string attach_sql = "ATTACH 'ducklake:" + meta_path.string() + "' AS host_lake (DATA_PATH '" +
                                   data_path.string() + "')";
    REQUIRE_FALSE(host_conn.Query(attach_sql)->HasError());
    REQUIRE_FALSE(host_conn.Query("CREATE TABLE host_lake.main.seeded AS SELECT 'from-host' AS v")->HasError());

    // Wrong alias (missing) must fail fast
    {
        Embedder::Options missing_opts;
        missing_opts.config_file = config_path.string();
        missing_opts.port = freePort();
        missing_opts.host = "127.0.0.1";
        missing_opts.persist_mcp_tasks = false;
        missing_opts.load_cloud_credentials = false;
        missing_opts.host_ducklake_alias = "does_not_exist";
        REQUIRE_THROWS_AS(Embedder(host_db, missing_opts), std::runtime_error);
    }

    // Matching pre-attached alias (case-insensitive) succeeds, serves data, and stays attached after teardown
    {
        Embedder::Options opts;
        opts.host_ducklake_alias = "HOST_LAKE";
        ExternalDbServed srv(host_db, config_path.string(), std::move(opts));
        auto res = HTTPClient::get(srv.base + "/api/v1/seeded");
        REQUIRE(res);
        CHECK(res->status_code == 200);
        CHECK_THAT(res->body, ContainsSubstring("from-host"));
    }

    // Still attached and queryable on host_db after Embedder teardown
    auto check_attached = host_conn.Query(
        "SELECT type FROM duckdb_databases() WHERE database_name = 'host_lake'");
    REQUIRE_FALSE(check_attached->HasError());
    auto attached_chunk = check_attached->Fetch();
    REQUIRE(attached_chunk);
    REQUIRE(attached_chunk->size() == 1);
    CHECK(attached_chunk->GetValue(0, 0).ToString() == "ducklake");

    auto check_data = host_conn.Query("SELECT v FROM host_lake.main.seeded");
    REQUIRE_FALSE(check_data->HasError());
    auto data_chunk = check_data->Fetch();
    REQUIRE(data_chunk);
    REQUIRE(data_chunk->size() == 1);
    CHECK(data_chunk->GetValue(0, 0).ToString() == "from-host");

    // Non-ducklake database with the same alias must fail fast
    REQUIRE_FALSE(host_conn.Query("ATTACH ':memory:' AS not_a_lake")->HasError());
    {
        Embedder::Options bad_type_opts;
        bad_type_opts.config_file = config_path.string();
        bad_type_opts.port = freePort();
        bad_type_opts.host = "127.0.0.1";
        bad_type_opts.persist_mcp_tasks = false;
        bad_type_opts.load_cloud_credentials = false;
        bad_type_opts.host_ducklake_alias = "not_a_lake";
        REQUIRE_THROWS_AS(Embedder(host_db, bad_type_opts), std::runtime_error);
    }

    // Empty host_ducklake_alias must NOT silently hijack an existing host catalog named 'cache'
    auto explicit_path_cfg = tmp.writeFile("flapi_no_reuse.yaml",
                                           "project-name: no-hijack-test\n"
                                           "template:\n  path: ./sqls\n"
                                           "connections:\n  host:\n    properties: {}\n"
                                           "duckdb:\n  default-extensions: []\n"
                                           "cache:\n  backend: ducklake\n  warmup: never\n"
                                           "  scheduler:\n    enabled: false\n"
                                           "  ducklake:\n    alias: host_lake\n"
                                           "    metadata-path: " + (tmp.fsPath() / "other.ducklake").string() + "\n"
                                           "    data-path: " + tmp.createSubdir("other_data").string() + "\n");
    {
        Embedder::Options no_opt_in_opts;
        no_opt_in_opts.config_file = explicit_path_cfg.string();
        no_opt_in_opts.port = freePort();
        no_opt_in_opts.host = "127.0.0.1";
        no_opt_in_opts.persist_mcp_tasks = false;
        no_opt_in_opts.load_cloud_credentials = false;
        // host_ducklake_alias intentionally empty -> must attempt ATTACH and fail on alias collision
        REQUIRE_THROWS_AS(Embedder(host_db, no_opt_in_opts), std::runtime_error);
    }
    // Original host_lake stays attached and intact after failed construction
    auto still_there = host_conn.Query("SELECT v FROM host_lake.main.seeded");
    REQUIRE_FALSE(still_there->HasError());
    auto still_chunk = still_there->Fetch();
    REQUIRE(still_chunk);
    CHECK(still_chunk->GetValue(0, 0).ToString() == "from-host");

    // Mismatched YAML cache.ducklake.alias vs host_ducklake_alias must fail fast
    {
        Embedder::Options mismatch_opts;
        mismatch_opts.config_file = explicit_path_cfg.string();  // alias: host_lake
        mismatch_opts.port = freePort();
        mismatch_opts.host = "127.0.0.1";
        mismatch_opts.persist_mcp_tasks = false;
        mismatch_opts.load_cloud_credentials = false;
        mismatch_opts.host_ducklake_alias = "different_alias";
        REQUIRE_THROWS_WITH(Embedder(host_db, mismatch_opts),
                            ContainsSubstring("does not match Embedder::Options::host_ducklake_alias"));
    }

    // Case-insensitive cacheTableExists / listCatalogTables find host_lake when queried as HOST_LAKE
    {
        auto cm = std::make_shared<ConfigManager>(config_path);
        cm->setHostDuckLakeAlias("HOST_LAKE");
        cm->loadConfig();
        auto dm = std::make_shared<DatabaseManager>();
        dm->initializeDBManagerFromHostDatabase(cm, host_db);
        auto cache_mgr = dm->getCacheManager();
        REQUIRE(cache_mgr);
        CHECK(cache_mgr->cacheTableExists("HOST_LAKE", "main", "seeded"));
        CHECK(cache_mgr->listCatalogTables("HOST_LAKE").count({"main", "seeded"}) == 1);
        dm->reset();
    }
}

// Addendum #1050: host_catalog_write_mutex replaces CacheManager's internal catalog write mutex
TEST_CASE("CacheManager lockCatalogWrites, refreshCache, and performCompaction use host_catalog_write_mutex",
          "[embedder][cache_hook][mutex]") {
    TempDirectory tmp("flapi_catalog_mutex");
    tmp.createSubdir("sqls");
    auto config_path = tmp.writeFile("flapi.yaml", R"(
project-name: catalog-mutex-test
template:
  path: ./sqls
connections:
  host:
    properties: {}
duckdb:
  default-extensions: []
cache:
  backend: native
  warmup: never
  scheduler:
    enabled: false
)");
    tmp.writeFile("sqls/items.sql", "SELECT val FROM memory.main.items_cache");
    tmp.writeFile("sqls/populate.sql",
                  "CREATE OR REPLACE TABLE {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS SELECT 'ok' AS val");
    tmp.writeFile("sqls/items.yaml",
                  "url-path: /api/v1/items\n"
                  "method: GET\n"
                  "template-source: items.sql\n"
                  "connection: [host]\n"
                  "cache:\n"
                  "  enabled: true\n"
                  "  schema: main\n"
                  "  table: items_cache\n"
                  "  template-file: populate.sql\n");

    auto shared_mutex = std::make_shared<std::mutex>();
    auto cm = std::make_shared<ConfigManager>(config_path);
    cm->loadConfig();
    duckdb::DuckDB db(nullptr);
    auto dm = std::make_shared<DatabaseManager>();
    dm->initializeDBManagerFromHostDatabase(cm, db);
    auto cache_mgr = dm->getCacheManager();
    REQUIRE(cache_mgr);
    cache_mgr->setCatalogWriteMutex(shared_mutex);

    // 1. lockCatalogWrites() returns a lock owning *shared_mutex
    {
        auto lk = cache_mgr->lockCatalogWrites();
        CHECK(lk.mutex() == shared_mutex.get());
        CHECK(lk.owns_lock());
    }

    // 2. refreshCache() blocks on *shared_mutex while host holds it
    const EndpointConfig ep = (*cm->getEndpoints())[0];
    {
        std::unique_lock<std::mutex> host_lock(*shared_mutex);
        std::atomic<bool> finished{false};
        std::thread refresher([&] {
            std::map<std::string, std::string> params;
            cache_mgr->refreshCache(cm, ep, params);
            finished.store(true);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK_FALSE(finished.load());
        host_lock.unlock();
        refresher.join();
        CHECK(finished.load());
    }

    // 3. dropObsoleteCacheTable() also locks *shared_mutex
    {
        std::unique_lock<std::mutex> host_lock(*shared_mutex);
        std::atomic<bool> finished{false};
        std::thread dropper([&] {
            (void)cache_mgr->dropObsoleteCacheTable(cm, "main", "nonexistent_table");
            finished.store(true);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK_FALSE(finished.load());
        host_lock.unlock();
        dropper.join();
        CHECK(finished.load());
    }

    dm->reset();

    // 4. performCompaction() on a real DuckLake catalog also locks *shared_mutex
    {
        TempDirectory dl_tmp("flapi_compact_mutex");
        dl_tmp.createSubdir("sqls");
        auto dl_meta = dl_tmp.fsPath() / "compact.ducklake";
        auto dl_data = dl_tmp.createSubdir("data");
        auto dl_cfg_path = dl_tmp.writeFile("flapi.yaml",
                                            "project-name: compact-mutex-test\n"
                                            "template:\n  path: ./sqls\n"
                                            "connections:\n  host:\n    properties: {}\n"
                                            "duckdb:\n  default-extensions: []\n"
                                            "cache:\n  backend: ducklake\n  warmup: never\n"
                                            "  scheduler:\n    enabled: false\n"
                                            "  ducklake:\n    alias: c_lake\n"
                                            "    metadata-path: " + dl_meta.string() + "\n"
                                            "    data-path: " + dl_data.string() + "\n");
        duckdb::DuckDB dl_db(nullptr);
        duckdb::Connection dl_conn(dl_db);
        auto load_res = dl_conn.Query("LOAD ducklake");
        if (!load_res->HasError()) {
            auto dl_cm = std::make_shared<ConfigManager>(dl_cfg_path);
            dl_cm->loadConfig();
            auto dl_dm = std::make_shared<DatabaseManager>();
            dl_dm->initializeDBManagerFromHostDatabase(dl_cm, dl_db);
            auto dl_cache = dl_dm->getCacheManager();
            REQUIRE(dl_cache);
            dl_cache->setCatalogWriteMutex(shared_mutex);

            std::unique_lock<std::mutex> host_lock(*shared_mutex);
            std::atomic<bool> finished{false};
            std::thread compactor([&] {
                (void)dl_cache->performCompaction(dl_cm);
                finished.store(true);
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            CHECK_FALSE(finished.load());
            host_lock.unlock();
            compactor.join();
            CHECK(finished.load());
            dl_dm->reset();
        }
    }
}

// Addendum #1055: internal_sql_scope_hook wraps ONLY flAPI internal SQL
TEST_CASE("internal_sql_scope_hook wraps executeDuckLakeQuery, compaction, and CountGeneration but not user queries",
          "[embedder][internal_sql_scope]") {
    TempDirectory tmp("flapi_internal_scope");
    tmp.createSubdir("sqls");
    auto meta_path = tmp.fsPath() / "scope.ducklake";
    auto data_path = tmp.createSubdir("data");
    auto config_path = tmp.writeFile("flapi.yaml",
                                     "project-name: internal-scope-test\n"
                                     "template:\n  path: ./sqls\n"
                                     "connections:\n  host:\n    properties: {}\n"
                                     "duckdb:\n  default-extensions: []\n"
                                     "cache:\n  backend: ducklake\n  warmup: never\n"
                                     "  scheduler:\n    enabled: false\n"
                                     "  ducklake:\n    alias: s_lake\n"
                                     "    metadata-path: " + meta_path.string() + "\n"
                                     "    data-path: " + data_path.string() + "\n");
    tmp.writeFile("sqls/q.sql", "SELECT 1 AS n FROM s_lake.main.items");
    tmp.writeFile("sqls/q.yaml",
                  "url-path: /api/v1/q\n"
                  "method: GET\n"
                  "template-source: q.sql\n"
                  "connection: [host]\n"
                  "with-pagination: true\n"
                  "total-count: true\n"
                  "cache:\n"
                  "  enabled: true\n"
                  "  schema: main\n"
                  "  table: items\n");

    duckdb::DuckDB db(nullptr);
    duckdb::Connection conn(db);
    auto load_res = conn.Query("LOAD ducklake");
    if (load_res->HasError()) {
        SKIP("ducklake extension not loadable in this environment: " + load_res->GetError());
    }

    std::atomic<int> scope_depth{0};
    std::atomic<int> scope_calls{0};

    auto cm = std::make_shared<ConfigManager>(config_path);
    cm->loadConfig();
    auto dm = std::make_shared<DatabaseManager>();
    dm->setInternalSqlScopeHook([&](const std::function<void()>& run) {
        scope_calls.fetch_add(1);
        scope_depth.fetch_add(1);
        struct Dec {
            std::atomic<int>& d;
            ~Dec() { d.fetch_sub(1); }
        } dec{scope_depth};
        run();
    });
    dm->initializeDBManagerFromHostDatabase(cm, db);
    CHECK(scope_calls.load() > 0);  // startup internal probes ran inside scope

    // executeDuckLakeQuery MUST enter internal scope
    const int before_dl = scope_calls.load();
    std::map<std::string, std::string> params;
    (void)dm->executeDuckLakeQuery("SELECT 1 AS ok", params);
    CHECK(scope_calls.load() == before_dl + 1);

    // executeDuckLakeScript without target MUST NOT enter internal scope at all
    const int before_bare_script = scope_calls.load();
    (void)dm->executeDuckLakeScript(
        "CREATE OR REPLACE TABLE s_lake.main.items AS SELECT * FROM (VALUES (1), (2), (3)) AS t(n)");
    CHECK(scope_calls.load() == before_bare_script);

    // executeDuckLakeScript WITH target wraps ONLY require_target() (+1), NOT populate template SQL
    const int before_pop = scope_calls.load();
    PopulateTarget target{"s_lake", "main", "items"};
    (void)dm->executeDuckLakeScript(
        "CREATE OR REPLACE TABLE s_lake.main.items AS SELECT * FROM (VALUES (1), (2), (3)) AS t(n)", &target, false);
    CHECK(scope_calls.load() == before_pop + 1);

    // executeDuckLakeScript WITH target + record wraps require_target() AND record() (+2)
    const int before_pop_rec = scope_calls.load();
    PopulateTarget target_rec{"s_lake", "main", "items"};
    target_rec.record = [](std::optional<int64_t>) { return "SELECT 1"; };
    (void)dm->executeDuckLakeScript(
        "CREATE OR REPLACE TABLE s_lake.main.items AS SELECT * FROM (VALUES (1), (2), (3)) AS t(n)", &target_rec, false);
    CHECK(scope_calls.load() == before_pop_rec + 2);

    // executeInternalMaintenanceScript MUST enter internal scope (+1)
    const int before_maint = scope_calls.load();
    (void)dm->executeInternalMaintenanceScript("SELECT 1");
    CHECK(scope_calls.load() == before_maint + 1);

    // performCompaction MUST enter internal scope (via executeDuckLakeQuery)
    const int before_cmp = scope_calls.load();
    auto cache_mgr = dm->getCacheManager();
    REQUIRE(cache_mgr);
    (void)cache_mgr->performCompaction(cm);
    CHECK(scope_calls.load() > before_cmp);

    // Plain non-cached endpoint query MUST NOT enter internal scope
    tmp.writeFile("sqls/plain.sql", "SELECT 7 AS n");
    tmp.writeFile("sqls/plain.yaml",
                  "url-path: /api/v1/plain\n"
                  "method: GET\n"
                  "template-source: plain.sql\n"
                  "connection: [host]\n"
                  "with-pagination: false\n");
    auto cm2 = std::make_shared<ConfigManager>(config_path);
    cm2->loadConfig();
    const EndpointConfig* plain_ep = nullptr;
    for (const auto& candidate : *cm2->getEndpoints()) {
        if (candidate.urlPath == "/api/v1/plain") {
            plain_ep = &candidate;
        }
    }
    REQUIRE(plain_ep != nullptr);
    const int before_plain = scope_calls.load();
    std::map<std::string, std::string> plain_params;
    (void)dm->executeQuery(*plain_ep, plain_params, /*with_pagination=*/false, DatabaseManager::TotalCount::Skip);
    CHECK(scope_calls.load() == before_plain);

    // Endpoint query: CountGeneration enters internal scope, while endpoint SQL itself does NOT
    // We verify CountGeneration triggered at least one internal scope call on the paginated DuckLake read.
    const int before_ep = scope_calls.load();
    const EndpointConfig* cached_ep = nullptr;
    for (const auto& candidate : *cm2->getEndpoints()) {
        if (candidate.urlPath == "/api/v1/q") {
            cached_ep = &candidate;
        }
    }
    REQUIRE(cached_ep != nullptr);
    std::map<std::string, std::string> ep_params{{"limit", "1"}, {"offset", "0"}};
    (void)dm->executeQuery(*cached_ep, ep_params, /*with_pagination=*/true, DatabaseManager::TotalCount::Exact);
    CHECK(scope_calls.load() > before_ep);

    // Ensure scope was cleanly unwound
    CHECK(scope_depth.load() == 0);

    // Failing closed: hook that returns without invoking run() MUST throw std::runtime_error
    dm->setInternalSqlScopeHook([](const std::function<void()>& /*run*/) {
        // intentionally skip invoking run()
    });
    std::map<std::string, std::string> fail_params;
    REQUIRE_THROWS_WITH(dm->executeDuckLakeQuery("SELECT 1", fail_params),
                        ContainsSubstring("without invoking run()"));

    // Teardown with a broken/throwing hook MUST NOT terminate the process
    dm->setInternalSqlScopeHook([](const std::function<void()>& /*run*/) {
        throw std::runtime_error("teardown hook error");
    });
    REQUIRE_NOTHROW(dm->reset());
}
