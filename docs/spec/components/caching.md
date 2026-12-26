# Caching System

This document describes how flAPI materialises slow queries into cache tables.

## Overview

One engine, two places for the tables (`cache.backend`,
[why](../DESIGN_DECISIONS.md#5-cache-tables-native-by-default-ducklake-on-request)):

- **native** (default): ordinary tables in flAPI's own DuckDB database
- **ducklake**: tables of an attached DuckLake catalog, with snapshots, time
  travel, retention and several instances on one catalog

Both have full, append and merge refreshes, each in one transaction, a background
scheduler, readiness, warm-up modes and the audit log.

### What differs between the backends

`ConfigManager::usesDuckLake()` is asked only where snapshots matter. Everything
else goes through `ConfigManager::getCacheCatalog()`: the DuckLake alias, or the
name of the main database, which `DatabaseManager` reads once with
`current_database()` after opening it (`memory`, a file's stem, or whatever the
host of an embedded flAPI opened).

| | native | ducklake |
|---|---|---|
| Watermark without a `cursor:` | start of the last successful refresh in `audit.sync_events`, none when the table is gone (`lastNativeRefresh`). The start, because a source row written while the refresh ran may not have been read | commit time of the newest snapshot that wrote the table (`fetchSnapshotInfo`) |
| Last refresh of an earlier process (schedule, `data_age_seconds`) | end of that refresh in the audit log | newest snapshot |
| `snapshot_id` in audit rows, `{{cache.snapshotId}}` | null, absent | the snapshot |
| Retention, compaction, expiry of the audit log's snapshots | nothing to do; gc answers `not_applicable`, compact `400 ducklake_disabled` | yes |
| `AT (...)` | `400 time_travel_requires_ducklake` (`RequestHandler`); a warning at load (`collectDuckLakeOnlyWarnings`) | yes |
| `drop-table` | only a table whose newest relevant audit row is a refresh (`isNativeCacheTable`): the main database can hold the user's own tables. The same check comes before every refresh (`requireOwnTable`) and before a table is served as a cache (`cacheBuilt`) | any table of the catalog that no endpoint uses |
| `total_count` reuse | no, it is tagged with snapshot ids | yes |

`{{cache.catalog}}` of a native cache can be a file name that SQL does not accept
bare (`my-cache.db`, `order.db`). `SQLTemplateProcessor::SubstituteCatalog`
quotes it where the template left it bare, and only there. DuckLake aliases are
rendered as they are.

**The default file.** `ChooseNativeCacheDatabase` (`src/server_startup.cpp`) sets
`db_path` to `flapi_cache.db` in the current directory when it is empty and an
endpoint has a native cache. Only the server and `flapi cache refresh` call it, not
`--validate-config`, `flapi pack` or `flapi::Embedder`.

## Architecture

```mermaid
graph TB
    subgraph "Request Processing"
        RH[RequestHandler]
    end

    subgraph "Cache Layer"
        CM[CacheManager]
        HW[HeartbeatWorker]
    end

    subgraph "Cache catalog"
        DL[(Cache tables)]
        Snapshots[(Snapshots: DuckLake only)]
    end

    subgraph "Source Data"
        QE[QueryExecutor]
        Sources[(External Sources)]
    end

    RH --> CM
    CM --> DL
    CM --> QE
    HW --> CM
    DL --> Snapshots
    QE --> Sources
```

## CacheManager

`CacheManager` (src/cache_manager.cpp) handles all cache operations.

### Key Methods

```cpp
class CacheManager {
public:
    // Check if cache is enabled and valid
    bool isCacheEnabled(const EndpointConfig& endpoint) const;
    bool isCacheValid(const EndpointConfig& endpoint) const;

    // Cache operations
    QueryResult getCachedResult(const EndpointConfig& endpoint,
                                const std::map<std::string, std::string>& params);
    void updateCache(const EndpointConfig& endpoint, const QueryResult& result);
    bool invalidateCache(const EndpointConfig& endpoint);

    // Refresh operations
    void refreshCache(const EndpointConfig& endpoint);
    void refreshAllCaches();

    // Snapshot management
    std::vector<SnapshotInfo> getSnapshots(const std::string& table) const;
    void pruneSnapshots(const std::string& table, const RetentionConfig& retention);
};
```

## Cache Configuration

### Endpoint Cache Config

```yaml
cache:
  enabled: true
  table: customers_cache       # Cache table name
  schema: cache                # Schema (default: cache)
  schedule: "1h"               # Refresh interval
  primary-key: [id]            # For merge operations
  cursor:
    column: updated_at         # Change tracking column
    type: timestamp
  retention:                   # DuckLake only; replaces cache.ducklake.retention for this cache (no merge)
    keep-last-snapshots: 10    # Max snapshots to keep
    max-snapshot-age: "7d"     # Max age of snapshots
  invalidate-on-write: true    # Refresh synchronously before a write's response
  refresh-on-write: false      # Refresh asynchronously after a write's response
  template-file: customers_cache.sql  # The populate SQL
```

### Global Cache Config

```yaml
cache:
  backend: ducklake
  scheduler:
    enabled: true              # the default; false opts out (startup warns)
    scan-interval: "1m"        # default: min(heartbeat.worker-interval, shortest cache.schedule)
  ducklake:
    alias: cache                 # Database alias
    metadata-path: ./cache/metadata
    data-path: ./cache/data
    retention:                   # default for caches without their own retention
      keep-last-snapshots: 100
      max-snapshot-age: "30d"
    compaction:
      enabled: true
      schedule: "24h"            # interval, or @hourly / @daily / @midnight / @weekly
      delete-threshold: 0.05     # ~ refreshes between compactions x delta share (DuckLake default 0.95)
```

An invalid `compaction.schedule` or `scheduler.scan-interval` stops startup, as
does a `heartbeat.worker-interval` <= 0 (default 60 s).

## Cache Modes

### Full Refresh

Replaces entire cache table on each refresh:

```sql
-- Cache populate template (full refresh). A bare SELECT is refused before it
-- runs, and the cache table must exist after the script or the refresh rolls back.
CREATE OR REPLACE TABLE {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS
SELECT * FROM read_parquet('{{{ conn.path }}}')
```

**Use when:**
- Small datasets
- Complete data replacement needed
- Simple implementation preferred

### Incremental Append

Adds new rows since last refresh:

```sql
-- Cache populate template (incremental append)
-- First run: no watermark, so create the (empty) table before inserting.
{{^cache.previousSnapshotTimestamp}}
CREATE TABLE IF NOT EXISTS {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS
SELECT * FROM source_table WHERE false;
{{/cache.previousSnapshotTimestamp}}
INSERT INTO {{cache.catalog}}.{{cache.schema}}.{{cache.table}}
SELECT * FROM source_table
WHERE 1=1
{{#cache.previousSnapshotTimestamp}}
  AND created_at > TIMESTAMP '{{{cache.previousSnapshotTimestamp}}}'
{{/cache.previousSnapshotTimestamp}};
```

**Use when:**
- Append-only data (logs, events)
- Large datasets
- Fast refresh needed

### Incremental Merge

Handles inserts, updates, and deletes:

```sql
-- Cache populate template (incremental merge)
{{^cache.previousSnapshotTimestamp}}
CREATE TABLE IF NOT EXISTS {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS
SELECT * FROM source_table WHERE false;
{{/cache.previousSnapshotTimestamp}}
MERGE INTO {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS target
USING (
    SELECT * FROM source_table
    WHERE 1=1
    {{#cache.previousSnapshotTimestamp}}
    AND updated_at > TIMESTAMP '{{{cache.previousSnapshotTimestamp}}}'
    {{/cache.previousSnapshotTimestamp}}
) AS source
ON target.id = source.id
WHEN MATCHED THEN UPDATE SET *
WHEN NOT MATCHED THEN INSERT *
```

**Use when:**
- Rows are updated in place (customers, orders)
- Deletes are visible in the source (a soft-delete flag or `deleted_at` that
  bumps the cursor). DuckLake's `MERGE` accepts only one `UPDATE`/`DELETE`
  action, so a `DELETE` arm next to the `UPDATE` arm fails; delete in a
  separate `DELETE … WHERE id IN (<deleted delta>)` before the `MERGE`, or keep
  tombstones and filter them when serving
  ([guides/caching.md](../../guides/caching.md#deletes-in-merge-mode)).
  A hard delete leaves no row for the delta to carry, so it is invisible to
  any incremental mode.

## Cache Template Variables

| Variable | Description |
|----------|-------------|
| `{{cache.table}}` | Cache table name |
| `{{cache.schema}}` | Cache schema name |
| `{{cache.catalog}}` | Cache catalog (the main database's name, or the DuckLake alias) |
| `{{cache.previousSnapshotTimestamp}}` | Incremental watermark: `max(<cursor>)` over the cached rows when a `cursor:` is configured, else the time of the last refresh (native: its start, DuckLake: its commit). See CONFIG_REFERENCE for why a commit timestamp alone loses rows. |
| `{{cache.snapshotTimestamp}}` / `{{cache.snapshotId}}` | The table's newest snapshot when this refresh started (the last refresh that wrote it); kept with `--full`. Native: the start of the last successful refresh, and no id |
| `{{cache.previousSnapshotId}}` | The same snapshot id (for time travel); kept when only the cursor watermark is dropped, erased with `--full` |
| `{{cache.cursorColumn}}` / `{{cache.cursorType}}` | The declared cursor |
| `{{cache.primaryKeys}}` | The declared primary key, comma-joined |
| `{{cache.schedule}}` | The declared schedule |
| `{{params.cacheMode}}` | `full`, `append` or `merge` |

## HeartbeatWorker

`HeartbeatWorker` (src/heartbeat_worker.cpp) runs background cache refresh.
It runs two cadences on one thread: endpoint heartbeats every
`heartbeat.worker-interval` (default 60 s), and cache schedules every scan
interval (`cache.scheduler.scan-interval`, default
`min(worker-interval, shortest cache.schedule)`, floor 1 s). The scheduler is
on unless `cache.scheduler.enabled: false`. Startup logs `Cache scheduler on:
N scheduled cache(s), checked every X s` and warns for any schedule shorter than
the scan interval. Endpoints that share a cache table share one schedule.

There is no refresh at boot: a cache is due one `schedule` after its last real
refresh, which is this run's warm-up, else the last one of an earlier process, else
process start. Refreshes through the config service count. Compaction
(`cache.ducklake.compaction`, enabled + schedule) runs once per catalog when due
(`merge_adjacent_files`, `rewrite_data_files`, cleanup), writes an audit row with
`sync_type` `compaction`, and its due time survives restarts.

### Two background paths, both direct

The worker loop drives two independent things per tick, and **neither goes
through the HTTP router**:

| Path | Entry point | Applies to |
|------|-------------|------------|
| Endpoint warm-up | `APIServer::warmEndpoint()` → `RequestHandler::handleRequest()` | every endpoint with `heartbeat.enabled: true`, cached or not |
| Cache schedule | `CacheManager::refreshCache()` | every endpoint with `cache.schedule` |

The warm-up runs the endpoint's whole read path as a synthetic GET (connection,
extensions, template render, query) and discards the result, so a cache-backed
endpoint is refreshed and an uncached one is merely warmed. It passes
`endpoint.heartbeat.params` as the template parameters.

`warmEndpoint()` replaced `requestForEndpoint()`, which synthesised a
`crow::request` and called `app.handle_full()`. A synthesised request has a null
`io_service` and a null `middleware_context`, and routing one dereferenced both
— twice, in the handler offload and then in `handleDynamicRequest()` (#141).
`scripts/check_no_synthetic_router_entry.sh` now fails the build if a
`handle_full()` call reappears in `src/`.

### Initialization

```cpp
class HeartbeatWorker {
public:
    HeartbeatWorker(std::shared_ptr<ConfigManager> config_manager,
                    std::shared_ptr<CacheManager> cache_manager);

    void start();
    void stop();

private:
    void workerLoop();
    void checkAndRefreshCaches();

    std::thread worker_thread;
    std::atomic<bool> running;
    std::chrono::seconds check_interval;
};
```

### Refresh Logic

```mermaid
sequenceDiagram
    participant HW as HeartbeatWorker
    participant CM as ConfigManager
    participant Cache as CacheManager
    participant DB as Cache catalog

    loop Every check_interval
        HW->>CM: getEndpoints()
        loop For each endpoint with cache
            HW->>Cache: isCacheStale(endpoint)
            alt Cache is stale
                HW->>Cache: refreshCache(endpoint)
                Cache->>DB: Execute populate template
                DB-->>Cache: Committed (DuckLake: a new snapshot)
            end
        end
    end
```

### One refresh at a time per catalog

`CacheManager::lockCatalogWrites()` serialises every write flAPI makes to the
cache catalog on its own: a populate script with its retention and audit row
(`refreshCache`), compaction, garbage collection, `drop-table`, and the cache-target
`validate_only` check that executes a template's READ_ONLY `ATTACH`. The duplicate
check comes first, so a second refresh of the SAME table is still coalesced
(`refreshCache` returns false; the route answers `409 already_running` with `Retry-After`) instead of queueing; a refresh of
another table waits for the lock.

**Lock order.** The populate script reads the source, so it also takes the source connection's
`serialize-access` lock (`ICacheDatabaseAdapter::lockSourceAccess`) - always AFTER the catalog write lock. A
write holds its source lock only while it runs and releases it before it triggers a refresh, so no path takes
the two in the other order (#216).

Identifiers flAPI builds itself (the DuckLake alias in `ATTACH`/`DETACH`, `CREATE SCHEMA`, the audit table and
every catalog-qualified statement) are double-quoted, so `alias: my-lake` and `schema: my-schema` work.

Attach names are instance-wide in DuckDB. Two populate templates that each run
`DETACH DATABASE IF EXISTS src; ATTACH ... AS src (READ_ONLY)` must not run in
parallel: they hit `INTERNAL Error: Database name src was already used by a different
database for this meta transaction`, which INVALIDATES the database, and every later
query fails with `database has been invalidated` until restart. Three such
caches asked to refresh at once, five rounds: all 15 refreshes succeed, in about 1.5 s for
20k/5k/10k-row sources. The user-facing recipe still gives each populate template a unique alias,
and keeps uncached endpoints off those aliases (they exist only after a refresh).

`DatabaseHealth` (`src/database_health.cpp`) is the safety net for any other cause:
every DuckDB error raised through `QueryExecutor` or the populate script is passed to
`NoteDatabaseError`; the first that reports an invalidation sets a process-wide flag
and logs it once (critical). `/health` and `/health/live` then answer
`503 {"status":"fatal","reason":...}`, data requests and config-service routes
`503 database_invalidated`.

### Schedule Parsing

```cpp
// Parses interval strings like "1h", "30m", "6h"
std::chrono::seconds CacheConfig::getRefreshTimeInSeconds() const {
    return TimeInterval::parseInterval(schedule.value_or("1h"));
}
```

Supported formats:
- `30s` - 30 seconds
- `5m` - 5 minutes
- `1h` - 1 hour
- `24h` - 24 hours

## Snapshot Management (DuckLake)

### Creating Snapshots

```sql
-- DuckLake creates snapshot automatically on data changes
INSERT INTO cache.customers_cache SELECT ...;
-- New snapshot created with timestamp
```

### Time-Travel Queries

```sql
-- Query specific snapshot
SELECT * FROM cache.customers_cache
AS OF TIMESTAMP '2024-01-15 10:30:00';

-- Query by snapshot version
SELECT * FROM cache.customers_cache VERSION AS OF 5;
```

### Snapshot Pruning

After a refresh (and on `cache/gc`), the cache's retention, or
`cache.ducklake.retention` when the cache has none, expires old snapshots, then
`ducklake_cleanup_old_files(<catalog>, cleanup_all => true)` deletes the
unreferenced files, so disk space is reclaimed. The audit log is bounded too, on
both backends: the newest 1000 `sync_events` rows per cache table are kept, plus
the row of the last successful refresh. Audit snapshots are expired together with
the cache's.

Retention is per table (`CacheManager::applyRetention` -> `buildExpireSql`):
expiry names explicit snapshot ids, never a catalog-wide `older_than`. A
snapshot is this table's when its `changes` name one of the keys from
`CacheManager::tableChangeKeys`:

- `schema.table` and the form DuckLake writes into `tables_created`: each part
  through `KeywordHelper::WriteOptionallyQuoted`, so the default schema `cache`
  (a keyword) is `'"cache".t'`;
- **every table id the table has had**: CTAS full refreshes and `--full`
  rebuilds give it a new id each time. The ids come from
  `__ducklake_metadata_<alias>.ducklake_table` joined to `ducklake_schema` by
  schema NAME, which `ducklake_table_info()` does not expose. A same-named
  table in another schema is therefore not confused with this one. When the
  metadata tables cannot be read, the code falls back to the live id and an
  ambiguous name disables expiry.

Only snapshots that touched no other LIVE table are expired. Shared ones are
kept and reported (WARNING, audit message, GC `warning`). The newest snapshot
of the table is always kept. A data file is deleted only when no remaining
snapshot can see it, including another table's snapshots taken while it was
live. A table with many interleaved writers therefore frees files when those
writers' snapshots expire too.

`POST /api/v1/_config/cache/drop-table` drops a table no endpoint uses
(`CacheManager::dropObsoleteCacheTable`). It then expires every snapshot since
the table's first one that touched no live table, and deletes the freed files.

## Cache Invalidation

Caches can be invalidated:

### On Write Operations

```yaml
cache:
  invalidate-on-write: true  # refresh synchronously, before the write's response
  refresh-on-write: true     # or: refresh asynchronously, after the response
```

`invalidate-on-write` refreshes before the response is sent, so the next read
sees the write. `refresh-on-write` refreshes in the background after the
response; concurrent requests for one endpoint are coalesced into one refresh.
With both set, only the synchronous refresh runs. REST writes (including
`method: DELETE`) and MCP tool writes follow the same rules.

### Via API

```bash
# Refresh now
POST /api/v1/_config/endpoints/{path}/cache/refresh

# Full rebuild: erase the watermark and DROP the cache table, then run the
# template, all in one transaction (an append cache is rebuilt, not re-appended).
# A template with its own BEGIN/COMMIT only gets the watermark cleared (warning).
POST /api/v1/_config/endpoints/{path}/cache/refresh?full=true

# Expire old snapshots per the endpoint's retention policy; JSON answer
# {status, expired_snapshots, files_deleted, bytes_freed, message}
POST /api/v1/_config/endpoints/{path}/cache/gc

# Drop a cache table no endpoint uses (left by a changed schema:/table:); the
# retention of tables whose snapshots still pin its files runs now, and what it
# keeps is named in `pinned_by`
POST /api/v1/_config/cache/drop-table   {"schema": "old", "table": "t"}

# Compaction now: the catalog, or one endpoint's table
POST /api/v1/_config/cache/compact      {"endpoint": "/orders"}
```

### Programmatic

```cpp
cache_manager->invalidateCache(endpoint);
```

## Request Flow with Cache

A cached endpoint's serving template reads the cache table. There is no
per-request hit/miss decision and no fallback to the source: a request either
reads the materialised table or, while the table is not ready, gets a 503 (see
below).

```mermaid
sequenceDiagram
    participant Client
    participant RH as RequestHandler
    participant CM as CacheManager
    participant DuckDB

    Client->>RH: GET /customers?id=123
    RH->>CM: readinessBlock(endpoint)
    alt cache starting / failed / not built
        CM-->>RH: blocked (cache_warming | cache_build_failed | cache_not_built)
        RH-->>Client: 503 + Retry-After
    else ready (or stale: last refresh failed, previous data served)
        CM-->>RH: none
        RH->>DuckDB: serving template over cache.<schema>.<table>
        DuckDB-->>RH: rows
        RH-->>Client: 200 OK
    end
```

Refreshes run off the request path (warm-up, HeartbeatWorker schedule, config
service / `flapii cache refresh`, `flapi cache refresh`). Each one writes a row to
`<cache catalog>.audit.sync_events` (created on demand by the first writer of a row,
`initializeAuditTables`) with `duration_ms`, `rows_affected` and
`snapshot_id` (the snapshot that refresh committed; null when it committed
none), and updates the in-memory roll-up served under `caches` by
`GET /api/v1/_config/metrics`.

Time travel in a serving template (`AT (VERSION => n)`) to a snapshot that does
not exist or was expired answers `404 {"error":"snapshot_not_found"}`, not 500
(`RequestHandler`, DuckLake "No snapshot found at version|timestamp"). So does a
snapshot from before the cache's schema existed (DuckDB: `Table with name
"sales.t" does not exist because schema "sales" does not exist`), which was a 500.

Each audit row also has `full` (BOOLEAN): the refresh loaded the whole source - a
forced `--full`, a full-mode cache, or an incremental cache's bootstrap with no
watermark. A writer adds the column to an older audit table at start
(`ADD COLUMN IF NOT EXISTS "full"`); the audit routes read `false` for a table that
has none yet (a replica on a catalog its writer has not migrated).

### total_count of a cached endpoint (#242)

A full page of a paginated GET needs `SELECT COUNT(*) FROM (<page query>)` for
`total_count` (see `RunPaginated`, `src/database_manager.cpp`); on a DuckLake
table that costs about as much as the page. The count of a DuckLake-cached endpoint is
kept in a process-wide LRU (`CountCache`, `src/count_cache.cpp`, 10,000 entries)
keyed by the rendered SQL plus the bound values (length-prefixed, so no value can
be spliced into another's; a key over 4 KB is not cached), and tagged with the catalog's
**generation**: `SELECT max(snapshot_id) FROM "__ducklake_metadata_<alias>".ducklake_snapshot`,
read on the metadata database just before the count would run (a fraction of a
millisecond). Every committed DuckLake change makes a new snapshot - a refresh, a
`--full` rebuild, a MERGE, retention, a write endpoint or a template that writes
the table, a writer or one-shot `flapi cache refresh` in another process on a
shared (Postgres/SQLite/MySQL) catalog - so an entry is used only while the catalog
is exactly as it was counted, and the count is exact. Read-only replicas use it
too: they read the same metadata.

A query is eligible only when all of this holds (judged once per rendered SQL):

- the endpoint has `cache.enabled` and a `cache.table`, is paginated, and keeps
  `total-count` (MCP calls and `total-count: false` never count anyway);
- the rendered SQL parses (DuckDB's parser) as one SELECT whose every table
  reference is fully qualified into the DuckLake catalog,
  `<alias>.<schema>.<table>`, or names a CTE of the query - no table function
  (`read_parquet`, `ducklake_snapshots`, ...), no two-part or bare table name, no
  `USING SAMPLE` or `TABLESAMPLE`; subqueries, joins, set operations and
  `AT (VERSION|TIMESTAMP => ...)` are walked;
- every three-part name is a TABLE of the catalog per `duckdb_tables()`, not a
  VIEW (whose body may read `read_parquet`, the main database, ...); checked
  again whenever the generation changes;
- every function it calls is, per `duckdb_functions()`, a scalar, aggregate or
  window function with no VOLATILE overload (`random`, `uuid`, `nextval`) and
  not only consistent within a query in every overload (`now`, `current_date`,
  `today`, `getvariable`, `current_setting`, ...); a macro or an unknown name is
  not eligible. A name with both kinds of overload passes (`date_part`,
  `date_trunc`, `+`: their TIMESTAMPTZ overloads read the server's fixed TimeZone),
  except the names that read the clock, session or a random source in an overload
  DuckDB reports CONSISTENT, refused by name (`UnstableFunctionName`): `age`
  (`age(ts)` is measured from the transaction start) and `json_serialize_plan`
  (binds against every attached catalog), plus the clock/session/random names
  above as a guard, also when written without parentheses (`current_date`,
  `current_timestamp`, `user` parse as column references).

Time travel is keyed by its rendered text and bound values like everything else.
If the snapshot id cannot be read, the cache is off for 30 s (every count runs)
and then tried again; turning off and back on is logged once each. Responses are byte-identical either way.

## Readiness during warmup

There is **no per-request cache hit/miss check**. The cache is a materialised
table that the endpoint's template queries directly; a cached endpoint
runs the same SQL path as any other.

What does happen per request is a readiness check. While a cache table is still
warming, `CacheManager::readinessBlock` short-circuits
`RequestHandler::handleRequest` with a 503 and a `Retry-After` header, rather
than serving an empty table as though it were an empty result.

### Readiness states

| State | Set when | Request path | `/health` |
|---|---|---|---|
| `Starting` | before warm-up reaches the cache | `503 cache_warming` | `503 starting` |
| `Ready` | a refresh succeeded, or warm-up was skipped and the table exists | served | `200 ready` (or `degraded` + `stale` after a failed refresh) |
| `Failed` | the first build failed (logged once) | `503 cache_build_failed`, `Retry-After: 5` | `503 degraded` |
| `Stale` | a refresh failed over a table that exists (including a failed warm-up over a table an earlier run built) | served (previous data) | `200 degraded`, `stale` list |
| `Unbuilt` | warm-up was skipped (`never`, `read-only`) and the table does not exist | `503 cache_not_built` | `200 degraded`, `unbuilt` list |

The registry follows the endpoint table. `ConfigManager::addEndpointsChangedListener`
calls `CacheManager::syncReadinessWithEndpoints` after every change (create, update,
delete, reload, reload-file, the MCP config tools): an entry for a table no endpoint
names any more is dropped with its refresh stats, a newly named table starts `Ready`
when it exists in the catalog, else `Unbuilt`.

The registry is initialised **once**: `DatabaseManager::initializeDatabase` calls
`CacheManager::initializeReadiness` (`src/database_manager.cpp`) before the HTTP
thread exists, so `/health` and cached endpoints are `Starting` from the very first
request. `warmUpCaches`/`warmUpCachesAsync` must not re-run it: clearing the registry under a
live server would let `/health` briefly report `ready` (#198); a reload
goes through `syncReadinessWithEndpoints`. A read-only replica never warms up, so
`initializeReadiness` settles it synchronously: `Ready` when the table exists in the
catalog, else `Unbuilt` - a never-built table answers `cache_not_built` from the first
request, never `cache_warming` (#217).

On a read-only replica the `cache_not_built` message says the writer has not built
the cache yet (`CacheReadiness::replica`), not "warm-up skipped".

The warm-up mode for an endpoint is resolved by
`ConfigManager::getEffectiveCacheWarmupMode`. The order is: `cache.ducklake.read-only`,
then the CLI/env override, then the endpoint's `cache.warmup`, then the top-level `cache.warmup`.
"Table exists" is a lookup in `duckdb_tables()` for the cache catalog, so with native
caches in a `:memory:` database `if-empty` behaves like `always`.

## Writer and readers

`flapi cache refresh` (`src/cache_refresh_command.cpp`) is the writer. It runs
`CacheManager::refreshCache` for the selected endpoints and exits. Its summary
gives each item's `duration_ms`, `rows_affected` and, with `--full`,
`"full": true`; it also compacts when compaction is due. With native caches it
writes the server's database file, names it as `database` in the summary, refuses
`:memory:` (exit 2), and answers `<file> is open in <program> (PID <n>). ...` while
another process holds it (`LockedCacheMessage`; a lock on any other file, such as an attached source, keeps
DuckDB's own message). If a running server holds a DuckLake catalog's lock it prints
`{"error":"a running flapi holds the DuckLake catalog lock; refresh through the server: flapii cache refresh <path> (if the holders are read-only replicas, stop the replicas, or use a Postgres/SQLite/MySQL DuckLake catalog, which a writer and replicas can share)"}`
and exits 1. A server or replica that cannot attach a locked DuckDB-file catalog
fails with `Failed to attach DuckLake catalog: another process holds the lock ...`
(`DatabaseManager::DuckLakeAttachErrorMessage`, credentials redacted). Any other
attach failure of a read-only replica says to start the writer first (a Postgres
catalog with no DuckLake metadata yet), and `DuckLake catalog attached read-only` is
logged only once the ATTACH succeeded. A missing
local metadata directory or `data-path` is created first
(`PrepareDuckLakeDirectories`). A replica refuses to start without them. On SIGTERM a server interrupts running populate scripts and
refuses new refreshes. A source query that is running in the Postgres extension ends first (#332).
The main database's file is checkpointed around every native refresh (`DatabaseManager::checkpointGrownFile`)
when it has grown by 16 MiB, because DuckDB counts only its write-ahead log and a rebuilt table bypasses it. DuckDB
refuses while a request runs that began before the last commit, so flAPI tries after the refresh and, for up to
two seconds, before the next one.
Replicas set `cache.ducklake.read-only: true`. The catalog is then attached
`READ_ONLY`, `HeartbeatWorker::ShouldRunCacheMaintenance` returns false (no
scheduled refresh, retention or compaction). `CacheConfigHandler` answers
`409 read_only_cache` to refresh, cache config update, GC, cache template
update and drop-table, each with its own advice. A replica cannot build a
table, so `CacheManager::recheckReadOnlyCaches` looks again for one that is not
ready. This happens at most every 5 s per table from `readinessBlock` on the
request path, and forced on every HeartbeatWorker scan. It marks the table Ready
once the writer has built it in the shared catalog, which must be
Postgres/SQLite/MySQL, because a DuckDB-file catalog serves one process.

## Source Files

| File | Purpose |
|------|---------|
| `src/cache_manager.cpp` | Cache operations |
| `src/heartbeat_worker.cpp` | Background refresh scheduler |
| `src/count_cache.cpp` | total_count reuse for cached endpoints, eligibility rule |
| `src/include/config_manager.hpp` | CacheConfig, DuckLakeConfig structs |

## Related Documentation

- [DESIGN_DECISIONS.md](../DESIGN_DECISIONS.md#5-cache-tables-native-by-default-ducklake-on-request) - Why tables, and why two backends
- [query-execution.md](./query-execution.md) - Query execution details
