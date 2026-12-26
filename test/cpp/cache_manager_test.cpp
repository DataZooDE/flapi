#include <catch2/catch_test_macros.hpp>

#include <algorithm>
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
#include <atomic>
#include <future>
// crow must be parsed with its real access specifiers: including it under the
// hack below changes crow::response's layout in this TU only, so a default-
// constructed response disagrees with the one request_handler.cpp sees.
#include <crow.h>
#define private public
#include "../../src/include/cache_manager.hpp"
#include "../../src/include/query_executor.hpp"
#include "../../src/include/database_manager_cache_adapter.hpp"
#undef private
#include "test_utils.hpp"

using namespace flapi;
using namespace flapi::test;

const char* kDuckLakeConfig = R"(
project-name: audit-test
project-description: Audit timing test
http-port: 8080
template:
  path: ./sqls
cache:
  backend: ducklake
  ducklake:
    alias: cache
    metadata-path: ./cache.ducklake
    data-path: ./cache_data
connections:
  test:
    properties:
      path: ./data.parquet
)";

TEST_CASE("CacheManager determineCacheMode respects cursor and primary keys", "[cache_manager]") {
    CacheConfig config;
    config.enabled = true;
    config.table = "customers";

    REQUIRE(CacheManager::determineCacheMode(config) == "full");

    config.cursor = CacheConfig::CursorConfig{"updated_at", "timestamp"};
    REQUIRE(CacheManager::determineCacheMode(config) == "append");

    config.primary_keys = {"id"};
    REQUIRE(CacheManager::determineCacheMode(config) == "merge");
}

TEST_CASE("CacheManager joinStrings produces comma separated values", "[cache_manager]") {
    std::vector<std::string> values = {"alpha", "beta", "gamma"};
    REQUIRE(CacheManager::joinStrings(values, ",") == "alpha,beta,gamma");
    values.clear();
    REQUIRE(CacheManager::joinStrings(values, ",").empty());
}

TEST_CASE("CacheManager addQueryCacheParamsIfNecessary toggles based on cache enablement", "[cache_manager]") {
    TempTestConfig temp(kDuckLakeConfig, "cache_manager_params");
    auto config_manager = temp.createConfigManager();

    // Use explicit type to avoid ambiguous constructor call
    CacheManager cache_manager(std::shared_ptr<ICacheDatabaseAdapter>(nullptr));
    EndpointConfig endpoint;
    endpoint.cache.enabled = false;
    endpoint.cache.table = "customers_cache";
    endpoint.cache.schema = "analytics";

    SECTION("Disabled cache does not add parameters") {
        std::map<std::string, std::string> params;
        cache_manager.addQueryCacheParamsIfNecessary(config_manager, endpoint, params);
        REQUIRE(params.empty());
    }

    SECTION("Enabled cache fills catalog, schema, and table") {
        endpoint.cache.enabled = true;
        std::map<std::string, std::string> params;
        cache_manager.addQueryCacheParamsIfNecessary(config_manager, endpoint, params);
        REQUIRE(params.at("cacheTable") == "customers_cache");
        REQUIRE(params.at("cacheSchema") == "analytics");
        REQUIRE(params.at("cacheCatalog") == config_manager->getDuckLakeConfig().alias);
    }
}

TEST_CASE("TimeInterval::parseInterval handles supported suffixes", "[cache_manager][time_interval]") {
    auto seconds = TimeInterval::parseInterval("15s");
    REQUIRE(seconds.has_value());
    REQUIRE(seconds.value() == std::chrono::seconds(15));

    auto minutes = TimeInterval::parseInterval("2m");
    REQUIRE(minutes.value() == std::chrono::seconds(120));

    auto hours = TimeInterval::parseInterval("3h");
    REQUIRE(hours.value() == std::chrono::seconds(3 * 3600));

    auto days = TimeInterval::parseInterval("1d");
    REQUIRE(days.value() == std::chrono::seconds(86400));

    auto invalid = TimeInterval::parseInterval("bad");
    REQUIRE_FALSE(invalid.has_value());
}

// Simple recording adapter for testing CacheManager without hitting real DuckDB
class RecordingCacheAdapter : public ICacheDatabaseAdapter {
public:
    // Recorded calls
    std::vector<std::string> rendered_templates;
    std::vector<std::string> executed_queries;
    std::vector<std::map<std::string, std::string>> executed_params;

    // Control behavior
    std::string template_to_return = "SELECT 1";
    bool throw_on_execute = false;
    bool throw_on_snapshot_query = false;
    std::string exception_message = "Test exception";

    std::string renderCacheTemplate(const EndpointConfig& endpoint,
                                    const CacheConfig& cacheConfig,
                                    std::map<std::string, std::string>& params) override {
        // Record the params that were passed
        executed_params.push_back(params);
        rendered_templates.push_back(template_to_return);
        return template_to_return;
    }

    void executeDuckLakeQuery(const std::string& query,
                              const std::map<std::string, std::string>& params) override {
        executed_queries.push_back(query);
        if (throw_on_execute) {
            throw std::runtime_error(exception_message);
        }
    }

    /// What the populate statement reports as written rows (nullopt: DuckDB
    /// returned no `Count`, e.g. a DDL-only template).
    std::optional<int64_t> rows_to_report;

    std::optional<int64_t> executeDuckLakeQueryCountingRows(
        const std::string& query, const std::map<std::string, std::string>& params) override {
        executeDuckLakeQuery(query, params);
        // The populate statement commits a snapshot: what the catalog reports
        // from here on, when the test sets it.
        if (snapshot_ids_after_populate) {
            snapshot_ids = *snapshot_ids_after_populate;
        }
        return rows_to_report;
    }

    /// The snapshot list once the populate statement ran (nullopt: unchanged).
    std::optional<std::vector<std::int64_t>> snapshot_ids_after_populate;

    // Snapshot ids the next ducklake_snapshots() query should report, newest
    // first. Empty means "no snapshots", which is the common state early in a
    // cache's life.
    std::vector<std::int64_t> snapshot_ids;

    /// Snapshot ids that also touched ANOTHER table. The real query selects
    /// this as an `exclusive` column, and a snapshot that is not exclusive is
    /// retained however the policy is configured - expiring it would discard
    /// the other table's data too. The mock has to model that column or every
    /// row reads as shared and the retention tests pass on an empty expiry.
    std::vector<std::int64_t> shared_snapshot_ids;

    /// Snapshot ids that are NEWER than max_snapshot_age, i.e. not eligible
    /// on age. The real query selects this as an `aged` column; without it
    /// every row reads as aged and the combined-policy tests cannot
    /// distinguish the two keys.
    std::vector<std::int64_t> not_aged_snapshot_ids;

    /// Make the live-table listing fail, as a transient catalog or
    /// introspection error would.
    bool fail_table_listing = false;

    /// Omit the `aged` column, as a DuckLake version that does not produce it
    /// would. "Absent" must not read as "old enough".
    bool omit_aged_column = false;

    /// Return a live-table row the code cannot read, as a DuckLake version
    /// with different column names would. A partial listing must not read as
    /// a complete one.
    bool malformed_table_row = false;

    QueryResult executeDuckLakeQueryWithResult(const std::string& query) override {
        executed_queries.push_back(query);
        if (throw_on_snapshot_query) {
            throw std::runtime_error(exception_message);
        }
        QueryResult result;
        std::vector<crow::json::wvalue> rows;
        // The two listings answer DIFFERENT shapes. Returning a table_id for
        // duckdb_tables() made the name listing malformed, which the stricter
        // fail-closed check correctly refuses - a faithful mock is the point.
        if (query.find("duckdb_tables()") != std::string::npos) {
            if (fail_table_listing) {
                throw std::runtime_error("catalog unavailable");
            }
            QueryResult names;
            std::vector<crow::json::wvalue> name_rows;
            crow::json::wvalue name_row;
            if (malformed_table_row) {
                name_row["unexpected_column"] = std::string("main");
            } else {
                name_row["schema_name"] = std::string("main");
                name_row["table_name"] = std::string("test_cache");
            }
            name_rows.push_back(std::move(name_row));
            names.data = crow::json::wvalue(std::move(name_rows));
            return names;
        }
        // The metadata catalog's table history (every id schema.table has had)
        // answers the same shape as ducklake_table_info.
        if (query.find("ducklake_table_info") != std::string::npos ||
            query.find(".ducklake_table t") != std::string::npos) {
            if (fail_table_listing) {
                throw std::runtime_error("catalog unavailable");
            }
            crow::json::wvalue row;
            row["table_id"] = std::string("1");
            rows.push_back(std::move(row));
        } else if (query.find("ducklake_snapshots") != std::string::npos) {
            for (const auto id : snapshot_ids) {
                crow::json::wvalue row;
                row["snapshot_id"] = static_cast<double>(id);
                row["snapshot_time"] = "2026-01-01 00:00:00";
                row["exclusive"] = std::find(shared_snapshot_ids.begin(),
                                             shared_snapshot_ids.end(), id)
                                   == shared_snapshot_ids.end();
                if (!omit_aged_column) {
                    row["aged"] = std::find(not_aged_snapshot_ids.begin(),
                                            not_aged_snapshot_ids.end(), id)
                                  == not_aged_snapshot_ids.end();
                }
                rows.push_back(std::move(row));
            }
        }
        result.data = crow::json::wvalue(std::move(rows));
        return result;
    }
};

TEST_CASE("CacheManager refreshDuckLakeCache builds correct params", "[cache_manager]") {
    TempTestConfig temp(kDuckLakeConfig, "cache_refresh_params");
    auto config_manager = temp.createConfigManager();

    auto adapter = std::make_shared<RecordingCacheAdapter>();
    CacheManager cache_manager(adapter);

    EndpointConfig endpoint;
    endpoint.urlPath = "/test";
    endpoint.cache.enabled = true;
    endpoint.cache.table = "test_cache";
    endpoint.cache.schema = "analytics";

    SECTION("Basic params include catalog, schema, table") {
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        REQUIRE(adapter->executed_params.size() >= 1);
        auto& captured_params = adapter->executed_params[0];

        REQUIRE(captured_params.count("cacheCatalog") == 1);
        REQUIRE(captured_params.count("cacheSchema") == 1);
        REQUIRE(captured_params.at("cacheSchema") == "analytics");
        REQUIRE(captured_params.count("cacheTable") == 1);
        REQUIRE(captured_params.at("cacheTable") == "test_cache");
        REQUIRE(captured_params.count("cacheMode") == 1);
        REQUIRE(captured_params.at("cacheMode") == "full");
    }

    SECTION("Schedule param included when configured") {
        endpoint.cache.schedule = "6h";
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        auto& captured_params = adapter->executed_params[0];
        REQUIRE(captured_params.count("cacheSchedule") == 1);
        REQUIRE(captured_params.at("cacheSchedule") == "6h");
    }

    SECTION("Cursor params included when configured") {
        endpoint.cache.cursor = CacheConfig::CursorConfig{"updated_at", "timestamp"};
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        auto& captured_params = adapter->executed_params[0];
        REQUIRE(captured_params.count("cursorColumn") == 1);
        REQUIRE(captured_params.at("cursorColumn") == "updated_at");
        REQUIRE(captured_params.count("cursorType") == 1);
        REQUIRE(captured_params.at("cursorType") == "timestamp");
        REQUIRE(captured_params.at("cacheMode") == "append");
    }

    SECTION("Primary keys param included when configured") {
        endpoint.cache.cursor = CacheConfig::CursorConfig{"updated_at", "timestamp"};
        endpoint.cache.primary_keys = {"id", "tenant_id"};
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        auto& captured_params = adapter->executed_params[0];
        REQUIRE(captured_params.count("primaryKeys") == 1);
        REQUIRE(captured_params.at("primaryKeys") == "id,tenant_id");
        REQUIRE(captured_params.at("cacheMode") == "merge");
    }
}

TEST_CASE("CacheManager refreshDuckLakeCache snapshot fallback", "[cache_manager]") {
    TempTestConfig temp(kDuckLakeConfig, "cache_snapshot_fallback");
    auto config_manager = temp.createConfigManager();

    auto adapter = std::make_shared<RecordingCacheAdapter>();
    adapter->throw_on_snapshot_query = true;  // Simulate snapshot query failure

    CacheManager cache_manager(adapter);

    EndpointConfig endpoint;
    endpoint.urlPath = "/test";
    endpoint.cache.enabled = true;
    endpoint.cache.table = "test_cache";
    endpoint.cache.schema = "main";

    SECTION("Fallback snapshot info when query fails") {
        std::map<std::string, std::string> params;
        // Should not throw - fallback behavior kicks in
        REQUIRE_NOTHROW(cache_manager.refreshDuckLakeCache(config_manager, endpoint, params));

        // The refresh should still proceed with fallback snapshot info
        REQUIRE(adapter->rendered_templates.size() >= 1);
    }
}

TEST_CASE("CacheManager refreshDuckLakeCache retention SQL generation", "[cache_manager]") {
    TempTestConfig temp(kDuckLakeConfig, "cache_retention");
    auto config_manager = temp.createConfigManager();

    auto adapter = std::make_shared<RecordingCacheAdapter>();
    CacheManager cache_manager(adapter);

    EndpointConfig endpoint;
    endpoint.urlPath = "/test";
    endpoint.cache.enabled = true;
    endpoint.cache.table = "test_cache";
    endpoint.cache.schema = "main";

    SECTION("keep_last_snapshots expires the snapshots beyond the newest N") {
        // This section previously asserted only that the SQL contained "5",
        // which the old implementation satisfied by emitting
        //   versions => ARRAY[0:5]
        // That is not DuckDB syntax - `SELECT ARRAY[0:10]` is a parser error -
        // so the CALL failed every time and the failure was swallowed at
        // WARNING level. The test passed while count-based retention had never
        // once run. It is rewritten here rather than kept, because what it
        // pinned was the defect.
        endpoint.cache.retention.keep_last_snapshots = 2;
        adapter->snapshot_ids = {50, 40, 30, 20, 10};   // newest first
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        std::string expire;
        for (const auto& query : adapter->executed_queries) {
            if (query.find("ducklake_expire_snapshots") != std::string::npos) {
                if (expire.empty()) {   // the cache table's expiry; the audit table's follows
                    expire = query;
                }
            }
        }
        REQUIRE_FALSE(expire.empty());
        REQUIRE(expire.find("versions") != std::string::npos);
        // The two newest are KEPT; everything older is named explicitly.
        REQUIRE(expire.find("50") == std::string::npos);
        REQUIRE(expire.find("40") == std::string::npos);
        REQUIRE(expire.find("30") != std::string::npos);
        REQUIRE(expire.find("20") != std::string::npos);
        REQUIRE(expire.find("10") != std::string::npos);
        // And the list syntax is one DuckDB actually parses.
        REQUIRE(expire.find("ARRAY[0:") == std::string::npos);
    }

    SECTION("keep_last_snapshots expires nothing when there is nothing to expire") {
        // Fewer snapshots than the retention count is the normal early state.
        // Emitting a CALL with an empty version list would be an error.
        endpoint.cache.retention.keep_last_snapshots = 5;
        adapter->snapshot_ids = {20, 10};
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        for (const auto& query : adapter->executed_queries) {
            REQUIRE(query.find("ducklake_expire_snapshots") == std::string::npos);
        }
    }

    SECTION("max_snapshot_age expires explicit per-table versions, never older_than") {
        // This section used to REQUIRE an `older_than =>` call - it pinned the
        // bug. ducklake_expire_snapshots(cat, older_than => ...) has no
        // per-table form: it acts on the whole CATALOG, and every cached
        // endpoint shares one. So a single endpoint configuring
        // `max-snapshot-age` destroyed every other endpoint's history and its
        // incremental watermark, exactly as the count-based branch beside it
        // did before that branch was fixed.
        //
        // The age cutoff is now a predicate on the per-table candidate query,
        // and the expiry itself names explicit snapshot ids.
        endpoint.cache.retention.max_snapshot_age = "7 days";
        adapter->snapshot_ids = {30, 20, 10};
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        bool found_expire = false;
        for (const auto& query : adapter->executed_queries) {
            if (query.find("ducklake_expire_snapshots") != std::string::npos) {
                found_expire = true;
                INFO("expire call: " << query);
                REQUIRE(query.find("versions") != std::string::npos);
                REQUIRE(query.find("older_than") == std::string::npos);
            }
        }
        REQUIRE(found_expire);

        // ...and the configured age must still reach the candidate query,
        // or the policy would silently expire everything.
        bool age_applied = false;
        for (const auto& query : adapter->executed_queries) {
            if (query.find("ducklake_snapshots") != std::string::npos &&
                query.find("7 days") != std::string::npos) {
                age_applied = true;
            }
        }
        REQUIRE(age_applied);
    }

    SECTION("snapshots shared with another table are never expired") {
        // The conservative half of the per-table fix: a snapshot can carry
        // changes for several tables, and ducklake_expire_snapshots discards
        // all of them. Sharing therefore wins over the policy - this endpoint
        // keeps more history than asked rather than deleting another
        // endpoint's data.
        endpoint.cache.retention.keep_last_snapshots = 1;
        adapter->snapshot_ids = {30, 20, 10};
        adapter->shared_snapshot_ids = {20, 10};   // everything beyond the newest
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        for (const auto& query : adapter->executed_queries) {
            REQUIRE(query.find("ducklake_expire_snapshots") == std::string::npos);
        }
    }

    SECTION("...but an unshared snapshot beside a shared one still is") {
        // Otherwise the guard above would read as "retention never fires".
        endpoint.cache.retention.keep_last_snapshots = 1;
        adapter->snapshot_ids = {30, 20, 10};
        adapter->shared_snapshot_ids = {20};
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        std::string expire;
        for (const auto& query : adapter->executed_queries) {
            if (query.find("ducklake_expire_snapshots") != std::string::npos) {
                if (expire.empty()) {   // the cache table's expiry; the audit table's follows
                    expire = query;
                }
            }
        }
        REQUIRE_FALSE(expire.empty());
        INFO("expire call: " << expire);
        REQUIRE(expire.find("10") != std::string::npos);   // unshared, expired
        REQUIRE(expire.find("20") == std::string::npos);   // shared, retained
        REQUIRE(expire.find("30") == std::string::npos);   // newest, kept
    }

    SECTION("keep_last ranks over the whole history, not the aged subset") {
        // `keep-last-snapshots: 2` with `max-snapshot-age` - the pair the
        // examples ship - used to keep "the newest 2 OF THE ALREADY-AGED set"
        // plus everything newer, i.e. N more snapshots than either key asks
        // for. The age predicate is now selected per row rather than filtered
        // on, so the count ranks over the table's whole history.
        //
        // 50 and 40 are recent (not aged out); 30, 20, 10 are old.
        endpoint.cache.retention.keep_last_snapshots = 2;
        endpoint.cache.retention.max_snapshot_age = "7 days";
        adapter->snapshot_ids = {50, 40, 30, 20, 10};
        adapter->not_aged_snapshot_ids = {50, 40};
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        std::string expire;
        for (const auto& query : adapter->executed_queries) {
            if (query.find("ducklake_expire_snapshots") != std::string::npos) {
                if (expire.empty()) {   // the cache table's expiry; the audit table's follows
                    expire = query;
                }
            }
        }
        REQUIRE_FALSE(expire.empty());
        INFO("expire call: " << expire);
        // The newest two are kept by the count...
        REQUIRE(expire.find("50") == std::string::npos);
        REQUIRE(expire.find("40") == std::string::npos);
        // ...and the rest are old enough to go.
        REQUIRE(expire.find("30") != std::string::npos);
        REQUIRE(expire.find("20") != std::string::npos);
        REQUIRE(expire.find("10") != std::string::npos);
    }

    SECTION("a snapshot newer than max_snapshot_age is kept even beyond keep_last") {
        // Both conditions must hold, so the age policy protects a recent
        // snapshot that the count alone would have expired.
        endpoint.cache.retention.keep_last_snapshots = 1;
        endpoint.cache.retention.max_snapshot_age = "7 days";
        adapter->snapshot_ids = {50, 40, 30};
        adapter->not_aged_snapshot_ids = {50, 40};
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        std::string expire;
        for (const auto& query : adapter->executed_queries) {
            if (query.find("ducklake_expire_snapshots") != std::string::npos) {
                if (expire.empty()) {   // the cache table's expiry; the audit table's follows
                    expire = query;
                }
            }
        }
        REQUIRE_FALSE(expire.empty());
        INFO("expire call: " << expire);
        REQUIRE(expire.find("40") == std::string::npos);   // recent: kept
        REQUIRE(expire.find("30") != std::string::npos);   // old and past the count
    }

    SECTION("keep_last of zero does not disable an accompanying age policy") {
        // `keep-last-snapshots: 0` used to return early, silently turning off
        // a configured max-snapshot-age alongside it.
        endpoint.cache.retention.keep_last_snapshots = 0;
        endpoint.cache.retention.max_snapshot_age = "7 days";
        adapter->snapshot_ids = {30, 20, 10};
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        bool expired = false;
        for (const auto& query : adapter->executed_queries) {
            if (query.find("ducklake_expire_snapshots") != std::string::npos) {
                expired = true;
            }
        }
        REQUIRE(expired);
    }

    SECTION("the newest snapshot is never expired, even with age alone") {
        // fetchSnapshotInfo reads the incremental watermark from the newest
        // surviving snapshot, so expiring it loses the watermark.
        endpoint.cache.retention.max_snapshot_age = "7 days";
        adapter->snapshot_ids = {30, 20, 10};
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        for (const auto& query : adapter->executed_queries) {
            if (query.find("ducklake_expire_snapshots") != std::string::npos) {
                INFO("expire call: " << query);
                REQUIRE(query.find("30") == std::string::npos);
            }
        }
    }

    SECTION("retention expires nothing when the catalog cannot be listed") {
        // The exclusivity filter needs to know what ELSE is live before it can
        // prove a snapshot is unshared. When that listing fails, an empty
        // result used to read as "no other table exists", so every candidate
        // was classed exclusive and named in the expire call - a transient
        // introspection error could delete another endpoint's history.
        //
        // Expiry is destructive: it fails closed.
        endpoint.cache.retention.keep_last_snapshots = 1;
        adapter->snapshot_ids = {30, 20, 10};
        adapter->fail_table_listing = true;
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        for (const auto& query : adapter->executed_queries) {
            INFO("query: " << query);
            REQUIRE(query.find("ducklake_expire_snapshots") == std::string::npos);
        }
    }

    SECTION("retention expires nothing when the age column is missing") {
        // Absent is not "old enough". The check read
        // `!row.has("aged") || ...`, so a result without the column made every
        // snapshot eligible - the same fail-open shape as the live-table
        // listing, one loop away, on the same destructive path.
        endpoint.cache.retention.keep_last_snapshots = 1;
        adapter->snapshot_ids = {30, 20, 10};
        adapter->omit_aged_column = true;
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        for (const auto& query : adapter->executed_queries) {
            INFO("query: " << query);
            REQUIRE(query.find("ducklake_expire_snapshots") == std::string::npos);
        }
    }

    SECTION("retention expires nothing when a live-table row cannot be read") {
        // Skipping an unreadable row and reporting success is the same
        // fail-open one level down: a foreign table missing from the listing
        // makes its shared snapshot look exclusive.
        endpoint.cache.retention.keep_last_snapshots = 1;
        adapter->snapshot_ids = {30, 20, 10};
        adapter->malformed_table_row = true;
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        for (const auto& query : adapter->executed_queries) {
            INFO("query: " << query);
            REQUIRE(query.find("ducklake_expire_snapshots") == std::string::npos);
        }
    }

    SECTION("No retention config means no expire call") {
        // No retention configured
        std::map<std::string, std::string> params;
        cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

        // Should not have any expire snapshots calls
        for (const auto& query : adapter->executed_queries) {
            REQUIRE(query.find("ducklake_expire_snapshots") == std::string::npos);
        }
    }
}

TEST_CASE("CacheManager recordSyncEvent does not throw", "[cache_manager]") {
    TempTestConfig temp(kDuckLakeConfig, "cache_sync_event");
    auto config_manager = temp.createConfigManager();

    auto adapter = std::make_shared<RecordingCacheAdapter>();
    CacheManager cache_manager(adapter);

    EndpointConfig endpoint;
    endpoint.urlPath = "/test";
    endpoint.cache.enabled = true;
    endpoint.cache.table = "test_cache";
    endpoint.cache.schema = "main";

    SECTION("recordSyncEvent on success does not throw") {
        REQUIRE_NOTHROW(cache_manager.recordSyncEvent(
            config_manager, endpoint, "full", "success", "Cache refreshed"));
    }

    SECTION("recordSyncEvent on error does not throw") {
        REQUIRE_NOTHROW(cache_manager.recordSyncEvent(
            config_manager, endpoint, "full", "error", "Something went wrong"));
    }

    SECTION("recordSyncEvent with adapter failure does not throw") {
        adapter->throw_on_execute = true;
        REQUIRE_NOTHROW(cache_manager.recordSyncEvent(
            config_manager, endpoint, "full", "success", "Test message"));
    }
}

TEST_CASE("CacheManager readiness transitions are tracked by table", "[cache_manager][readiness]") {
    TempTestConfig temp("cache_readiness");
    temp.writeEndpoint("cached.yaml", R"(
url-path: /cached
method: GET
template-source: cached.sql
connection: [test]
cache:
  enabled: true
  table: cached_table
)");
    temp.writeSqlTemplate("cached.sql", "SELECT 1");
    auto config_manager = temp.createConfigManager();
    const auto endpoint = config_manager->getEndpoints()->front();

    CacheManager cache_manager(std::shared_ptr<ICacheDatabaseAdapter>(nullptr));
    cache_manager.initializeReadiness(config_manager);

    auto starting = cache_manager.getEndpointReadiness(config_manager, endpoint);
    REQUIRE(starting.state == CacheManager::ReadinessState::Starting);

    cache_manager.markCacheReady(config_manager, endpoint);
    auto ready = cache_manager.getEndpointReadiness(config_manager, endpoint);
    REQUIRE(ready.state == CacheManager::ReadinessState::Ready);

    // A refresh that fails over a cache that was already built keeps it serving (#193):
    // the last snapshot is still correct, just stale.
    cache_manager.markCacheFailed(config_manager, endpoint, "boom");
    auto stale = cache_manager.getEndpointReadiness(config_manager, endpoint);
    REQUIRE(stale.state == CacheManager::ReadinessState::Ready);
    REQUIRE(stale.stale);
    REQUIRE(stale.error == "boom");

    // A successful refresh clears it.
    cache_manager.markCacheReady(config_manager, endpoint);
    REQUIRE_FALSE(cache_manager.getEndpointReadiness(config_manager, endpoint).stale);

    // A cache that never built is Failed.
    cache_manager.markCacheStarting(config_manager, endpoint);
    cache_manager.markCacheFailed(config_manager, endpoint, "boom");
    auto failed = cache_manager.getEndpointReadiness(config_manager, endpoint);
    REQUIRE(failed.state == CacheManager::ReadinessState::Failed);
    REQUIRE(failed.error == "boom");

    EndpointConfig uncached;
    auto unknown = cache_manager.getEndpointReadiness(config_manager, uncached);
    REQUIRE(unknown.state == CacheManager::ReadinessState::Ready);
}

class SelectiveThrowCacheAdapter : public RecordingCacheAdapter {
public:
    std::vector<std::string> refreshed_tables;

    std::string renderCacheTemplate(const EndpointConfig& endpoint,
                                    const CacheConfig& cacheConfig,
                                    std::map<std::string, std::string>& params) override {
        refreshed_tables.push_back(cacheConfig.table);
        if (cacheConfig.table == "first_cache") {
            throw std::runtime_error("first failed");
        }
        return RecordingCacheAdapter::renderCacheTemplate(endpoint, cacheConfig, params);
    }
};

TEST_CASE("CacheManager warmUpCaches records failures and continues", "[cache_manager][warmup]") {
    TempTestConfig temp("cache_warmup_failure");
    temp.writeEndpoint("first.yaml", R"(
url-path: /first
method: GET
template-source: first.sql
connection: [test]
cache:
  enabled: true
  table: first_cache
)");
    temp.writeSqlTemplate("first.sql", "SELECT 1");
    temp.writeEndpoint("second.yaml", R"(
url-path: /second
method: GET
template-source: second.sql
connection: [test]
cache:
  enabled: true
  table: second_cache
)");
    temp.writeSqlTemplate("second.sql", "SELECT 2");
    auto config_manager = temp.createConfigManager();
    auto adapter = std::make_shared<SelectiveThrowCacheAdapter>();
    CacheManager cache_manager(adapter);

    REQUIRE_NOTHROW(cache_manager.warmUpCaches(config_manager));

    bool saw_failed = false;
    bool saw_ready = false;
    for (const auto& endpoint : *config_manager->getEndpoints()) {
        auto readiness = cache_manager.getEndpointReadiness(config_manager, endpoint);
        if (endpoint.cache.table == "first_cache") {
            saw_failed = true;
            REQUIRE(readiness.state == CacheManager::ReadinessState::Failed);
            REQUIRE(readiness.error == "first failed");
        }
        if (endpoint.cache.table == "second_cache") {
            saw_ready = true;
            REQUIRE(readiness.state == CacheManager::ReadinessState::Ready);
        }
    }
    REQUIRE(saw_failed);
    REQUIRE(saw_ready);
    REQUIRE(adapter->refreshed_tables.size() == 2);
}

class SlowCountingCacheAdapter : public RecordingCacheAdapter {
public:
    std::atomic<int> refresh_count{0};
    std::mutex mutex;

    // RecordingCacheAdapter push_backs into shared vectors, so EVERY override
    // that reaches the base must hold the lock. renderCacheTemplate did not, and
    // the second half of this test refreshes two DIFFERENT tables concurrently -
    // so both threads rendered at once, raced on the same vectors, and corrupted
    // the heap. It surfaced as an intermittent SIGABRT (~7% of runs locally),
    // and the thread lambdas do not catch, so the abort took the process with it.
    std::string renderCacheTemplate(const EndpointConfig& endpoint,
                                    const CacheConfig& cacheConfig,
                                    std::map<std::string, std::string>& params) override {
        std::lock_guard<std::mutex> lock(mutex);
        return RecordingCacheAdapter::renderCacheTemplate(endpoint, cacheConfig, params);
    }

    void executeDuckLakeQuery(const std::string& query,
                              const std::map<std::string, std::string>& params) override {
        // The refresh's own writes to the audit log are not refreshes.
        if (query.find("audit") == std::string::npos) {
            ++refresh_count;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        std::lock_guard<std::mutex> lock(mutex);
        RecordingCacheAdapter::executeDuckLakeQuery(query, params);
    }

    QueryResult executeDuckLakeQueryWithResult(const std::string& query) override {
        std::lock_guard<std::mutex> lock(mutex);
        return RecordingCacheAdapter::executeDuckLakeQueryWithResult(query);
    }
};

TEST_CASE("CacheManager suppresses duplicate in-flight refreshes per table", "[cache_manager][inflight]") {
    TempTestConfig temp(kDuckLakeConfig, "cache_inflight");
    auto config_manager = temp.createConfigManager();
    auto adapter = std::make_shared<SlowCountingCacheAdapter>();
    CacheManager cache_manager(adapter);

    EndpointConfig one;
    one.urlPath = "/one";
    one.cache.enabled = true;
    one.cache.table = "same_cache";
    one.cache.schema = "main";
    std::map<std::string, std::string> params1;
    std::map<std::string, std::string> params2;

    // refreshCache rethrows, and an exception escaping a std::thread lambda is
    // std::terminate - an abort with no diagnostic instead of a readable failure.
    // Capture it so a future regression says what went wrong.
    std::mutex err_mutex;
    std::vector<std::string> errors;
    auto run = [&](const EndpointConfig& ep, std::map<std::string, std::string>& p) {
        try {
            cache_manager.refreshCache(config_manager, ep, p);
        } catch (const std::exception& ex) {
            std::lock_guard<std::mutex> lock(err_mutex);
            errors.emplace_back(ex.what());
        }
    };

    std::thread first([&]() { run(one, params1); });
    std::thread second([&]() { run(one, params2); });
    first.join();
    second.join();

    REQUIRE(errors.empty());
    REQUIRE(adapter->refresh_count.load() == 1);

    EndpointConfig two = one;
    two.cache.table = "other_cache";
    std::map<std::string, std::string> params3;
    std::map<std::string, std::string> params4;
    std::thread third([&]() { run(one, params3); });
    std::thread fourth([&]() { run(two, params4); });
    third.join();
    fourth.join();

    REQUIRE(errors.empty());
    REQUIRE(adapter->refresh_count.load() == 3);
}

class LatchingThrowCacheAdapter : public RecordingCacheAdapter {
public:
    std::promise<void> entered;
    std::shared_future<void> release;
    std::atomic<int> refresh_count{0};
    std::atomic<bool> signaled{false};

    explicit LatchingThrowCacheAdapter(std::shared_future<void> release_signal)
        : release(std::move(release_signal)) {
    }

    void executeDuckLakeQuery(const std::string& query,
                              const std::map<std::string, std::string>& params) override {
        (void)query;
        (void)params;
        ++refresh_count;
        bool expected = false;
        if (signaled.compare_exchange_strong(expected, true)) {
            entered.set_value();
            release.wait();
        }
        throw std::runtime_error("heartbeat refresh failed");
    }
};

TEST_CASE("CacheManager marks failed when duplicate warmup loses heartbeat race", "[cache_manager][warmup][inflight]") {
    TempTestConfig temp("cache_warmup_heartbeat_race");
    temp.writeEndpoint("cached.yaml", R"(
url-path: /cached
method: GET
template-source: cached.sql
connection: [test]
cache:
  enabled: true
  table: cached_table
)");
    temp.writeSqlTemplate("cached.sql", "SELECT 1");
    auto config_manager = temp.createConfigManager();
    const auto endpoint = config_manager->getEndpoints()->front();

    std::promise<void> release_refresh;
    auto release_future = release_refresh.get_future().share();
    auto adapter = std::make_shared<LatchingThrowCacheAdapter>(release_future);
    CacheManager cache_manager(adapter);
    cache_manager.initializeReadiness(config_manager);
    cache_manager.markCacheStarting(config_manager, endpoint);

    std::map<std::string, std::string> params;
    std::thread heartbeat([&]() {
        try {
            cache_manager.refreshCache(config_manager, endpoint, params);
        } catch (const std::exception&) {
        }
    });

    adapter->entered.get_future().wait();

    std::thread warmup([&]() {
        REQUIRE_NOTHROW(cache_manager.warmUpCaches(config_manager));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(25));

    release_refresh.set_value();
    heartbeat.join();
    warmup.join();

    auto readiness = cache_manager.getEndpointReadiness(config_manager, endpoint);
    REQUIRE(readiness.state == CacheManager::ReadinessState::Failed);
    REQUIRE(readiness.error == "heartbeat refresh failed");
    REQUIRE(adapter->refresh_count.load() >= 1);
}

TEST_CASE("CacheManager records refresh timing, rows and snapshot in the audit", "[cache_manager][audit]") {
    TempTestConfig temp(kDuckLakeConfig, "cache_audit_timing");
    auto config_manager = temp.createConfigManager();

    auto adapter = std::make_shared<RecordingCacheAdapter>();
    adapter->rows_to_report = 42;
    adapter->snapshot_ids = {};
    adapter->snapshot_ids_after_populate = std::vector<std::int64_t>{7};
    CacheManager cache_manager(adapter);

    EndpointConfig endpoint;
    endpoint.urlPath = "/orders";
    endpoint.cache.enabled = true;
    endpoint.cache.table = "orders_cache";
    endpoint.cache.schema = "analytics";

    std::map<std::string, std::string> params;
    cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

    const auto insert = std::find_if(adapter->executed_queries.begin(), adapter->executed_queries.end(),
        [](const std::string& q) { return q.find("audit.sync_events") != std::string::npos &&
                                          q.find("INSERT") != std::string::npos; });
    REQUIRE(insert != adapter->executed_queries.end());
    CHECK(insert->find("'full'") != std::string::npos);
    CHECK(insert->find("'success'") != std::string::npos);
    CHECK(insert->find(", 42, ") != std::string::npos);   // rows_affected
    CHECK(insert->find("'7'") != std::string::npos);      // snapshot_id
    CHECK(insert->find("TIMESTAMP '") != std::string::npos);
    CHECK(insert->find("CURRENT_TIMESTAMP") == std::string::npos);
}

TEST_CASE("A refresh that committed no snapshot records no snapshot_id", "[cache_manager][audit]") {
    // The audit and the refresh answer used to carry whatever snapshot the
    // table lookup found newest - a guessed id, or a PREVIOUS refresh's. A
    // refresh that committed nothing has no snapshot of its own: null.
    TempTestConfig temp(kDuckLakeConfig, "cache_audit_no_snapshot");
    auto config_manager = temp.createConfigManager();

    auto adapter = std::make_shared<RecordingCacheAdapter>();
    adapter->rows_to_report = 0;
    adapter->snapshot_ids = {7};   // before AND after: nothing was committed
    CacheManager cache_manager(adapter);

    EndpointConfig endpoint;
    endpoint.urlPath = "/orders";
    endpoint.cache.enabled = true;
    endpoint.cache.table = "orders_cache";
    endpoint.cache.schema = "analytics";

    std::map<std::string, std::string> params;
    cache_manager.refreshDuckLakeCache(config_manager, endpoint, params);

    const auto insert = std::find_if(adapter->executed_queries.begin(), adapter->executed_queries.end(),
        [](const std::string& q) { return q.find("audit.sync_events") != std::string::npos &&
                                          q.find("INSERT") != std::string::npos; });
    REQUIRE(insert != adapter->executed_queries.end());
    CHECK(insert->find("'7'") == std::string::npos);
    for (const auto& stats : cache_manager.getRefreshStats()) {
        CHECK_FALSE(stats.last_snapshot_id.has_value());
    }
}

TEST_CASE("CacheManager failed refresh still records a duration", "[cache_manager][audit]") {
    TempTestConfig temp(kDuckLakeConfig, "cache_audit_failure");
    auto config_manager = temp.createConfigManager();

    EndpointConfig endpoint;
    endpoint.urlPath = "/orders";
    endpoint.cache.enabled = true;
    endpoint.cache.table = "orders_cache";

    // Fail only the populate statement, not the audit INSERT that follows.
    struct FailingPopulate : RecordingCacheAdapter {
        std::optional<int64_t> executeDuckLakeQueryCountingRows(
            const std::string& query, const std::map<std::string, std::string>&) override {
            executed_queries.push_back(query);
            throw std::runtime_error("boom");
        }
    };
    auto failing = std::make_shared<FailingPopulate>();
    CacheManager failing_manager(failing);
    std::map<std::string, std::string> params;
    REQUIRE_THROWS(failing_manager.refreshDuckLakeCache(config_manager, endpoint, params));

    const auto insert = std::find_if(failing->executed_queries.begin(), failing->executed_queries.end(),
        [](const std::string& q) { return q.find("audit.sync_events") != std::string::npos; });
    REQUIRE(insert != failing->executed_queries.end());
    CHECK(insert->find("'error'") != std::string::npos);
    // rows and snapshot unknown, duration measured
    CHECK(insert->find("NULL, NULL, TIMESTAMP") != std::string::npos);
    CHECK(insert->substr(insert->size() - 6).find("NULL") == std::string::npos);
}

TEST_CASE("buildSyncEventInsert escapes values and computes duration", "[cache_manager][audit]") {
    EndpointConfig endpoint;
    endpoint.urlPath = "/it's";
    endpoint.cache.table = "t";
    endpoint.cache.schema = "";  // empty falls back to main

    CacheManager::SyncEventDetails details;
    const auto start = std::chrono::system_clock::time_point(std::chrono::milliseconds(1'700'000'000'000));
    details.started_at = start;
    details.completed_at = start + std::chrono::milliseconds(1234);
    details.rows_affected = 5;

    const auto sql = CacheManager::buildSyncEventInsert("cache", "evt_1", endpoint, "append", "success",
                                                        "it's done", details);
    CHECK(sql.find("'/it''s'") != std::string::npos);
    CHECK(sql.find("'it''s done'") != std::string::npos);
    CHECK(sql.find("'main'") != std::string::npos);
    CHECK(sql.find("TIMESTAMP '2023-11-14 22:13:20.000'") != std::string::npos);
    CHECK(sql.find("TIMESTAMP '2023-11-14 22:13:21.234'") != std::string::npos);
    CHECK(sql.find(", 1234, false)") != std::string::npos);   // duration_ms, full
    CHECK(sql.find("NULL, 5, ") != std::string::npos);

    CacheManager::SyncEventDetails none;
    const auto bare = CacheManager::buildSyncEventInsert("cache", "evt_2", endpoint, "full", "success", "", none);
    CHECK(bare.find("CAST(CURRENT_TIMESTAMP AS TIMESTAMP), NULL, false)") != std::string::npos);
}

TEST_CASE("extractAffectedRowCount reads only a DML Count row", "[cache_manager][audit]") {
    CHECK(extractAffectedRowCount(R"([{"Count":12}])") == std::optional<int64_t>(12));
    CHECK_FALSE(extractAffectedRowCount(R"([])").has_value());
    CHECK_FALSE(extractAffectedRowCount(R"([{"Count":1},{"Count":2}])").has_value());
    CHECK_FALSE(extractAffectedRowCount(R"([{"Count":1,"x":2}])").has_value());
    CHECK_FALSE(extractAffectedRowCount(R"([{"id":1}])").has_value());
    CHECK_FALSE(extractAffectedRowCount("not json").has_value());
}
