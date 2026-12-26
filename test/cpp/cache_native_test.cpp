#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "cache_manager.hpp"
#include "config_manager.hpp"
#include "database_manager.hpp"
#include "heartbeat_worker.hpp"
#include "pack.hpp"
#include "server_startup.hpp"
#include "sql_template_processor.hpp"
#include "test_utils.hpp"

// Endpoint caches in flAPI's own database (#321, #323), against a real DuckDB. The same through the
// binary: test/integration/test_cache_native.py.

using namespace flapi;
using namespace flapi::test;

namespace {

constexpr const char* kCreate =
    "CREATE OR REPLACE TABLE {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS SELECT 1 AS id, "
    "'{{{cache.previousSnapshotTimestamp}}}' AS since";

std::string nativeConfig(const std::string& extra = "") {
    return "project-name: native\ntemplate:\n  path: ./sqls\nconnections:\n  test:\n    properties:\n      a: b\n" +
           extra;
}

void writeCached(TempTestConfig& temp, const std::string& name) {
    temp.writeEndpoint(name + ".yaml", "url-path: /" + name + "\nmethod: GET\ntemplate-source: " + name +
                                           ".sql\nconnection: [test]\ncache:\n  enabled: true\n  table: " + name +
                                           "\n  template-file: " + name + "_cache.sql\n");
    temp.writeSqlTemplate(name + ".sql", "SELECT * FROM {{cache.catalog}}.{{cache.schema}}.{{cache.table}}");
    temp.writeSqlTemplate(name + "_cache.sql", kCreate);
}

// The directory flapi is started from, for as long as this lives.
struct StartedFrom {
    explicit StartedFrom(const std::filesystem::path& dir) : previous(std::filesystem::current_path()) {
        std::filesystem::current_path(dir);
    }
    ~StartedFrom() { std::filesystem::current_path(previous); }
    std::filesystem::path previous;
};

// A project with one cached endpoint and its database, open.
struct Opened {
    explicit Opened(TempTestConfig& temp) : config(temp.createConfigManager()), db(std::make_shared<DatabaseManager>()) {
        db->initializeDBManagerFromConfig(config);
        cache = db->getCacheManager();
    }
    ~Opened() { db->reset(); }

    crow::json::rvalue query(const std::string& sql) {
        std::map<std::string, std::string> params;
        return crow::json::load(db->executeQuery(sql, params, false).data.dump());
    }
    std::string one(const std::string& sql) {
        const auto rows = query(sql);
        REQUIRE(rows.size() == 1);
        return rows[0]["v"].s();
    }
    EndpointConfig endpoint(const std::string& path) {
        const auto found = config->getEndpointForPath(path);
        REQUIRE(found);
        return *found;
    }
    void refresh(const std::string& path) {
        std::map<std::string, std::string> params;
        REQUIRE(cache->refreshCache(config, endpoint(path), params));
    }

    std::shared_ptr<ConfigManager> config;
    std::shared_ptr<DatabaseManager> db;
    std::shared_ptr<CacheManager> cache;
};

}  // namespace

TEST_CASE("The catalog of native caches is flAPI's own database", "[cache_native]") {
    SECTION("in memory") {
        TempTestConfig temp(nativeConfig(), "native_memory");
        writeCached(temp, "orders");
        Opened o(temp);
        REQUIRE(o.config->getCacheCatalog() == "memory");
        o.refresh("/orders");
        REQUIRE(o.one("SELECT CAST(id AS VARCHAR) AS v FROM memory.cache.orders") == "1");
    }
    SECTION("a file, whose name needs quotes") {
        TempTestConfig temp(nativeConfig("duckdb:\n  db_path: ./my-cache.db\n"), "native_quoted");
        writeCached(temp, "orders");
        temp.writeSqlTemplate("orders_cache.sql", kCreate);
        const StartedFrom dir(temp.dirPath());
        Opened o(temp);
        REQUIRE(o.config->getCacheCatalog() == "my-cache");
        o.refresh("/orders");
        REQUIRE(o.one("SELECT CAST(id AS VARCHAR) AS v FROM \"my-cache\".cache.orders") == "1");
    }
    SECTION("DuckLake's is its alias") {
        TempTestConfig temp(nativeConfig("cache:\n  backend: ducklake\n  ducklake:\n    alias: lake\n"
                                         "    metadata-path: ./m.ducklake\n    data-path: ./d\n"), "native_lake");
        REQUIRE(temp.createConfigManager()->getCacheCatalog() == "lake");
    }
}

TEST_CASE("{{cache.catalog}} is quoted where a template left it bare", "[cache_native][template]") {
    TempTestConfig temp(nativeConfig(), "native_render");
    temp.writeEndpoint("orders.yaml", "url-path: /orders\nmethod: GET\ntemplate-source: orders.sql\nconnection: [test]\n"
                                      "cache:\n  enabled: true\n  table: orders\n");
    temp.writeSqlTemplate("orders.sql", "{{cache.catalog}}.t \"{{cache.catalog}}\".t '{{cache.catalog}}' "
                                        "{{{cache.catalog}}}.t {{#cache.catalog}}set{{/cache.catalog}}");
    const auto cm = temp.createConfigManager();
    SQLTemplateProcessor processor(cm);
    const auto render = [&](const std::string& catalog) {
        std::map<std::string, std::string> params{{"cacheCatalog", catalog}};
        return processor.loadAndProcessTemplate(*cm->getEndpointForPath("/orders"), params);
    };
    REQUIRE(render("flapi_cache") == "flapi_cache.t \"flapi_cache\".t 'flapi_cache' flapi_cache.t set");
    REQUIRE(render("my-cache") == "\"my-cache\".t \"my-cache\".t 'my-cache' \"my-cache\".t set");
    REQUIRE(render("order") == "\"order\".t \"order\".t 'order' \"order\".t set");
    REQUIRE(render("it's \"x\"") == "\"it's \"\"x\"\"\".t \"it's \"\"x\"\"\".t 'it''s \"x\"' \"it's \"\"x\"\"\".t set");
}

TEST_CASE("The native watermark is the start of the last successful refresh", "[cache_native][watermark]") {
    TempTestConfig temp(nativeConfig(), "native_watermark");
    writeCached(temp, "orders");
    writeCached(temp, "other");
    Opened o(temp);
    const auto watermark = [&](const std::string& path) {
        std::map<std::string, std::string> params;
        o.cache->renderRefreshTemplate(o.config, o.endpoint(path), params);
        REQUIRE(params.count("previousSnapshotId") == 0);
        return params.count("previousSnapshotTimestamp") == 0 ? std::string() : params["previousSnapshotTimestamp"];
    };
    const auto started = [&] {
        return o.one("SELECT strftime(max(sync_started_at), '%Y-%m-%d %H:%M:%S.%g') AS v FROM memory.audit.sync_events "
                     "WHERE cache_table = 'orders' AND status = 'success'");
    };

    REQUIRE(watermark("/orders").empty());
    o.refresh("/orders");
    const auto first = watermark("/orders");
    REQUIRE(first.rfind(started(), 0) == 0);
    REQUIRE(watermark("/other").empty());   // each table its own

    // A failure does not move it.
    temp.writeSqlTemplate("orders_cache.sql", "INSERT INTO nowhere SELECT 1");
    std::map<std::string, std::string> params;
    REQUIRE_THROWS(o.cache->refreshCache(o.config, o.endpoint("/orders"), params));
    REQUIRE(watermark("/orders") == first);

    // Nor does an audit row outlive its table: without the table the next build is a first build.
    std::map<std::string, std::string> none;
    o.db->executeQuery("DROP TABLE memory.cache.orders", none, false);
    REQUIRE(watermark("/orders").empty());
    REQUIRE_FALSE(o.cache->newestSnapshotTime(o.config, o.endpoint("/orders")).has_value());
}

TEST_CASE("Pruning the audit log keeps the watermark", "[cache_native][audit]") {
    TempTestConfig temp(nativeConfig(), "native_prune");
    writeCached(temp, "orders");
    Opened o(temp);
    o.refresh("/orders");
    const auto id = o.one("SELECT event_id AS v FROM memory.audit.sync_events");
    std::map<std::string, std::string> none;
    // A source that has been down for a while.
    o.db->executeQuery("INSERT INTO memory.audit.sync_events SELECT uuid()::VARCHAR, '/orders', 'orders', 'cache', "
                       "'full', 'error', '', NULL, NULL, sync_started_at + to_seconds(i), "
                       "sync_completed_at + to_seconds(i), 0, true FROM memory.audit.sync_events, range(1, 1101) r(i)",
                       none, false);
    o.cache->pruneAuditLog(o.config);
    REQUIRE(o.one("SELECT CAST(count(*) AS VARCHAR) AS v FROM memory.audit.sync_events WHERE status = 'error'") ==
            std::to_string(CacheManager::kAuditRowsKept));
    REQUIRE(o.one("SELECT event_id AS v FROM memory.audit.sync_events WHERE status = 'success'") == id);
}

TEST_CASE("The first event creates the audit table", "[cache_native][audit]") {
    TempTestConfig temp(nativeConfig(), "native_audit_first");
    writeCached(temp, "orders");
    Opened o(temp);
    o.cache->recordSyncEvent(o.config, o.endpoint("/orders"), "full", "success");
    REQUIRE(o.one("SELECT status AS v FROM memory.audit.sync_events") == "success");
}

TEST_CASE("Snapshot jobs do nothing on a native cache", "[cache_native]") {
    TempTestConfig temp(nativeConfig(), "native_jobs");
    writeCached(temp, "orders");
    Opened o(temp);
    o.refresh("/orders");
    auto endpoint = o.endpoint("/orders");
    endpoint.cache.retention.keep_last_snapshots = 1;
    REQUIRE(o.cache->performGarbageCollection(o.config, endpoint, {}).status == "not_applicable");
    REQUIRE(o.cache->performCompaction(o.config).status == "skipped");
    REQUIRE_FALSE(o.cache->compactionDue(o.config, std::chrono::system_clock::now()));
    REQUIRE(o.one("SELECT CAST(count(*) AS VARCHAR) AS v FROM memory.audit.sync_events") == "1");
}

TEST_CASE("The database file does not gain a copy with every rebuild", "[cache_native][file_size]") {
    TempTestConfig temp(nativeConfig("duckdb:\n  db_path: ./grow.db\n"), "native_growth");
    writeCached(temp, "orders");
    // About 2.5 MB a time, of which DuckDB's write-ahead log sees a few KB.
    temp.writeSqlTemplate("orders_cache.sql",
                          "CREATE OR REPLACE TABLE {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS "
                          "SELECT i AS id, hash(i) AS h FROM range(250000) t(i)");
    const StartedFrom dir(temp.dirPath());
    Opened o(temp);
    o.refresh("/orders");
    const auto one_copy = std::filesystem::file_size("grow.db");
    REQUIRE(one_copy > 1'000'000);
    for (int i = 0; i < 40; ++i) {
        o.refresh("/orders");
    }
    INFO("one copy " << one_copy << ", after 41 " << std::filesystem::file_size("grow.db"));
    REQUIRE(std::filesystem::file_size("grow.db") < 16 * 1024 * 1024 + 4 * one_copy);
    REQUIRE(o.one("SELECT CAST(count(*) AS VARCHAR) AS v FROM grow.cache.orders") == "250000");
}

TEST_CASE("Only tables flAPI built are dropped from its database", "[cache_native][drop_table]") {
    TempTestConfig temp(nativeConfig(), "native_drop");
    writeCached(temp, "orders");
    Opened o(temp);
    std::map<std::string, std::string> none;
    o.db->executeQuery("CREATE TABLE memory.main.customers AS SELECT 1 AS id", none, false);
    o.refresh("/orders");
    const auto drop = [&](const std::string& schema, const std::string& table) {
        return o.cache->dropObsoleteCacheTable(o.config, schema, table).status;
    };
    REQUIRE(drop("main", "customers") == "not_a_cache_table");
    REQUIRE(drop("main", "nothing") == "not_found");
    REQUIRE(drop("cache", "orders") == "dropped");
    // Re-created by somebody else since.
    o.db->executeQuery("CREATE TABLE memory.cache.orders AS SELECT 1 AS id", none, false);
    REQUIRE(drop("cache", "orders") == "not_a_cache_table");
    // A dropped table is not a refresh.
    REQUIRE(o.cache->getRefreshStats().size() == 1);
    REQUIRE(o.cache->getRefreshStats()[0].last_sync_type == "full");
}

TEST_CASE("Native caches are refreshed on schedule", "[cache_native][scheduler]") {
    TempTestConfig on(nativeConfig(), "native_sched");
    REQUIRE(HeartbeatWorker::ShouldRunCacheMaintenance(on.createConfigManager()->getGlobalCacheConfig()));
    TempTestConfig off(nativeConfig("cache:\n  scheduler:\n    enabled: false\n"), "native_sched_off");
    REQUIRE_FALSE(HeartbeatWorker::ShouldRunCacheMaintenance(off.createConfigManager()->getGlobalCacheConfig()));
}

TEST_CASE("flapi_cache.db is chosen for native caches and nothing else", "[cache_native][default_file]") {
    const auto chosen = [](const std::string& extra, bool cached) {
        TempTestConfig temp(nativeConfig(extra), "native_default");
        if (cached) {
            writeCached(temp, "orders");
        }
        const auto cm = temp.createConfigManager();
        ChooseNativeCacheDatabase(*cm);
        return cm->getDuckDBPath();
    };
    REQUIRE(chosen("", true) == (std::filesystem::current_path() / "flapi_cache.db").string());
    REQUIRE(chosen("", false) == ":memory:");
    REQUIRE(chosen("duckdb:\n  db_path: ':memory:'\n", true) == ":memory:");
    REQUIRE(chosen("duckdb:\n  db_path: ./own.db\n", true) == "./own.db");
    REQUIRE(chosen("cache:\n  backend: ducklake\n  ducklake:\n    metadata-path: ./m\n    data-path: ./d\n", true) ==
            ":memory:");
}

TEST_CASE("A bundle never carries the default cache database", "[cache_native][pack]") {
    REQUIRE(MatchesPackExclude("flapi_cache.db", DefaultPackExcludes()));
    REQUIRE(MatchesPackExclude("flapi_cache.db.wal", DefaultPackExcludes()));
    REQUIRE(MatchesPackExclude("flapi_cache.db.tmp/duckdb_temp_storage.tmp", DefaultPackExcludes()));
    REQUIRE_FALSE(MatchesPackExclude("data/shop.db", DefaultPackExcludes()));
}
