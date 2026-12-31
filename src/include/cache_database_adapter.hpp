#pragma once

#include <chrono>
#include <string>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>

namespace flapi {

// Forward declarations
struct EndpointConfig;
struct CacheConfig;
class QueryResult;

/// The table a cache populate template is required to write.
struct PopulateTarget {
    std::string catalog;
    std::string schema;
    std::string table;
    /// The statement that records the refresh, given the rows it wrote. Run last in the script's own
    /// transaction, so the data and its record are committed together or not at all. (A template that
    /// manages its own transaction has committed by then; its record follows right after.)
    std::function<std::string(std::optional<int64_t>)> record = {};
};

/**
 * Interface for database operations used by CacheManager.
 * This abstraction enables unit testing CacheManager without touching DuckDB.
 */
class ICacheDatabaseAdapter {
public:
    virtual ~ICacheDatabaseAdapter() = default;

    /**
     * Render a cache template with given parameters.
     * @param endpoint The endpoint configuration
     * @param cacheConfig The cache configuration
     * @param params Template parameters to render
     * @return The rendered SQL string
     */
    virtual std::string renderCacheTemplate(const EndpointConfig& endpoint,
                                            const CacheConfig& cacheConfig,
                                            std::map<std::string, std::string>& params) = 0;

    /**
     * Execute a DuckLake query (with no result processing needed).
     * @param query The SQL query to execute
     * @param params Optional parameters
     */
    virtual void executeDuckLakeQuery(const std::string& query,
                                      const std::map<std::string, std::string>& params = {}) = 0;

    /**
     * Execute a DuckLake query and return results.
     * @param query The SQL query to execute
     * @return QueryResult containing the query results
     */
    virtual QueryResult executeDuckLakeQueryWithResult(const std::string& query) = 0;

    /**
     * Execute a DuckLake write (the rendered cache populate template) and
     * report how many rows it wrote, when DuckDB says so.
     *
     * DuckDB answers CTAS / INSERT / MERGE / UPDATE / DELETE with a single
     * `Count` row; for a multi-statement template that is the LAST
     * statement's count. Anything else (DDL, a SELECT, no result) yields
     * nullopt rather than a guess. The default keeps test doubles that only
     * implement executeDuckLakeQuery working.
     */
    virtual std::optional<int64_t> executeDuckLakeQueryCountingRows(
        const std::string& query, const std::map<std::string, std::string>& params = {}) {
        executeDuckLakeQuery(query, params);
        return std::nullopt;
    }

    /**
     * Execute a rendered cache populate template that must build `target`.
     *
     * The real implementation refuses a template containing a bare SELECT before
     * running anything, fails (and rolls back) a script that did not leave
     * `target` existing, and with `rebuild` drops `target` inside the same
     * transaction first so the template's full-load branch rebuilds it from
     * scratch. The default delegates to executeDuckLakeQueryCountingRows so test
     * doubles keep working unchanged.
     */
    virtual std::optional<int64_t> executePopulateScript(const std::string& script,
                                                         const PopulateTarget& target,
                                                         bool rebuild) {
        (void)rebuild;
        const auto rows = executeDuckLakeQueryCountingRows(script, {});
        if (target.record) {
            executeDuckLakeQuery(target.record(rows), {});
        }
        return rows;
    }

    /**
     * Execute a flAPI-authored internal maintenance script (e.g., native
     * dropObsoleteCacheTable + audit row) under DatabaseManager's internal SQL
     * scope. Default delegates to executeDuckLakeQueryCountingRows.
     */
    virtual std::optional<int64_t> executeInternalMaintenanceScript(const std::string& script) {
        return executeDuckLakeQueryCountingRows(script, {});
    }

    /**
     * Hold the serialised-access locks of `endpoint`'s source connections
     * (a SQLite attachment tolerates no concurrent reader and writer, #116)
     * until the returned guard is destroyed. A populate reads that source, so
     * it takes them like any other reader (#216).
     *
     * LOCK ORDER: the catalog write lock (CacheManager::lockCatalogWrites) is
     * always taken BEFORE this one. No path takes a source lock and then asks
     * for the catalog lock (a write releases its source lock before the
     * refresh-on-write / invalidate-on-write refresh starts).
     *
     * The default holds nothing, so test doubles keep working unchanged.
     */
    virtual std::shared_ptr<void> lockSourceAccess(const EndpointConfig& endpoint) {
        (void)endpoint;
        return nullptr;
    }

    /**
     * Called before and after a refresh of a native cache: DatabaseManager::checkpointGrownFile().
     */
    virtual void checkpointGrownFile(std::chrono::milliseconds /*wait*/) {}
};

} // namespace flapi
