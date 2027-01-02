#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "cache_manager.hpp"
#include "query_executor.hpp"
#include "test_utils.hpp"

using namespace flapi;
using namespace flapi::test;

namespace {

class IntrospectionCacheAdapter : public ICacheDatabaseAdapter {
public:
    std::string renderCacheTemplate(const EndpointConfig&, const CacheConfig&,
                                    std::map<std::string, std::string>&) override {
        return "CREATE OR REPLACE TABLE cache.main.orders AS SELECT 1 AS id";
    }
    void executeDuckLakeQuery(const std::string& query, const std::map<std::string, std::string>&) override {
        std::lock_guard<std::mutex> lock(mu_);
        queries.push_back(query);
    }
    std::optional<int64_t> executePopulateScript(const std::string& script, const PopulateTarget& target,
                                                 bool rebuild) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            queries.push_back(std::string(rebuild ? "REBUILD " : "") + script);
        }
        if (target.record) {
            executeDuckLakeQuery(target.record(123), {});
        }
        return 123;
    }
    QueryResult executeDuckLakeQueryWithResult(const std::string& query) override {
        std::lock_guard<std::mutex> lock(mu_);
        queries.push_back(query);
        QueryResult result;
        std::vector<crow::json::wvalue> rows;
        if (query.find("COUNT(*)") != std::string::npos && query.find("ducklake_snapshots") == std::string::npos) {
            crow::json::wvalue row;
            row["cnt"] = static_cast<int64_t>(123);
            rows.push_back(std::move(row));
        } else if (query.find("COUNT(*)") != std::string::npos && query.find("ducklake_snapshots") != std::string::npos) {
            crow::json::wvalue row;
            row["cnt"] = static_cast<int64_t>(3);
            rows.push_back(std::move(row));
        } else if (query.find("duckdb_tables()") != std::string::npos) {
            crow::json::wvalue row;
            row["schema_name"] = "main";
            row["table_name"] = "orders";
            rows.push_back(std::move(row));
        } else if (query.find("ducklake_table_info") != std::string::npos) {
            crow::json::wvalue row;
            row["table_id"] = "1";
            rows.push_back(std::move(row));
        } else if (query.find("ducklake_snapshots") != std::string::npos) {
            for (int id : {1, 2, 3}) {
                crow::json::wvalue row;
                row["snapshot_id"] = static_cast<double>(id);
                row["snapshot_time"] = "2027-01-01 00:00:00";
                row["exclusive"] = true;
                row["aged"] = true;
                rows.push_back(std::move(row));
            }
        } else if (query.find("MAX(") != std::string::npos) {
            crow::json::wvalue row;
            row["watermark"] = "2027-01-01 00:00:00";
            rows.push_back(std::move(row));
        }
        result.data = crow::json::wvalue(std::move(rows));
        return result;
    }

    std::mutex mu_;
    std::vector<std::string> queries;
};

std::string makeConfig() {
    return "project-name: intro-test\n"
           "http-port: 8080\n"
           "template:\n  path: ./sqls\n"
           "cache:\n"
           "  backend: ducklake\n"
           "  ducklake:\n"
           "    alias: cache\n"
           "    metadata-path: ./m.dl\n"
           "    data-path: ./d\n"
           "    retention:\n"
           "      keep-last-snapshots: 1\n"
           "connections:\n  src:\n    properties:\n      path: ./x.parquet\n";
}

}  // namespace

TEST_CASE("CacheManager introspection lists cache tables and triggers refresh/compaction/GC", "[cache_manager][introspection]") {
    TempTestConfig temp(makeConfig(), "cache_intro");
    temp.writeEndpoint("orders_get.yaml",
                       "url-path: /orders\n"
                       "method: GET\n"
                       "template-source: orders.sql\n"
                       "connection: [src]\n"
                       "cache:\n"
                       "  enabled: true\n"
                       "  schema: main\n"
                       "  table: orders\n"
                       "  schedule: 5m\n"
                       "  cursor:\n"
                       "    column: updated_at\n"
                       "    type: timestamp\n");
    temp.writeEndpoint("orders_post.yaml",
                       "url-path: /orders/summary\n"
                       "method: GET\n"
                       "template-source: orders.sql\n"
                       "connection: [src]\n"
                       "cache:\n"
                       "  enabled: true\n"
                       "  schema: main\n"
                       "  table: orders\n");
    temp.writeSqlTemplate("orders.sql", "SELECT 1");

    auto cm = temp.createConfigManager();
    auto adapter = std::make_shared<IntrospectionCacheAdapter>();
    CacheManager mgr(adapter);
    auto write_mu = std::make_shared<std::mutex>();
    mgr.setCatalogWriteMutex(write_mu);
    mgr.initializeReadiness(cm);

    // Unknown table refresh returns not_found.
    auto miss = mgr.triggerCacheRefresh(cm, "main", "does_not_exist");
    REQUIRE_FALSE(miss.ok);
    REQUIRE(miss.status == "not_found");

    // Completed callback fires AFTER CatalogWriteLock is released.
    bool cb_fired = false;
    bool cb_lock_was_free = false;
    std::string cb_chain;
    int cb_depth = -1;
    std::optional<std::int64_t> cb_rows;
    mgr.setRefreshCompletedCallback(
        [&](const std::string& cat, const std::string& sch, const std::string& tbl, bool full,
            std::optional<std::int64_t> rows, const std::string& chain_id, int chain_depth) {
            cb_fired = true;
            REQUIRE(cat == "cache");
            REQUIRE(sch == "main");
            REQUIRE(tbl == "orders");
            REQUIRE(full);
            cb_rows = rows;
            cb_chain = chain_id;
            cb_depth = chain_depth;
            if (write_mu->try_lock()) {
                cb_lock_was_free = true;
                write_mu->unlock();
            }
        });

    CacheRefreshRequest req{.full = true, .chain_id = "ch-1", .chain_depth = 3};
    auto res = mgr.triggerCacheRefresh(cm, "MAIN", "ORDERS", req);
    REQUIRE(res.ok);
    REQUIRE(res.status == "refreshed");
    REQUIRE(res.full);
    REQUIRE(res.rows_affected == std::optional<std::int64_t>(123));
    REQUIRE(cb_fired);
    REQUIRE(cb_lock_was_free);
    REQUIRE(cb_rows == std::optional<std::int64_t>(123));
    REQUIRE(cb_chain == "ch-1");
    REQUIRE(cb_depth == 3);

    // ListCacheTablesStatus aggregates both sharing endpoints, stats, schedule, row_count, snapshot_count.
    auto statuses = mgr.listCacheTablesStatus(cm);
    REQUIRE(statuses.size() == 1);
    const auto& st = statuses[0];
    REQUIRE(st.catalog == "cache");
    REQUIRE(st.schema == "main");
    REQUIRE(st.table == "orders");
    REQUIRE(st.endpoints.size() == 2);
    REQUIRE(st.readiness == "ready");
    REQUIRE(st.schedule == std::optional<std::string>("5m"));
    REQUIRE(st.cursor_column == std::optional<std::string>("updated_at"));
    REQUIRE(st.row_count == std::optional<std::int64_t>(123));
    REQUIRE(st.snapshot_count == std::optional<std::int64_t>(3));
    REQUIRE(st.total_refreshes == 1);
    REQUIRE(st.total_failures == 0);
    REQUIRE(st.last_status == "success");
    REQUIRE(st.next_scheduled_at.has_value());

    // Compaction and GC trigger helpers.
    auto comp = mgr.triggerCompaction(cm, "main", "orders");
    REQUIRE(comp.status == "compacted");

    auto gc_miss = mgr.triggerGc(cm, "main", "missing");
    REQUIRE(gc_miss.status == "error");

    auto gc = mgr.triggerGc(cm, "main", "orders");
    REQUIRE(gc.status == "expired");

    // Refused refresh hook returns status == "refused".
    mgr.setRefreshHook([](const CacheRefreshContext&, const std::function<void()>&) {
        return CacheRefreshRefusal{"policy denied"};
    });
    auto refused = mgr.triggerCacheRefresh(cm, "main", "orders");
    REQUIRE_FALSE(refused.ok);
    REQUIRE(refused.status == "refused");

    // Pre-cancelled refresh & compaction return status == "cancelled".
    std::atomic<bool> cancelled{true};
    CacheRefreshRequest cancel_req;
    cancel_req.cancelled = &cancelled;
    auto c_res = mgr.triggerCacheRefresh(cm, "main", "orders", cancel_req);
    REQUIRE_FALSE(c_res.ok);
    REQUIRE(c_res.status == "cancelled");

    CacheMaintenanceRequest m_cancel;
    m_cancel.cancelled = &cancelled;
    auto comp_c = mgr.triggerCompaction(cm, "main", "orders", m_cancel);
    REQUIRE(comp_c.status == "cancelled");
}
