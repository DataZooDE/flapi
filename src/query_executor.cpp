#include "query_executor.hpp"
#include "external_access_policy.hpp"
#include <exception>
#include <set>
#include "sql_utils.hpp"
#include "database_health.hpp"
#include "flapi_tracing.hpp"
#include "trace_semconv.hpp"
#include "duckdb_raii.hpp"
#include "tracing_config.hpp"
#include <atomic>
#include "prepared_value_converter.hpp"
#include "duckdb_http_log_sink.hpp"
#include <crow.h>
#include <fmt/core.h>
#include <fmt/format.h>
#include <charconv>
#include <iterator>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <array>
#include <cctype>

// The C++ API is used as a universal fallback for exotic column types
// (BIGNUM/VARINT, GEOMETRY, VARIANT, ...) that have no dedicated C-API
// reader. A duckdb_vector handle is just a reinterpret_cast of a
// duckdb::Vector*, so dropping to Vector::GetValue() is a safe round-trip.
#include "duckdb.hpp"

#include <mutex>
#include <unordered_map>
#include <list>
#include <string_view>

namespace flapi {

namespace {
// thread::id -> the QueryExecutor currently running a query on that thread.
//
// Deliberately IMMORTAL: allocated once and never destroyed. A function-local
// static is registered with __cxa_atexit and destroyed during exit(), and this
// registry is reached from paths that run at exactly that moment - so a plain
// `static std::mutex m;` here is a use-after-destruction waiting for a caller.
//
// It has had two, and the first was fixed by ordering the caller instead of
// the registry, which is why there was a second:
//
//   - SIGTERM with a query in flight: ~APIServer joined a pool worker during
//     static destruction and the worker reached unregisterActiveExecutor()
//     after this map was gone. Fixed by draining the pool before exit.
//
//   - a startup failure: ~DatabaseManager runs DETACH/CHECKPOINT from a
//     shared_ptr release inside exit(), and executePrepared() reaches
//     registerActiveExecutor() here. Measured 6 SIGSEGVs in 12 runs:
//       #0 flapi::registerActiveExecutor(...)
//       #2 flapi::DatabaseManager::executeInitStatement("CHECKPOINT;")
//       #3 flapi::DatabaseManager::~DatabaseManager()
//       #6 exit()
//
// Ordering every future caller is not a thing that can be guaranteed, so the
// registry outlives them all instead. The memory is reclaimed by the OS at
// process exit; nothing here owns a resource that needs releasing.
std::mutex& activeExecMutex() {
    static auto* m = new std::mutex();
    return *m;
}
std::unordered_map<std::thread::id, QueryExecutor*>& activeExecMap() {
    static auto* m = new std::unordered_map<std::thread::id, QueryExecutor*>();
    return *m;
}
} // namespace

void registerActiveExecutor(std::thread::id tid, QueryExecutor* exec) {
    std::lock_guard<std::mutex> lock(activeExecMutex());
    activeExecMap()[tid] = exec;
}
void unregisterActiveExecutor(std::thread::id tid) {
    std::lock_guard<std::mutex> lock(activeExecMutex());
    activeExecMap().erase(tid);
}
void interruptActiveExecutor(std::thread::id tid) {
    // Hold the lock across interrupt() so the executor cannot be unregistered
    // and destroyed between the lookup and the duckdb_interrupt call.
    std::lock_guard<std::mutex> lock(activeExecMutex());
    auto it = activeExecMap().find(tid);
    if (it != activeExecMap().end() && it->second) {
        it->second->interrupt();
    }
}

namespace {
// RAII: publish `exec` under the current thread for the duration of a query.
struct ActiveExecGuard {
    std::thread::id tid;
    explicit ActiveExecGuard(QueryExecutor* exec) : tid(std::this_thread::get_id()) {
        registerActiveExecutor(tid, exec);
    }
    ~ActiveExecGuard() { unregisterActiveExecutor(tid); }
};
} // namespace

namespace {

void applySessionSettings(duckdb_connection conn, const std::optional<std::string>& session_default_order,
                          const std::optional<std::string>& session_time_zone) {
    if (session_time_zone) {
        // Best effort: only set when the global SET could not be applied at
        // startup (ICU not loadable then). A failure here leaves the
        // process zone in force, which was already logged as a warning.
        duckdb_result tz_result;
        duckdb_query(conn, ("SET SESSION TimeZone = '" + sql::EscapeSqlLiteral(*session_time_zone) + "'").c_str(),
                     &tz_result);
        duckdb_destroy_result(&tz_result);
    }
    if (!session_default_order) {
        return;
    }
    std::string literal = "'";
    for (const char c : *session_default_order) {
        literal += c;
        if (c == '\'') {
            literal += '\'';
        }
    }
    literal += "'";
    duckdb_result set_result;
    const bool ok = duckdb_query(conn, ("SET SESSION default_order = " + literal).c_str(), &set_result) == DuckDBSuccess;
    std::string error;
    if (!ok) {
        const char* message = duckdb_result_error(&set_result);
        error = message ? message : "unknown error";
    }
    duckdb_destroy_result(&set_result);
    if (!ok) {
        throw std::runtime_error("Failed to set default_order: " + error);
    }
}

// One connection per thread for endpoint reads, with an LRU of prepared statements keyed by
// the exact SQL text. Only SELECTs are cached; anything else that runs on the connection makes
// it dirty, and a dirty connection is closed when its executor ends (no session state leaks).
std::atomic<std::uint64_t> g_pool_generation{1};

struct PooledConnection {
    static constexpr std::size_t kMaxStatements = 64;
    duckdb_database db = nullptr;
    std::uint64_t generation = 0;
    duckdb_connection conn = nullptr;
    bool in_use = false;
    bool dirty = false;
    std::list<std::pair<std::string, duckdb_prepared_statement>> lru;
    std::unordered_map<std::string_view, decltype(lru)::iterator> index;

    ~PooledConnection() { reset(); }
    void reset() {
        index.clear();
        for (auto& entry : lru) {
            duckdb_destroy_prepare(&entry.second);
        }
        lru.clear();
        if (conn != nullptr) {
            duckdb_disconnect(&conn);
        }
        conn = nullptr;
        db = nullptr;
        dirty = false;
    }
};

thread_local PooledConnection t_pooled;
thread_local int t_reuse_depth = 0;

bool connectionReuseDisabled() {
    static const bool disabled = std::getenv("FLAPI_NO_CONNECTION_REUSE") != nullptr;
    return disabled;
}

}  // namespace

QueryExecutor::ReuseConnectionScope::ReuseConnectionScope() { ++t_reuse_depth; }
QueryExecutor::ReuseConnectionScope::~ReuseConnectionScope() { --t_reuse_depth; }

void QueryExecutor::InvalidatePooledConnections() {
    // Each thread drops its pooled connection the next time it builds or ends an executor.
    // (Disconnecting other threads' idle connections from here, through a registry, corrupted
    // the heap when a task thread exited after the database was closed: thread-local teardown
    // and the cross-thread reset raced. The handler pool and the task manager are joined before
    // the database closes, so the server path needs no more than this.)
    g_pool_generation.fetch_add(1, std::memory_order_acq_rel);
}

QueryExecutor::QueryExecutor(duckdb_database db) : has_result(false) {
    if (duckdb_connect(db, &conn) == DuckDBError) {
        throw std::runtime_error("Failed to create database connection");
    }
}

QueryExecutor::QueryExecutor(duckdb_database db, const std::optional<std::string>& session_default_order,
                             const std::optional<std::string>& session_time_zone)
    : conn(nullptr), has_result(false) {
    if (t_reuse_depth > 0 && !t_pooled.in_use && !connectionReuseDisabled()) {
        const auto generation = g_pool_generation.load(std::memory_order_acquire);
        if (t_pooled.conn == nullptr || t_pooled.db != db || t_pooled.generation != generation) {
            t_pooled.reset();
            if (duckdb_connect(db, &t_pooled.conn) == DuckDBError) {
                t_pooled.conn = nullptr;
                throw std::runtime_error("Failed to create database connection");
            }
            try {
                applySessionSettings(t_pooled.conn, session_default_order, session_time_zone);
            } catch (...) {
                t_pooled.reset();
                throw;
            }
            t_pooled.db = db;
            t_pooled.generation = generation;
        }
        conn = t_pooled.conn;
        t_pooled.in_use = true;
        borrowed_ = true;
        return;
    }
    if (duckdb_connect(db, &conn) == DuckDBError) {
        throw std::runtime_error("Failed to create database connection");
    }
    try {
        applySessionSettings(conn, session_default_order, session_time_zone);
    } catch (...) {
        duckdb_disconnect(&conn);
        throw;
    }
}

QueryExecutor::~QueryExecutor() {
    releaseResult();
    if (borrowed_) {
        t_pooled.in_use = false;
        if (t_pooled.dirty || profiling_enabled_ ||
            t_pooled.generation != g_pool_generation.load(std::memory_order_acquire)) {
            t_pooled.reset();   // session state changed, or the database was closed: drop it
        }
        return;
    }
    duckdb_disconnect(&conn);
}

duckdb_prepared_statement QueryExecutor::cachedPrepare(const std::string& sql) {
    const auto found = t_pooled.index.find(std::string_view(sql));
    if (found != t_pooled.index.end()) {
        t_pooled.lru.splice(t_pooled.lru.begin(), t_pooled.lru, found->second);
        return found->second->second;
    }
    duckdb_prepared_statement stmt = nullptr;
    if (duckdb_prepare(conn, sql.c_str(), &stmt) == DuckDBError) {
        duckdb_destroy_prepare(&stmt);
        return nullptr;   // e.g. several statements: the caller runs it the unprepared way
    }
    if (duckdb_prepared_statement_type(stmt) != DUCKDB_STATEMENT_TYPE_SELECT) {
        duckdb_destroy_prepare(&stmt);
        return nullptr;
    }
    t_pooled.lru.emplace_front(sql, stmt);
    t_pooled.index.emplace(std::string_view(t_pooled.lru.front().first), t_pooled.lru.begin());
    if (t_pooled.lru.size() > PooledConnection::kMaxStatements) {
        auto& last = t_pooled.lru.back();
        t_pooled.index.erase(std::string_view(last.first));
        duckdb_destroy_prepare(&last.second);
        t_pooled.lru.pop_back();
    }
    return stmt;
}

namespace {

// The DuckDB boundary is the only honest one flAPI has.
//
// DuckDB extensions (BigQuery, Iceberg, Postgres scanners, cloud object storage)
// do their own network I/O through their own stacks, which flAPI cannot see. So a
// 20-second Iceberg scan is one flat span here, and the documentation says so
// rather than leaving users to wonder.
//
// db.query.text is NOT emitted: at the metadata tier it is only safe when every
// parameter site is a prepared binding, and deciding that per call is a payload-
// tier concern. Default off, per the plan's open question 1.

// Skip whitespace, `-- line comments` and /* block comments */ to the first real
// token, then accept it only if it is a known statement verb.
std::string sqlOperationName(const std::string& sql) {
    std::size_t i = 0;
    while (i < sql.size()) {
        if (std::isspace(static_cast<unsigned char>(sql[i]))) {
            ++i;
        } else if (sql.compare(i, 2, "--") == 0) {
            const auto nl = sql.find('\n', i);
            if (nl == std::string::npos) { return "OTHER"; }
            i = nl + 1;
        } else if (sql.compare(i, 2, "/*") == 0) {
            const auto close = sql.find("*/", i + 2);
            if (close == std::string::npos) { return "OTHER"; }
            i = close + 2;
        } else {
            break;
        }
    }
    const auto end = sql.find_first_of(" \t\r\n(;", i);
    std::string verb = sql.substr(i, end == std::string::npos ? std::string::npos : end - i);
    for (auto& c : verb) { c = static_cast<char>(std::toupper(static_cast<unsigned char>(c))); }

    static const std::array<std::string_view, 16> kVerbs{{
        "SELECT", "INSERT", "UPDATE", "DELETE", "MERGE", "CREATE", "DROP",
        "ALTER", "ATTACH", "DETACH", "COPY", "PRAGMA", "SET", "CALL",
        "EXPLAIN", "WITH",
    }};
    return std::find(kVerbs.begin(), kVerbs.end(), verb) != kVerbs.end()
               ? verb
               : std::string("OTHER");
}


// The verb from the PREPARED HANDLE, not from the statement text. Strictly
// better than parsing the SQL: no text is passed in, so the SQL cannot reach a
// span even by accident; it is exact rather than a leading-token guess; and it
// works for the extracted init statements at startup, which have no text at the
// call site and were otherwise all labelled OTHER.
const char* preparedVerb(duckdb_prepared_statement stmt) {
    switch (duckdb_prepared_statement_type(stmt)) {
        case DUCKDB_STATEMENT_TYPE_SELECT:       return "SELECT";
        case DUCKDB_STATEMENT_TYPE_INSERT:       return "INSERT";
        case DUCKDB_STATEMENT_TYPE_UPDATE:       return "UPDATE";
        case DUCKDB_STATEMENT_TYPE_DELETE:       return "DELETE";
        case DUCKDB_STATEMENT_TYPE_MERGE_INTO:   return "MERGE";
        case DUCKDB_STATEMENT_TYPE_CREATE:
        case DUCKDB_STATEMENT_TYPE_CREATE_FUNC:  return "CREATE";
        case DUCKDB_STATEMENT_TYPE_DROP:         return "DROP";
        case DUCKDB_STATEMENT_TYPE_ALTER:        return "ALTER";
        case DUCKDB_STATEMENT_TYPE_ATTACH:       return "ATTACH";
        case DUCKDB_STATEMENT_TYPE_DETACH:       return "DETACH";
        case DUCKDB_STATEMENT_TYPE_COPY:         return "COPY";
        case DUCKDB_STATEMENT_TYPE_PRAGMA:       return "PRAGMA";
        case DUCKDB_STATEMENT_TYPE_SET:
        case DUCKDB_STATEMENT_TYPE_VARIABLE_SET: return "SET";
        case DUCKDB_STATEMENT_TYPE_CALL:         return "CALL";
        case DUCKDB_STATEMENT_TYPE_EXPLAIN:      return "EXPLAIN";
        case DUCKDB_STATEMENT_TYPE_TRANSACTION:  return "TRANSACTION";
        case DUCKDB_STATEMENT_TYPE_VACUUM:       return "VACUUM";
        case DUCKDB_STATEMENT_TYPE_LOAD:         return "LOAD";
        default:                                 return "OTHER";
    }
}

flapi::SpanScope startDbSpanWithVerb(const std::string& context, const char* verb) {
    flapi::SpanScope span = flapi::Tracing().startSpan(
        context.empty() ? "duckdb.query" : context.c_str(), flapi::SpanKind::Client);
    if (span) {
        span.setAttr(flapi::semconv::db::kSystemName, flapi::semconv::db::kDuckDB);
        span.setAttr(flapi::semconv::db::kOperationName, verb);
    }
    return span;
}

flapi::SpanScope startDbSpan(const std::string& context, const std::string& sql) {
    flapi::SpanScope span = flapi::Tracing().startSpan(
        context.empty() ? "duckdb.query" : context.c_str(), flapi::SpanKind::Client);
    if (span) {
        span.setAttr(flapi::semconv::db::kSystemName, flapi::semconv::db::kDuckDB);
        // An ALLOWLISTED verb, never a slice of the statement. Taking the first
        // token was not bounded in practice: a template opening with a comment
        // exported "--", and a token with no whitespace terminator exported up
        // to eight characters of rendered SQL - which can be caller data.
        span.setAttr(flapi::semconv::db::kOperationName, sqlOperationName(sql));
    }
    return span;
}

}  // namespace


namespace {

// The ALLOWLIST. flAPI asks DuckDB for exactly these and reads back exactly
// these. Two metrics are deliberately absent and must stay absent:
//
//   QUERY_NAME  - the SQL text itself.
//   EXTRA_INFO  - per operator, this is expression->GetName(), i.e. the
//                 rendered filter predicate. On the prepared path that can
//                 carry bound parameter values, so exporting it would leak
//                 customer data at the default capture tier.
//
// Never iterate duckdb_profiling_info_get_metrics() and export what comes back:
// that re-leaks the moment DuckDB adds a metric.
struct ProfMetric {
    const char* duckdb_key;
    const char* attribute;
    bool is_double;
    bool detailed_only;
};

constexpr std::array<ProfMetric, 5> kProfMetrics{{
    // DuckDB 2.0 names metrics `<group>.<metric>` and enables them with the tracked_metrics
    // glob list (custom_profiling_settings and the UPPERCASE names are gone). 1.x's
    // RESULT_SET_SIZE has no 2.0 counterpart; flapi.result.bytes carries the response size.
    // Summary: query-level only.
    {"query.total_time",          flapi::semconv::dbprof::kLatencyMs,       true,  false},
    {"system.blocked_thread_time", flapi::semconv::dbprof::kBlockedMs,      true,  false},
    {"io.total_bytes_read",       flapi::semconv::dbprof::kBytesRead,       false, false},
    // Detailed: these make DuckDB collect per-operator timings and row counts.
    {"query.cpu_time",            flapi::semconv::dbprof::kCpuTimeMs,       true,  true},
    {"query.total_rows_scanned",  flapi::semconv::dbprof::kRowsScanned,     false, true},
}};

}  // namespace

// A new QueryExecutor - and a new connection - per query means a failing SET
// would otherwise be retried, and warned about, on every sampled query. Latch it
// once for the process.
static std::atomic<bool> g_profiling_unsupported{false};

void QueryExecutor::enableProfilingIfRequested(const SpanScope& span) {
    if (profiling_enabled_ || g_profiling_unsupported.load(std::memory_order_relaxed)) {
        return;
    }
    const flapi::DbProfiling level = flapi::Tracing().dbProfiling();
    if (level == flapi::DbProfiling::Off) {
        return;
    }
    // Gated on the span RECORDING, not merely existing. Otherwise a 1% sampling
    // ratio still pays 100% of the profiling cost, which is the opposite of what
    // sampling is for.
    if (!span || !span.recording()) {
        return;
    }

    const bool detailed = level == flapi::DbProfiling::Detailed;
    std::string metrics = "[";
    for (const auto& m : kProfMetrics) {
        if (m.detailed_only && !detailed) {
            continue;
        }
        if (metrics.size() > 1) { metrics += ","; }
        metrics += "'";
        metrics += m.duckdb_key;
        metrics += "'";
    }
    metrics += "]";

    // `no_output` FIRST, then the metric set.
    //
    // tracked_metrics turns the metrics on but leaves
    // emit_profiler_output at its default of true (client_config.hpp), so
    // DuckDB renders and prints a ~1 KB query tree to stderr for EVERY profiled
    // query: a synchronous write on the request thread, log volume proportional
    // to QPS, and operator detail landing in a log that never passes through the
    // capture tiers. `SET enable_profiling='no_output'` clears that flag; the
    // second statement then replaces the metric set without re-enabling output.
    //
    // Both go in one duckdb_query call, so this is still one round trip.
    const std::string stmt =
        "SET enable_profiling='no_output'; "
        "SET tracked_metrics=" + metrics;
    duckdb_result r;
    if (duckdb_query(conn, stmt.c_str(), &r) == DuckDBSuccess) {
        profiling_enabled_ = true;
    } else {
        // Never fail a request for instrumentation. A DuckDB build without these
        // settings simply produces no profiling attributes - said once, not once
        // per query.
        if (!g_profiling_unsupported.exchange(true, std::memory_order_relaxed)) {
            CROW_LOG_WARNING << "could not enable DuckDB profiling; "
                                "db_profiling attributes will be absent";
        }
    }
    duckdb_destroy_result(&r);
}

namespace {
// DuckDB 2.0 nests the query-level metrics in group objects ("query", "system", "io") below the
// root, after the operator nodes, and the C API cannot name a child. A group is recognised by a
// metric only it carries; operator nodes have their own `cpu_time`, so `query.cpu_time` must be
// read from the node that also has `total_time`.
duckdb_value ProfilingMetric(duckdb_profiling_info root, const std::string& dotted) {
    const auto dot = dotted.find('.');
    if (dot == std::string::npos) {
        return duckdb_profiling_info_get_value(root, dotted.c_str());
    }
    const std::string group = dotted.substr(0, dot);
    const std::string leaf = dotted.substr(dot + 1);
    const char* marker = group == "query" ? "total_time"
                       : group == "system" ? "blocked_thread_time"
                       : group == "io" ? "total_bytes_read" : leaf.c_str();
    const idx_t children = duckdb_profiling_info_get_child_count(root);
    for (idx_t i = 0; i < children; ++i) {
        duckdb_profiling_info child = duckdb_profiling_info_get_child(root, i);
        duckdb_value probe = duckdb_profiling_info_get_value(child, marker);
        if (probe == nullptr) {
            continue;
        }
        duckdb_destroy_value(&probe);
        return duckdb_profiling_info_get_value(child, leaf.c_str());
    }
    return nullptr;
}
}  // namespace

void QueryExecutor::attachProfilingMetrics(SpanScope& span, bool operator_metrics) const {
    if (!profiling_enabled_ || !span) {
        return;
    }
    duckdb_profiling_info info = duckdb_get_profiling_info(conn);
    if (info == nullptr) {
        return;   // profiling not active on this connection
    }
    const bool detailed = flapi::Tracing().dbProfiling() == flapi::DbProfiling::Detailed;

    for (const auto& m : kProfMetrics) {
        if (m.detailed_only && (!detailed || !operator_metrics)) {
            continue;
        }
        DuckDBValue value(ProfilingMetric(info, m.duckdb_key));
        if (!value) {
            // Absent, not zero. A fabricated measurement is worse than a missing
            // one: zero latency reads as "instant" on every dashboard.
            continue;
        }
        // Never let a metric read fail a request: a future DuckDB could change
        // a metric's type, and duckdb_get_* on a mismatched value is not
        // something to find out about in production.
        try {
            if (m.is_double) {
                span.setAttr(m.attribute, duckdb_get_double(value.get()) * 1000.0);
            } else {
                span.setAttr(m.attribute,
                             static_cast<std::int64_t>(duckdb_get_uint64(value.get())));
            }
        } catch (...) {
            // skip this metric
        }
    }
    // `info` is owned by the connection - there is no duckdb_destroy_profiling_info.
}

void QueryExecutor::execute(const std::string& query, const std::string& context, bool streaming) {
    // HTTP requests this query makes - on any DuckDB thread - belong to the
    // ambient flAPI request (#252). A no-op unless the HTTP request log is on.
    HttpRequestAttributionGuard attribute_http(conn);
    releaseResult();
    if (borrowed_) {
        if (duckdb_prepared_statement stmt = cachedPrepare(query)) {
            executePrepared(stmt, context, streaming);
            return;
        }
        t_pooled.dirty = true;   // not a cacheable SELECT: it may change the session
    }
    if (streaming && streamLastOf(query, context)) {
        return;
    }

    SpanScope span = startDbSpan(context, query);
    enableProfilingIfRequested(span);

    duckdb_state qstate;
    {
        // Publish this executor for the running thread so another thread can
        // interrupt it (issue #111); unpublished the moment the query returns.
        ActiveExecGuard guard(this);
        qstate = duckdb_query(conn, query.c_str(), &result);
    }
    if (qstate == DuckDBError) {
        std::string error_message = ExplainExternalAccessError(duckdb_result_error(&result));
        std::string context_msg = context.empty() ? "" : " during " + context;
        duckdb_destroy_result(&result);
        // Enumerated, never the DuckDB message: that string routinely contains
        // fragments of the failing SQL, i.e. customer data.
        DatabaseHealth::NoteDatabaseError(error_message);
        span.setError("query_failed");
        throw std::runtime_error("Query execution failed" + context_msg + ": " + error_message);
    }
    has_result = true;
    if (span) {
        span.setAttr(semconv::db::kReturnedRows,
                     static_cast<std::int64_t>(duckdb_row_count(&result)));
        attachProfilingMetrics(span);
    }
}

void QueryExecutor::executePrepared(duckdb_prepared_statement stmt,
                                    const std::string& context, bool streaming) {
    HttpRequestAttributionGuard attribute_http(conn);   // see execute()
    releaseResult();

    // The span lives HERE, not in executeWithBindings, because this is the one
    // choke point both callers pass through - executeWithBindings delegates to
    // it, and DatabaseManager calls it directly for extracted init statements.
    // Spanning in both places would double-count every typed endpoint.
    SpanScope span = startDbSpanWithVerb(context, preparedVerb(stmt));
    enableProfilingIfRequested(span);

    duckdb_state pstate;
    if (streaming) {
        // B3: a pending streaming statement, executed to a result that produces rows only as
        // they are fetched. The executor stays registered for interrupts (#111) while the
        // stream is open - the work happens in the fetches, after this returns.
        registerActiveExecutor(std::this_thread::get_id(), this);
        duckdb_pending_result pending = nullptr;
        pstate = duckdb_pending_prepared_streaming(stmt, &pending);
        if (pstate == DuckDBError) {
            const char* err = duckdb_pending_error(pending);
            std::string error_message = ExplainExternalAccessError(err ? err : "(no detail)");
            duckdb_destroy_pending(&pending);
            unregisterActiveExecutor(std::this_thread::get_id());
            DatabaseHealth::NoteDatabaseError(error_message);
            span.setError("query_failed");
            std::string context_msg = context.empty() ? "" : " during " + context;
            throw std::runtime_error("Prepared statement execution failed" + context_msg + ": " + error_message);
        }
        pstate = duckdb_execute_pending(pending, &result);
        duckdb_destroy_pending(&pending);
        if (pstate == DuckDBError || !duckdb_result_is_streaming(result)) {
            unregisterActiveExecutor(std::this_thread::get_id());
        }
    } else {
        ActiveExecGuard guard(this);
        pstate = duckdb_execute_prepared(stmt, &result);
    }
    if (pstate == DuckDBError) {
        std::string error_message = ExplainExternalAccessError(duckdb_result_error(&result));
        std::string context_msg = context.empty() ? "" : " during " + context;
        duckdb_destroy_result(&result);
        // Enumerated, never the DuckDB message: it routinely contains fragments
        // of the failing SQL, i.e. customer data.
        DatabaseHealth::NoteDatabaseError(error_message);
        span.setError("query_failed");
        throw std::runtime_error("Prepared statement execution failed" + context_msg + ": " + error_message);
    }
    has_result = true;
    if (streaming && duckdb_result_is_streaming(result)) {
        // Rows and profiling are known when the stream closes: closeStream() ends the span.
        streaming_ = true;
        stream_thread_ = std::this_thread::get_id();
        stream_span_ = std::move(span);
        stream_attribution_.emplace(conn);
        return;
    }
    if (span) {
        span.setAttr(semconv::db::kReturnedRows,
                     static_cast<std::int64_t>(duckdb_row_count(&result)));
        attachProfilingMetrics(span);
    }
}

void QueryExecutor::closeStream(idx_t rows_read, bool failed, bool finished) {
    if (!streaming_) {
        return;
    }
    // Destroying an unfinished streaming result aborts the statement; for a read that only
    // means DuckDB stops producing rows and frees what the pipelines hold. It also ends the
    // query's profile (CleanupInternal -> EndQueryProfiling), so the metrics read below are
    // this statement's.
    duckdb_destroy_result(&result);
    has_result = false;
    streaming_ = false;
    if (stream_stmt_ != nullptr) {
        duckdb_destroy_prepare(&stream_stmt_);
        stream_stmt_ = nullptr;
    }
    unregisterActiveExecutor(stream_thread_);
    SpanScope span = std::move(stream_span_);
    stream_attribution_.reset();
    if (span) {
        span.setAttr(semconv::db::kReturnedRows, static_cast<std::int64_t>(rows_read));
        if (failed) {
            span.setError("query_failed");
        }
        attachProfilingMetrics(span, finished && !failed);
    }
}

void QueryExecutor::keepForStreamOrDestroy(duckdb_prepared_statement& stmt) {
    if (streaming_ && stream_stmt_ == nullptr) {
        stream_stmt_ = stmt;
    } else {
        duckdb_destroy_prepare(&stmt);
    }
    stmt = nullptr;
}

void QueryExecutor::releaseResult() {
    if (streaming_) {
        // Still open here means nobody closed it: an exception is unwinding through the read
        // (the executor's destructor), or the next statement replaces an abandoned stream.
        closeStream(0, std::uncaught_exceptions() > 0, false);
        return;
    }
    if (has_result) {
        duckdb_destroy_result(&result);
        has_result = false;
    }
}

// A streaming execute() of SQL text that is not a cached prepared statement: every statement
// but the last runs to completion (as duckdb_query would run them), the last one streams.
bool QueryExecutor::streamLastOf(const std::string& query, const std::string& context) {
    duckdb_extracted_statements extracted = nullptr;
    const idx_t count = duckdb_extract_statements(conn, query.c_str(), &extracted);
    std::string context_msg = context.empty() ? "" : " during " + context;
    if (count == 0) {
        // Extraction parses every statement before any runs; duckdb_query parses one at a time,
        // so a statement can parse there only after an earlier one ran (SET max_expression_depth,
        // a LOAD that adds syntax). Not streamable then: the caller runs the template the
        // uncapped way and the cap applies to the materialised result - correct, not bounded. A
        // template that does not parse at all fails there with the same error as uncapped.
        duckdb_destroy_extracted(&extracted);
        CROW_LOG_DEBUG << "capped template not parseable up front; running it materialised";
        return false;
    }
    // Every statement gets its own DB span; only the last one, the result, is the `context`
    // span, as the single span of the uncapped path is.
    const std::string prelude_context = (context.empty() ? std::string("duckdb.query") : context) + " prelude";
    try {
        for (idx_t i = 0; i < count; ++i) {
            duckdb_prepared_statement stmt = nullptr;
            if (duckdb_prepare_extracted_statement(conn, extracted, i, &stmt) == DuckDBError) {
                const char* err = duckdb_prepare_error(stmt);
                std::string error_message = ExplainExternalAccessError(err ? err : "(no detail)");
                duckdb_destroy_prepare(&stmt);
                DatabaseHealth::NoteDatabaseError(error_message);
                throw std::runtime_error("Query execution failed" + context_msg + ": " + error_message);
            }
            try {
                const bool last = i + 1 == count;
                executePrepared(stmt, last ? context : prelude_context, last);
            } catch (...) {
                duckdb_destroy_prepare(&stmt);
                throw;
            }
            keepForStreamOrDestroy(stmt);
        }
    } catch (...) {
        duckdb_destroy_extracted(&extracted);
        throw;
    }
    duckdb_destroy_extracted(&extracted);
    return true;
}

namespace {

// W3.1 PR B helper. Binds a single PreparedValue at 1-indexed `pos` and
// throws on DuckDB error so the caller can guarantee the statement is
// destroyed in the surrounding RAII scope.
void bindOne(duckdb_prepared_statement stmt,
             idx_t pos,
             const PreparedValue& v,
             const PreparedBindingSpec& spec) {
    duckdb_state st = DuckDBSuccess;
    switch (v.kind) {
        case PreparedValue::Kind::Null:
            st = duckdb_bind_null(stmt, pos);
            break;
        case PreparedValue::Kind::Int64:
            st = duckdb_bind_int64(stmt, pos, v.int64_value);
            break;
        case PreparedValue::Kind::Double:
            st = duckdb_bind_double(stmt, pos, v.double_value);
            break;
        case PreparedValue::Kind::Bool:
            st = duckdb_bind_boolean(stmt, pos, v.bool_value);
            break;
        case PreparedValue::Kind::Date: {
            duckdb_date_struct ds;
            ds.year  = v.year;
            ds.month = v.month;
            ds.day   = v.day;
            duckdb_date d = duckdb_to_date(ds);
            st = duckdb_bind_date(stmt, pos, d);
            break;
        }
        case PreparedValue::Kind::Time: {
            duckdb_time_struct ts;
            ts.hour   = v.hour;
            ts.min    = v.minute;
            ts.sec    = v.second;
            ts.micros = v.micros;
            duckdb_time t = duckdb_to_time(ts);
            st = duckdb_bind_time(stmt, pos, t);
            break;
        }
        case PreparedValue::Kind::Varchar:
            // Use the length-aware variant so embedded NUL bytes survive
            // and are preserved as part of the bound value. The C-string
            // form would silently truncate `alice\0 OR 1=1` to `alice`,
            // letting an attacker smuggle a shorter value past length
            // validators.
            st = duckdb_bind_varchar_length(stmt, pos, v.varchar.data(), v.varchar.size());
            break;
    }
    if (st == DuckDBError) {
        throw std::runtime_error(
            "Failed to bind parameter '" + spec.field_name +
            "' at position " + std::to_string(pos));
    }
}

} // namespace

void QueryExecutor::executeWithBindings(const std::string& sql,
                                        const std::vector<PreparedBindingSpec>& bindings,
                                        const std::map<std::string, std::string>& values,
                                        const std::string& context, bool streaming) {
    HttpRequestAttributionGuard attribute_http(conn);   // see execute(); covers the prepare too
    if (borrowed_) {
        if (duckdb_prepared_statement cached = cachedPrepare(sql)) {
            duckdb_clear_bindings(cached);
            PreparedValueConverter converter;
            for (const auto& spec : bindings) {
                auto it = values.find(spec.field_name);
                const bool present = it != values.end() || spec.absent_as_empty;
                const std::string empty;
                const std::string& raw = it != values.end() ? it->second : empty;
                auto outcome = converter.convert(spec.type, raw, present);
                if (!outcome.ok) {
                    throw BadRequestError(
                        "Invalid value for parameter '" + spec.field_name + "': " + outcome.error);
                }
                bindOne(cached, spec.position + 1, outcome.value, spec);
            }
            executePrepared(cached, context, streaming);
            return;
        }
        t_pooled.dirty = true;
    }
    duckdb_prepared_statement stmt = nullptr;
    if (duckdb_prepare(conn, sql.c_str(), &stmt) == DuckDBError) {
        const char* err = duckdb_prepare_error(stmt);
        std::string err_str = err ? err : "(no detail)";
        duckdb_destroy_prepare(&stmt);
        DatabaseHealth::NoteDatabaseError(err_str);
        std::string context_msg = context.empty() ? "" : " during " + context;
        throw std::runtime_error("Prepare failed" + context_msg + ": " + err_str);
    }

    try {
        PreparedValueConverter converter;
        for (const auto& spec : bindings) {
            auto it = values.find(spec.field_name);
            const bool present = it != values.end() || spec.absent_as_empty;
            const std::string empty;
            const std::string& raw = it != values.end() ? it->second : empty;
            auto outcome = converter.convert(spec.type, raw, present);
            if (!outcome.ok) {
                // CLIENT-input failure: the value supplied for a typed
                // request param cannot be converted to its declared SQL
                // type. RequestHandler maps BadRequestError to HTTP 400.
                throw BadRequestError(
                    "Invalid value for parameter '" + spec.field_name + "': " + outcome.error);
            }
            // DuckDB parameter indexes are 1-based.
            bindOne(stmt, spec.position + 1, outcome.value, spec);
        }
        executePrepared(stmt, context, streaming);
    } catch (...) {
        duckdb_destroy_prepare(&stmt);
        throw;
    }
    keepForStreamOrDestroy(stmt);
}

crow::json::wvalue QueryExecutor::toJson(idx_t max_rows, bool* more, idx_t exclude_trailing_cols,
                                         std::optional<int64_t>* captured_trailing_int64) const {
    if (!has_result) {
        throw std::runtime_error("No result available - execute query first");
    }

    return QueryResult::convertResultToJson(result, max_rows, more, exclude_trailing_cols, captured_trailing_int64);
}

// ------------------------------------------------------------------------------------------------
std::string QueryResult::formatDouble(double value) {
    if (!std::isfinite(value)) {
        return "null";   // what crow emits; JSON has no NaN/Infinity
    }
    // fmt's "{}" is the shortest round-trip form (Dragonbox). Not std::to_chars:
    // libc++ ships floating-point to_chars only from macOS 13.3.
    std::string text = fmt::format("{}", value);
    if (text.find_first_of(".eE") == std::string::npos) {
        text += ".0";
    }
    return text;
}

std::string QueryResult::normaliseNumberText(const std::string& text) {
    if (text.find_first_of(".eE") == std::string::npos) {
        return text;   // an integer, exact already
    }
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0') {
        return text;
    }
    return formatDouble(value);
}

namespace {

void appendJson(const crow::json::wvalue& value, std::string& out, const std::vector<std::string>* row_keys,
                bool inside_top_list) {
    switch (value.t()) {
        case crow::json::type::Number:
            out += QueryResult::normaliseNumberText(value.dump());
            return;
        case crow::json::type::List: {
            out += '[';
            for (std::size_t i = 0; i < value.size(); ++i) {
                if (i > 0) {
                    out += ',';
                }
                appendJson(value[static_cast<unsigned>(i)], out, row_keys, true);
            }
            out += ']';
            return;
        }
        case crow::json::type::Object: {
            std::vector<std::string> keys = value.keys();
            // A result row: its columns in SELECT order. Only when the row has
            // exactly those keys, so a nested struct is never reordered by them.
            if (inside_top_list && row_keys != nullptr && row_keys->size() == keys.size()) {
                bool all_present = true;
                for (const auto& key : *row_keys) {
                    if (value.count(key) == 0) {
                        all_present = false;
                        break;
                    }
                }
                if (all_present) {
                    keys = *row_keys;
                }
            }
            out += '{';
            bool first = true;
            for (const auto& key : keys) {
                if (!first) {
                    out += ',';
                }
                first = false;
                out += '"';
                crow::json::escape(key, out);
                out += "\":";
                appendJson(value[key], out, nullptr, false);
            }
            out += '}';
            return;
        }
        default:
            out += value.dump();
            return;
    }
}

} // namespace

std::string QueryResult::dumpJson(const crow::json::wvalue& value, const std::vector<std::string>* row_keys) {
    std::string out;
    appendJson(value, out, row_keys, false);
    return out;
}

std::string QueryResult::dumpData() const {
    if (streamed) {
        return streamed_json.empty() ? std::string("[]") : streamed_json;
    }
    return dumpJson(data, columns.empty() ? nullptr : &columns);
}

namespace {

// How a column is written by the direct JSON row writer. Decided once per result from the
// column's logical type, not per cell. FALLBACK cells go through convertVectorEntryToJson and
// appendJson, so every type keeps exactly the text it had.
enum class CellKind { BOOL, I8, I16, I32, I64, U8, U16, U32, U64, DOUBLE, VARCHAR, DATE, TS, FALLBACK };

CellKind cellKindOf(duckdb_result& result, idx_t col) {
    duckdb_logical_type type = duckdb_column_logical_type(&result, col);
    const duckdb_type id = duckdb_get_type_id(type);
    bool json_alias = false;
    if (id == DUCKDB_TYPE_VARCHAR) {
        DuckDBString alias(duckdb_logical_type_get_alias(type));
        json_alias = !alias.is_null() && std::string(alias.get()) == "JSON";
    }
    duckdb_destroy_logical_type(&type);
    switch (id) {
        case DUCKDB_TYPE_BOOLEAN:   return CellKind::BOOL;
        case DUCKDB_TYPE_TINYINT:   return CellKind::I8;
        case DUCKDB_TYPE_SMALLINT:  return CellKind::I16;
        case DUCKDB_TYPE_INTEGER:   return CellKind::I32;
        case DUCKDB_TYPE_BIGINT:    return CellKind::I64;
        case DUCKDB_TYPE_UTINYINT:  return CellKind::U8;
        case DUCKDB_TYPE_USMALLINT: return CellKind::U16;
        case DUCKDB_TYPE_UINTEGER:  return CellKind::U32;
        case DUCKDB_TYPE_UBIGINT:   return CellKind::U64;
        case DUCKDB_TYPE_DOUBLE:    return CellKind::DOUBLE;
        case DUCKDB_TYPE_VARCHAR:   return json_alias ? CellKind::FALLBACK : CellKind::VARCHAR;
        case DUCKDB_TYPE_DATE:      return CellKind::DATE;
        case DUCKDB_TYPE_TIMESTAMP:
        case DUCKDB_TYPE_TIMESTAMP_TZ:
        case DUCKDB_TYPE_TIMESTAMP_S:
        case DUCKDB_TYPE_TIMESTAMP_MS:
        case DUCKDB_TYPE_TIMESTAMP_NS:
            return CellKind::TS;
        default:
            return CellKind::FALLBACK;
    }
}

template <class T>
void appendInt(T value, std::string& out) {
    char buf[24];
    const auto res = std::to_chars(buf, buf + sizeof(buf), value);
    out.append(buf, res.ptr);
}

// A DOUBLE as the wvalue path prints it: crow's "%.21g" (trailing zeros trimmed), then
// normaliseNumberText. That is formatDouble() for a value with a fraction, the integer digits
// for an integral one; the exponent forms crow can mangle are left to the wvalue path.
bool appendDoubleFast(double value, std::string& out) {
    if (!std::isfinite(value)) {
        return false;
    }
    const double magnitude = std::fabs(value);
    if (magnitude >= 1e21 || (magnitude != 0.0 && magnitude < 1e-4)) {
        return false;
    }
    if (value == std::trunc(value)) {
        if (magnitude < 9.0e18) {
            if (value == 0.0 && std::signbit(value)) {
                out += "-0";
                return true;
            }
            appendInt(static_cast<std::int64_t>(value), out);
            return true;
        }
        fmt::format_to(std::back_inserter(out), "{:.0f}", value);
        return true;
    }
    out += QueryResult::formatDouble(value);
    return true;
}

// crow::json::escape for a (pointer, length) string, appending unescaped runs in one go.
void appendEscaped(const char* s, idx_t n, std::string& out) {
    idx_t run = 0;
    for (idx_t i = 0; i < n; ++i) {
        const char c = s[i];
        const char* rep = nullptr;
        switch (c) {
            case '"': rep = "\\\""; break;
            case '\\': rep = "\\\\"; break;
            case '\n': rep = "\\n"; break;
            case '\b': rep = "\\b"; break;
            case '\f': rep = "\\f"; break;
            case '\r': rep = "\\r"; break;
            case '\t': rep = "\\t"; break;
            default:
                if (c >= 0 && c < 0x20) {
                    out.append(s + run, i - run);
                    static const char* hex = "0123456789abcdef";
                    out += "\\u00";
                    out += hex[(c / 16) & 0xf];
                    out += hex[(c % 16) & 0xf];
                    run = i + 1;
                }
                continue;
        }
        out.append(s + run, i - run);
        out += rep;
        run = i + 1;
    }
    out.append(s + run, n - run);
}

}  // namespace

namespace {

// The next chunk of `result`, NULL at its end. A streaming result reports a failure (a cast
// error in row 5M, an interrupt) only here, as a NULL chunk with an error set.
duckdb_data_chunk FetchChunk(duckdb_result& result) {
    duckdb_data_chunk chunk = duckdb_fetch_chunk(result);
    if (chunk == NULL) {
        if (const char* err = duckdb_result_error(&result)) {
            std::string error_message = ExplainExternalAccessError(err);
            DatabaseHealth::NoteDatabaseError(error_message);
            throw std::runtime_error("Query execution failed while reading the result: " + error_message);
        }
    }
    return chunk;
}

// Hands `deliver(chunk, rows, delivered_before)` the rows of each chunk until `max_rows` rows
// went out, then stops fetching. `more`: whether a row past `max_rows` exists - the rest of the
// last chunk, else one more fetch (B3: a row cap reads max_rows + 1 rows, not the result).
inline void CaptureTrailingBigintFromChunk(const duckdb_result& result, duckdb_data_chunk chunk,
                                           idx_t col_idx, std::optional<int64_t>* out) {
    if (out == nullptr || out->has_value() || col_idx >= duckdb_column_count(const_cast<duckdb_result*>(&result))) {
        return;
    }
    if (duckdb_data_chunk_get_size(chunk) == 0) {
        return;
    }
    duckdb_vector vec = duckdb_data_chunk_get_vector(chunk, col_idx);
    uint64_t* validity = duckdb_vector_get_validity(vec);
    if (!duckdb_validity_row_is_valid(validity, 0)) {
        return;
    }
    if (duckdb_column_type(const_cast<duckdb_result*>(&result), col_idx) == DUCKDB_TYPE_BIGINT) {
        const auto* ints = static_cast<const int64_t*>(duckdb_vector_get_data(vec));
        *out = ints[0];
    }
}

template <class Deliver>
idx_t DriveChunks(duckdb_result& result, idx_t max_rows, bool* more, Deliver&& deliver,
                  idx_t capture_col_idx = static_cast<idx_t>(-1),
                  std::optional<int64_t>* out_captured_int64 = nullptr) {
    idx_t delivered = 0;
    bool past = false;
    while (delivered < max_rows) {
        duckdb_data_chunk chunk = FetchChunk(result);
        if (chunk == NULL) {
            break;
        }
        const idx_t size = duckdb_data_chunk_get_size(chunk);
        if (delivered == 0 && out_captured_int64 != nullptr) {
            CaptureTrailingBigintFromChunk(result, chunk, capture_col_idx, out_captured_int64);
        }
        const idx_t take = std::min<idx_t>(size, max_rows - delivered);
        if (take > 0) {
            deliver(chunk, take, delivered);
        }
        delivered += take;
        past = take < size;
        duckdb_destroy_data_chunk(&chunk);
    }
    if (more != nullptr) {
        while (!past && delivered >= max_rows) {
            duckdb_data_chunk chunk = FetchChunk(result);
            if (chunk == NULL) {
                break;
            }
            past = duckdb_data_chunk_get_size(chunk) > 0;
            duckdb_destroy_data_chunk(&chunk);
        }
        *more = past;
    }
    return delivered;
}

}  // namespace

idx_t QueryResult::streamResultAsJsonText(const duckdb_result& const_result, const std::vector<std::string>& names,
                                          idx_t max_rows, std::string& out, bool* more,
                                          std::optional<int64_t>* captured_trailing_int64) {
    auto& result = const_cast<duckdb_result&>(const_result);
    const idx_t cols = names.size();
    std::vector<CellKind> kinds(cols);
    std::vector<duckdb_type> ts_types(cols, DUCKDB_TYPE_INVALID);
    std::vector<std::string> prefixes(cols);
    for (idx_t c = 0; c < cols; ++c) {
        kinds[c] = cellKindOf(result, c);
        ts_types[c] = duckdb_column_type(&result, c);
        prefixes[c] = c == 0 ? "{\"" : ",\"";
        crow::json::escape(names[c], prefixes[c]);
        prefixes[c] += "\":";
    }
    std::vector<duckdb_vector> vectors(cols);
    std::vector<const void*> data(cols);
    std::vector<uint64_t*> validity(cols);

    return DriveChunks(result, max_rows, more, [&](duckdb_data_chunk chunk, idx_t row_count, idx_t before) {
        for (idx_t c = 0; c < cols; ++c) {
            vectors[c] = duckdb_data_chunk_get_vector(chunk, c);
            data[c] = duckdb_vector_get_data(vectors[c]);
            validity[c] = duckdb_vector_get_validity(vectors[c]);
        }
        for (idx_t row = 0; row < row_count; row++) {
            if (before + row > 0) {
                out += ',';
            }
            for (idx_t c = 0; c < cols; ++c) {
                out += prefixes[c];
                const CellKind kind = kinds[c];
                if (kind == CellKind::FALLBACK) {
                    appendJson(convertVectorEntryToJson(vectors[c], row), out, nullptr, false);
                    continue;
                }
                if (!duckdb_validity_row_is_valid(validity[c], row)) {
                    out += "null";
                    continue;
                }
                switch (kind) {
                    case CellKind::BOOL:
                        out += static_cast<const bool*>(data[c])[row] ? "true" : "false";
                        break;
                    case CellKind::I8:  appendInt<std::int64_t>(static_cast<const std::int8_t*>(data[c])[row], out); break;
                    case CellKind::I16: appendInt<std::int64_t>(static_cast<const std::int16_t*>(data[c])[row], out); break;
                    case CellKind::I32: appendInt<std::int64_t>(static_cast<const std::int32_t*>(data[c])[row], out); break;
                    case CellKind::I64: appendInt<std::int64_t>(static_cast<const std::int64_t*>(data[c])[row], out); break;
                    case CellKind::U8:  appendInt<std::uint64_t>(static_cast<const std::uint8_t*>(data[c])[row], out); break;
                    case CellKind::U16: appendInt<std::uint64_t>(static_cast<const std::uint16_t*>(data[c])[row], out); break;
                    case CellKind::U32: appendInt<std::uint64_t>(static_cast<const std::uint32_t*>(data[c])[row], out); break;
                    case CellKind::U64: appendInt<std::uint64_t>(static_cast<const std::uint64_t*>(data[c])[row], out); break;
                    case CellKind::DOUBLE:
                        if (!appendDoubleFast(static_cast<const double*>(data[c])[row], out)) {
                            appendJson(convertVectorEntryToJson(vectors[c], row), out, nullptr, false);
                        }
                        break;
                    case CellKind::VARCHAR: {
                        const auto& s = static_cast<const duckdb_string_t*>(data[c])[row];
                        const bool inl = duckdb_string_is_inlined(s);
                        out += '"';
                        appendEscaped(inl ? s.value.inlined.inlined : s.value.pointer.ptr,
                                      inl ? s.value.inlined.length : s.value.pointer.length, out);
                        out += '"';
                        break;
                    }
                    case CellKind::DATE: {
                        const auto date = duckdb_from_date(static_cast<const duckdb_date*>(data[c])[row]);
                        fmt::format_to(std::back_inserter(out), "\"{:04d}-{:02d}-{:02d}\"", date.year, date.month,
                                       date.day);
                        break;
                    }
                    case CellKind::TS: {
                        const std::int64_t raw = static_cast<const std::int64_t*>(data[c])[row];
                        if (raw == std::numeric_limits<std::int64_t>::max() ||
                            raw == -std::numeric_limits<std::int64_t>::max()) {
                            out += raw > 0 ? "\"infinity\"" : "\"-infinity\"";
                            break;
                        }
                        const duckdb_type tid = ts_types[c];
                        std::int64_t micros = raw;
                        std::int64_t nanos = -1;
                        if (tid == DUCKDB_TYPE_TIMESTAMP_S) {
                            micros = raw * 1000000;
                        } else if (tid == DUCKDB_TYPE_TIMESTAMP_MS) {
                            micros = raw * 1000;
                        } else if (tid == DUCKDB_TYPE_TIMESTAMP_NS) {
                            micros = raw / 1000;
                            nanos = raw % 1000;
                            if (nanos < 0) {
                                nanos += 1000;
                                micros -= 1;
                            }
                        }
                        duckdb_timestamp tsv;
                        tsv.micros = micros;
                        const auto ts = duckdb_from_timestamp(tsv);
                        const char* zone = tid == DUCKDB_TYPE_TIMESTAMP_TZ ? "Z" : "";
                        if (nanos >= 0) {
                            fmt::format_to(std::back_inserter(out),
                                           "\"{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}.{:06d}{:03d}{}\"",
                                           ts.date.year, ts.date.month, ts.date.day, ts.time.hour, ts.time.min,
                                           ts.time.sec, ts.time.micros, nanos, zone);
                        } else {
                            fmt::format_to(std::back_inserter(out),
                                           "\"{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}.{:06d}{}\"",
                                           ts.date.year, ts.date.month, ts.date.day, ts.time.hour, ts.time.min,
                                           ts.time.sec, ts.time.micros, zone);
                        }
                        break;
                    }
                    default:
                        break;
                }
            }
            if (cols == 0) {
                out += '{';
            }
            out += '}';
        }
    }, names.size(), captured_trailing_int64);
}

idx_t QueryResult::streamResult(const duckdb_result& result, idx_t max_rows, const ResultSink& sink, bool* more,
                                idx_t exclude_trailing_cols, std::optional<int64_t>* captured_trailing_int64) {
    auto [names, types] = extractNamesAndTypes(const_cast<duckdb_result&>(result), exclude_trailing_cols);
    if (sink.begin) {
        sink.begin(names);
    }
    if (sink.json_rows != nullptr) {
        // Duplicate column names collapse in a wvalue object (its key order then differs too);
        // such a result keeps the wvalue path below.
        std::vector<std::string> sorted = names;
        std::sort(sorted.begin(), sorted.end());
        if (std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end()) {
            return streamResultAsJsonText(result, names, max_rows, *sink.json_rows, more, captured_trailing_int64);
        }
        return DriveChunks(const_cast<duckdb_result&>(result), max_rows, more,
                           [&](duckdb_data_chunk chunk, idx_t row_count, idx_t before) {
            for (idx_t row_idx = 0; row_idx < row_count; row_idx++) {
                crow::json::wvalue row;
                for (idx_t col_idx = 0; col_idx < names.size(); col_idx++) {
                    auto vector = duckdb_data_chunk_get_vector(chunk, col_idx);
                    row[names[col_idx]] = convertVectorEntryToJson(vector, row_idx);
                }
                if (before + row_idx > 0) {
                    *sink.json_rows += ',';
                }
                appendRow(row, names, *sink.json_rows);
            }
        }, names.size(), captured_trailing_int64);
    }
    return DriveChunks(const_cast<duckdb_result&>(result), max_rows, more,
                       [&](duckdb_data_chunk chunk, idx_t row_count, idx_t) {
        for (idx_t row_idx = 0; row_idx < row_count; row_idx++) {
            crow::json::wvalue row;
            for (idx_t col_idx = 0; col_idx < names.size(); col_idx++) {
                auto vector = duckdb_data_chunk_get_vector(chunk, col_idx);
                row[names[col_idx]] = convertVectorEntryToJson(vector, row_idx);
            }
            sink.row(row);
        }
    }, names.size(), captured_trailing_int64);
}

void QueryResult::appendRow(const crow::json::wvalue& row, const std::vector<std::string>& columns, std::string& out) {
    appendJson(row, out, columns.empty() ? nullptr : &columns, true);
}

crow::json::wvalue QueryResult::convertResultToJson(const duckdb_result& result, idx_t max_rows, bool* more,
                                                     idx_t exclude_trailing_cols,
                                                     std::optional<int64_t>* captured_trailing_int64) {
    auto [names, types] = extractNamesAndTypes(const_cast<duckdb_result&>(result), exclude_trailing_cols);

    std::vector<crow::json::wvalue> rows;
    DriveChunks(const_cast<duckdb_result&>(result), max_rows, more,
                [&](duckdb_data_chunk chunk, idx_t row_count, idx_t) {
        for (idx_t row_idx = 0; row_idx < row_count; row_idx++) {
            crow::json::wvalue row;
            for (idx_t col_idx = 0; col_idx < names.size(); col_idx++) {
                row[names[col_idx]] = convertVectorEntryToJson(duckdb_data_chunk_get_vector(chunk, col_idx), row_idx);
            }
            rows.push_back(std::move(row));
        }
    }, names.size(), captured_trailing_int64);
    crow::json::wvalue out;
    out = std::move(rows);   // crow has no list&& constructor; the copying one deep-copied every row
    return out;
}

std::tuple<std::vector<std::string>, std::vector<duckdb_type>> QueryResult::extractNamesAndTypes(
    duckdb_result& result, idx_t exclude_trailing_cols) {
    std::vector<std::string> names;
    std::vector<duckdb_type> types;
    const idx_t total = duckdb_column_count(&result);
    const idx_t count = total > exclude_trailing_cols ? total - exclude_trailing_cols : 0;
    for (idx_t i = 0; i < count; i++) {
        names.push_back(std::string(duckdb_column_name(&result, i)));
        types.push_back(duckdb_column_type(&result, i));
    }
    return std::make_tuple(names, types);
}

std::vector<crow::json::wvalue> QueryResult::convertChunkToJson(const std::vector<std::string> &names, duckdb_data_chunk chunk) {
        std::vector<crow::json::wvalue> result;
    idx_t row_count = duckdb_data_chunk_get_size(chunk);
    
    for (idx_t row_idx = 0; row_idx < row_count; row_idx++) {
        crow::json::wvalue row;
        for (idx_t col_idx = 0; col_idx < names.size(); col_idx++) {
            auto vector = duckdb_data_chunk_get_vector(chunk, col_idx);
            row[names[col_idx]] = convertVectorEntryToJson(vector, row_idx);
        }
        result.push_back(std::move(row));
    }

    return result;
}

crow::json::wvalue QueryResult::convertVectorEntryToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto type = duckdb_vector_get_column_type(vector);
    auto type_id = duckdb_get_type_id(type);

    // DuckDB's JSON type is a logical-type alias over VARCHAR (see
    // DuckDB's LogicalType::JSON()), so `duckdb_get_type_id` returns
    // VARCHAR for it. Detect the alias before dispatching to the VARCHAR
    // handler so JSON columns are embedded as nested JSON rather than
    // emitted as escaped strings.
    bool is_json_alias = false;
    if (type_id == DUCKDB_TYPE_VARCHAR) {
        DuckDBString alias(duckdb_logical_type_get_alias(type));
        is_json_alias = !alias.is_null() && std::string(alias.get()) == "JSON";
    }
    duckdb_destroy_logical_type(&type);

    if (is_json_alias) {
        return convertVectorJsonToJson(vector, row_idx);
    }

    switch (type_id) {
        case DUCKDB_TYPE_SQLNULL:
            return crow::json::wvalue(nullptr);
        case DUCKDB_TYPE_BOOLEAN:
            return convertVectorEntryToJson<bool>(vector, row_idx);
        case DUCKDB_TYPE_TINYINT:
            return convertVectorEntryToJson<std::int8_t>(vector, row_idx);
        case DUCKDB_TYPE_SMALLINT:
            return convertVectorEntryToJson<std::int16_t>(vector, row_idx);
        case DUCKDB_TYPE_INTEGER:
            return convertVectorEntryToJson<std::int32_t>(vector, row_idx);
        case DUCKDB_TYPE_BIGINT:
            return convertVectorEntryToJson<std::int64_t>(vector, row_idx);
        case DUCKDB_TYPE_HUGEINT:
            return convertVectorHugeintToJson(vector, row_idx);
        case DUCKDB_TYPE_FLOAT: {
            // As the double the float's shortest text denotes (0.1f -> 0.1, not
            // 0.10000000149011612). crow would print a float with "%f": six
            // decimals, so 1e-7 became 0.0.
            auto validity = duckdb_vector_get_validity(vector);
            if (!duckdb_validity_row_is_valid(validity, row_idx)) {
                return crow::json::wvalue(nullptr);
            }
            const float value = static_cast<const float*>(duckdb_vector_get_data(vector))[row_idx];
            if (!std::isfinite(value)) {
                return crow::json::wvalue(static_cast<double>(value));
            }
            return crow::json::wvalue(std::strtod(fmt::format("{}", value).c_str(), nullptr));
        }
        case DUCKDB_TYPE_DOUBLE:
            return convertVectorEntryToJson<double>(vector, row_idx);
        case DUCKDB_TYPE_VARCHAR:
            return convertVectorVarcharToJson(vector, row_idx);
        case DUCKDB_TYPE_DECIMAL:
            return convertVectorDecimalToJson(vector, row_idx);
        case DUCKDB_TYPE_TIMESTAMP:
            return convertVectorTimestampToJson(vector, row_idx);
        case DUCKDB_TYPE_INTERVAL:
            return convertVectorIntervalToJson(vector, row_idx);
        case DUCKDB_TYPE_DATE:
            return convertVectorDateToJson(vector, row_idx);
        case DUCKDB_TYPE_TIME:
            return convertVectorTimeToJson(vector, row_idx);
        case DUCKDB_TYPE_ENUM:
            return convertVectorEnumToJson(vector, row_idx);
        case DUCKDB_TYPE_LIST:
            return convertVectorListToJson(vector, row_idx);
        case DUCKDB_TYPE_STRUCT:
            return convertVectorStructToJson(vector, row_idx);
        case DUCKDB_TYPE_TIMESTAMP_TZ:
            return convertVectorTimestampToJson(vector, row_idx);  // Treat as regular timestamp
        case DUCKDB_TYPE_TIMESTAMP_S:
            return convertVectorTimestampToJson(vector, row_idx);  // Treat as regular timestamp
        case DUCKDB_TYPE_TIMESTAMP_MS:
            return convertVectorTimestampToJson(vector, row_idx);  // Treat as regular timestamp
        case DUCKDB_TYPE_TIMESTAMP_NS:
            return convertVectorTimestampToJson(vector, row_idx);  // Treat as regular timestamp
        case DUCKDB_TYPE_TIME_TZ:
            return convertVectorTimeToJson(vector, row_idx);  // Treat as regular time
        case DUCKDB_TYPE_TIME_NS:
            return convertVectorTimeToJson(vector, row_idx);  // Treat as regular time
        case DUCKDB_TYPE_UTINYINT:
            return convertVectorEntryToJson<std::uint8_t>(vector, row_idx);
        case DUCKDB_TYPE_USMALLINT:
            return convertVectorEntryToJson<std::uint16_t>(vector, row_idx);
        case DUCKDB_TYPE_UINTEGER:
            return convertVectorEntryToJson<std::uint32_t>(vector, row_idx);
        case DUCKDB_TYPE_UBIGINT:
            return convertVectorEntryToJson<std::uint64_t>(vector, row_idx);
        case DUCKDB_TYPE_UHUGEINT:
            return convertVectorUhugeintToJson(vector, row_idx);
        case DUCKDB_TYPE_BLOB:
            return convertVectorBlobToJson(vector, row_idx);
        case DUCKDB_TYPE_UUID:
            return convertVectorUuidToJson(vector, row_idx);
        case DUCKDB_TYPE_BIT:
            return convertVectorBitToJson(vector, row_idx);
        case DUCKDB_TYPE_MAP:
            return convertVectorMapToJson(vector, row_idx);
        case DUCKDB_TYPE_ARRAY:
            return convertVectorArrayToJson(vector, row_idx);
        case DUCKDB_TYPE_UNION:
            return convertVectorUnionToJson(vector, row_idx);
        case DUCKDB_TYPE_BIGNUM:      // arbitrary-precision integer (VARINT)
        case DUCKDB_TYPE_VARIANT:     // dynamically-typed value
        default:                      // GEOMETRY and any future/unknown type
            // No dedicated C-API reader; use DuckDB's own value
            // stringification via the C++ fallback.
            return convertVectorValueToJson(vector, row_idx);
    }
}

crow::json::wvalue QueryResult::convertVectorVarcharToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    auto data = (duckdb_string_t *)duckdb_vector_get_data(vector);
    auto str = duckdb_string_is_inlined(data[row_idx])
             ? std::string(data[row_idx].value.inlined.inlined, data[row_idx].value.inlined.length)
             : std::string((const char*)data[row_idx].value.pointer.ptr, data[row_idx].value.pointer.length);

    return crow::json::wvalue(str);
}

crow::json::wvalue QueryResult::convertVectorJsonToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    auto data = (duckdb_string_t *)duckdb_vector_get_data(vector);
    const char* str_ptr = duckdb_string_is_inlined(data[row_idx])
                        ? data[row_idx].value.inlined.inlined
                        : (const char*)data[row_idx].value.pointer.ptr;
    const idx_t str_len = duckdb_string_is_inlined(data[row_idx])
                        ? data[row_idx].value.inlined.length
                        : data[row_idx].value.pointer.length;

    auto parsed = crow::json::load(str_ptr, str_len);
    if (!parsed) {
        // Source row contains malformed JSON; degrade to the raw string
        // rather than dropping the row or returning null. The cell stays
        // queryable, just as a string.
        return crow::json::wvalue(std::string(str_ptr, str_len));
    }
    return crow::json::wvalue(parsed);
}

crow::json::wvalue QueryResult::convertVectorDecimalToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);

    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    auto data = (void *)duckdb_vector_get_data(vector);

    auto type = duckdb_vector_get_column_type(vector);
    auto decimal_type = duckdb_decimal_internal_type(type);
    auto decimal_width = duckdb_decimal_width(type);
    auto decimal_scale = duckdb_decimal_scale(type);
    duckdb_destroy_logical_type(&type);
    auto hugeint = duckdb_hugeint {0, 0};

    switch (decimal_type) {
        case DUCKDB_TYPE_HUGEINT:
            hugeint = ((duckdb_hugeint *)data)[row_idx];
            break;
        case DUCKDB_TYPE_SMALLINT:
            hugeint = convertIntegerToHugeint<std::int16_t>(((int16_t *)data)[row_idx]);
            break;
        case DUCKDB_TYPE_INTEGER:
            hugeint = convertIntegerToHugeint<std::int32_t>(((int32_t *)data)[row_idx]);
            break;
        case DUCKDB_TYPE_BIGINT:
            hugeint = convertIntegerToHugeint<std::int64_t>(((int64_t *)data)[row_idx]);
            break;
        default:
            CROW_LOG_WARNING << "Unknown internal type for decimal: " << decimal_type;
            return crow::json::wvalue(nullptr);
    }

    auto decimal = duckdb_decimal {decimal_width, decimal_scale, hugeint};
    return decimalToJson(decimal);
}

VaryingJsonTypes QueryExecutor::varyingJsonTypes(idx_t exclude_trailing_cols) const {
    VaryingJsonTypes out;
    auto* res = const_cast<duckdb_result*>(&result);
    const idx_t total = columnCount();
    const idx_t count = total > exclude_trailing_cols ? total - exclude_trailing_cols : 0;
    for (idx_t col = 0; col < count; ++col) {
        duckdb_logical_type type = duckdb_column_logical_type(res, col);
        const std::string name = duckdb_column_name(res, col);
        switch (duckdb_get_type_id(type)) {
            case DUCKDB_TYPE_VARIANT:
                out[name] = {};
                break;
            case DUCKDB_TYPE_VARCHAR: {
                DuckDBString alias(duckdb_logical_type_get_alias(type));
                if (!alias.is_null() && std::string(alias.get()) == "JSON") {
                    out[name] = {};
                }
                break;
            }
            case DUCKDB_TYPE_DECIMAL: {
                // decimalToJson: a value with too many digits goes out as a string.
                const auto width = duckdb_decimal_width(type);
                if (width > 18 || (width > 15 && duckdb_decimal_scale(type) > 0)) {
                    out[name] = {"number", "string"};
                }
                break;
            }
            default:
                break;
        }
        duckdb_destroy_logical_type(&type);
    }
    return out;
}

crow::json::wvalue QueryResult::decimalToJson(const duckdb_decimal& decimal) {
    // A DECIMAL is exact; going through `double` and crow's "%.21g" made
    // 7790.62 come out as 7790.61999999999989086. The JSON text is built from
    // DuckDB's own exact rendering of the value instead.
    auto value = duckdb_create_decimal(decimal);
    DuckDBString rendered(duckdb_value_to_string(value));
    duckdb_destroy_value(&value);
    const std::string text = rendered.to_string();

    std::size_t integer_digits = 0;
    bool seen_point = false;
    bool leading = true;
    for (const char c : text) {
        if (c == '.') {
            seen_point = true;
        } else if (c >= '0' && c <= '9' && !seen_point) {
            if (leading && c == '0') {
                continue;
            }
            leading = false;
            ++integer_digits;
        }
    }

    if (decimal.scale == 0 && integer_digits <= 18) {
        // An integer-valued decimal: emitted as an exact JSON integer.
        return crow::json::wvalue(static_cast<std::int64_t>(std::stoll(text)));
    }
    // A JSON number built from the exact text. crow prints such a number with
    // "%f" (six decimals, trailing zeros trimmed), which reproduces the text
    // exactly while it has at most six decimals and the six-decimal rendering
    // stays within double's 15 exact significant digits.
    if (decimal.scale <= 6 && integer_digits + 6 <= 15) {
        auto parsed = crow::json::load(text);
        if (parsed) {
            return crow::json::wvalue(parsed);
        }
    }
    // A double reproduces the decimal text exactly while the value has at most
    // 15 significant digits, and the response writer (normaliseNumberText)
    // then prints the shortest round-trip form, which is that text without
    // trailing zeros.
    if (integer_digits + static_cast<std::size_t>(decimal.scale) <= 15) {
        return crow::json::wvalue(duckdb_decimal_to_double(decimal));
    }
    // Wider than a double holds (more than 15 significant digits - e.g.
    // DECIMAL(38,9), or any scale beyond what remains of the 15): crow's
    // wvalue has no raw number token, and a double would print the NEAREST
    // double (12345678901234567890.123456789 became 12345678901234567168). The
    // exact text goes out as a JSON STRING instead: the column's JSON type
    // changes, for these values only, in exchange for never altering a digit.
    // Documented in docs/spec/components/query-execution.md.
    return crow::json::wvalue(text);
}

crow::json::wvalue QueryResult::convertVectorTimestampToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    // Every TIMESTAMP variant is an int64 count, but of a different unit.
    // They were all decoded as microseconds - TIMESTAMP_S and _MS came out
    // near 1970 - and printed to milliseconds, dropping the microseconds of
    // a plain TIMESTAMP.
    auto type = duckdb_vector_get_column_type(vector);
    const auto type_id = duckdb_get_type_id(type);
    duckdb_destroy_logical_type(&type);

    const std::int64_t raw = static_cast<const std::int64_t *>(duckdb_vector_get_data(vector))[row_idx];
    // DuckDB's +/-infinity are +/-INT64_MAX in every unit; test before the
    // unit conversion below can overflow them.
    if (raw == std::numeric_limits<std::int64_t>::max() || raw == -std::numeric_limits<std::int64_t>::max()) {
        return crow::json::wvalue(raw > 0 ? std::string("infinity") : std::string("-infinity"));
    }
    std::int64_t micros = raw;
    std::int64_t sub_micro_nanos = -1;   // >= 0 only for TIMESTAMP_NS
    switch (type_id) {
        case DUCKDB_TYPE_TIMESTAMP_S:
            micros = raw * 1000000;
            break;
        case DUCKDB_TYPE_TIMESTAMP_MS:
            micros = raw * 1000;
            break;
        case DUCKDB_TYPE_TIMESTAMP_NS: {
            // Floor division, so pre-1970 instants keep a non-negative remainder.
            micros = raw / 1000;
            sub_micro_nanos = raw % 1000;
            if (sub_micro_nanos < 0) {
                sub_micro_nanos += 1000;
                micros -= 1;
            }
            break;
        }
        default:
            break;
    }

    duckdb_timestamp ts_value;
    ts_value.micros = micros;
    auto ts = duckdb_from_timestamp(ts_value);

    // ISO 8601 with the full stored precision: microseconds, or nanoseconds
    // for TIMESTAMP_NS. Only TIMESTAMPTZ is an instant (stored as UTC) and
    // carries the `Z`; a plain TIMESTAMP is a wall-clock value with no zone,
    // and a `Z` on it told every client it was UTC.
    const char* zone = type_id == DUCKDB_TYPE_TIMESTAMP_TZ ? "Z" : "";
    if (sub_micro_nanos >= 0) {
        return crow::json::wvalue(fmt::format("{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}.{:06d}{:03d}{}",
                                              ts.date.year, ts.date.month, ts.date.day, ts.time.hour,
                                              ts.time.min, ts.time.sec, ts.time.micros, sub_micro_nanos, zone));
    }
    return crow::json::wvalue(fmt::format("{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}.{:06d}{}",
                                          ts.date.year, ts.date.month, ts.date.day, ts.time.hour,
                                          ts.time.min, ts.time.sec, ts.time.micros, zone));
}

crow::json::wvalue QueryResult::convertVectorDateToJson(const duckdb_vector &vector, const idx_t row_idx) {
    if (!duckdb_validity_row_is_valid(duckdb_vector_get_validity(vector), row_idx)) {
        return crow::json::wvalue(nullptr);   // the slot holds whatever was there: never read it
    }
    auto data = (duckdb_date *)duckdb_vector_get_data(vector);
    auto date = duckdb_from_date(data[row_idx]);

    std::string iso_8601 = fmt::format("{:04d}-{:02d}-{:02d}", date.year, date.month, date.day);
    return crow::json::wvalue(iso_8601);
}

crow::json::wvalue QueryResult::convertVectorTimeToJson(const duckdb_vector &vector, const idx_t row_idx) {
    if (!duckdb_validity_row_is_valid(duckdb_vector_get_validity(vector), row_idx)) {
        return crow::json::wvalue(nullptr);
    }
    auto data = (duckdb_time *)duckdb_vector_get_data(vector);
    auto time = duckdb_from_time(data[row_idx]);

    std::string iso_8601 = fmt::format("{:02d}:{:02d}:{:02d}.{:03d}", time.hour, time.min, time.sec, time.micros / 1000);
    return crow::json::wvalue(iso_8601);
}

crow::json::wvalue QueryResult::convertVectorIntervalToJson(const duckdb_vector &vector, const idx_t row_idx) {
    if (!duckdb_validity_row_is_valid(duckdb_vector_get_validity(vector), row_idx)) {
        return crow::json::wvalue(nullptr);
    }
    auto data = (duckdb_interval *)duckdb_vector_get_data(vector);
    // DuckDB's own text ("1 year 2 months 3 days 04:00:00"), as CAST(... AS VARCHAR) gives it.
    // It printed "months:days.millis" ("00:03.144" for 3 days 04:00:00) before.
    auto value = duckdb_create_interval(data[row_idx]);
    char* text = duckdb_get_varchar(value);
    std::string str = text ? text : "";
    duckdb_free(text);
    duckdb_destroy_value(&value);
    return crow::json::wvalue(str);
}

crow::json::wvalue QueryResult::convertVectorEnumToJson(const duckdb_vector &vector, const idx_t row_idx) {
    if (!duckdb_validity_row_is_valid(duckdb_vector_get_validity(vector), row_idx)) {
        return crow::json::wvalue(nullptr);
    }
    auto type = duckdb_vector_get_column_type(vector);

    // The index is stored as UTINYINT, USMALLINT or UINTEGER depending on the dictionary size.
    // Reading it as idx_t (8 bytes) read past the vector and crashed the server.
    const void* raw = duckdb_vector_get_data(vector);
    idx_t index = 0;
    switch (duckdb_enum_internal_type(type)) {
        case DUCKDB_TYPE_UTINYINT: index = static_cast<const uint8_t*>(raw)[row_idx]; break;
        case DUCKDB_TYPE_USMALLINT: index = static_cast<const uint16_t*>(raw)[row_idx]; break;
        case DUCKDB_TYPE_UINTEGER: index = static_cast<const uint32_t*>(raw)[row_idx]; break;
        default:
            duckdb_destroy_logical_type(&type);
            return crow::json::wvalue(nullptr);
    }
    DuckDBString value_wrapper(duckdb_enum_dictionary_value(type, index));
    std::string str_val = value_wrapper.to_string();

    duckdb_destroy_logical_type(&type);
    return crow::json::wvalue(str_val);
}

crow::json::wvalue QueryResult::convertVectorUuidToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    // UUID is physically a 128-bit integer (hugeint), NOT a string — reading
    // it via the VARCHAR path dereferences garbage and crashes (issue #89).
    // Format it the way DuckDB's UUID::ToString does: flip the stored MSB
    // back, then emit the canonical 8-4-4-4-12 lowercase hex form.
    auto data = static_cast<duckdb_hugeint *>(duckdb_vector_get_data(vector));
    auto value = data[row_idx];
    uint64_t upper = static_cast<uint64_t>(value.upper) ^ (uint64_t(1) << 63);
    uint64_t lower = value.lower;

    static const char *HEX = "0123456789abcdef";
    char buf[36];
    idx_t pos = 0;
    auto byte_to_hex = [&](uint64_t byte_val) {
        buf[pos++] = HEX[(byte_val >> 4) & 0xf];
        buf[pos++] = HEX[byte_val & 0xf];
    };
    byte_to_hex((upper >> 56) & 0xFF);
    byte_to_hex((upper >> 48) & 0xFF);
    byte_to_hex((upper >> 40) & 0xFF);
    byte_to_hex((upper >> 32) & 0xFF);
    buf[pos++] = '-';
    byte_to_hex((upper >> 24) & 0xFF);
    byte_to_hex((upper >> 16) & 0xFF);
    buf[pos++] = '-';
    byte_to_hex((upper >> 8) & 0xFF);
    byte_to_hex(upper & 0xFF);
    buf[pos++] = '-';
    byte_to_hex((lower >> 56) & 0xFF);
    byte_to_hex((lower >> 48) & 0xFF);
    buf[pos++] = '-';
    byte_to_hex((lower >> 40) & 0xFF);
    byte_to_hex((lower >> 32) & 0xFF);
    byte_to_hex((lower >> 24) & 0xFF);
    byte_to_hex((lower >> 16) & 0xFF);
    byte_to_hex((lower >> 8) & 0xFF);
    byte_to_hex(lower & 0xFF);

    return crow::json::wvalue(std::string(buf, pos));
}

crow::json::wvalue QueryResult::convertVectorHugeintToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    // HUGEINT is 128-bit: reading it as int64 truncates and mis-strides for
    // multi-row chunks (issue #89). Emit the exact decimal as a JSON string so
    // values beyond 2^63 survive (JSON consumers lose precision above 2^53).
    auto data = static_cast<duckdb_hugeint *>(duckdb_vector_get_data(vector));
    auto value = duckdb_create_hugeint(data[row_idx]);
    DuckDBString str(duckdb_value_to_string(value));
    duckdb_destroy_value(&value);
    return crow::json::wvalue(str.to_string());
}

crow::json::wvalue QueryResult::convertVectorUhugeintToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    // UHUGEINT is unsigned 128-bit; emit as a decimal string for the same
    // precision reasons as HUGEINT.
    auto data = static_cast<duckdb_uhugeint *>(duckdb_vector_get_data(vector));
    auto value = duckdb_create_uhugeint(data[row_idx]);
    DuckDBString str(duckdb_value_to_string(value));
    duckdb_destroy_value(&value);
    return crow::json::wvalue(str.to_string());
}

crow::json::wvalue QueryResult::convertVectorBlobToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    // A BLOB's bytes are arbitrary binary; emitting them raw via the VARCHAR
    // path can produce invalid UTF-8 / invalid JSON. Render DuckDB's own blob
    // string form (printable bytes as-is, others as \xNN), matching to_json /
    // CAST AS VARCHAR. (duckdb_value_to_string would add a '...'::BLOB wrapper.)
    auto data = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vector));
    auto length = duckdb_string_is_inlined(data[row_idx])
                ? data[row_idx].value.inlined.length
                : data[row_idx].value.pointer.length;
    auto bytes = duckdb_string_is_inlined(data[row_idx])
               ? reinterpret_cast<const uint8_t *>(data[row_idx].value.inlined.inlined)
               : reinterpret_cast<const uint8_t *>(data[row_idx].value.pointer.ptr);

    static const char *HEX = "0123456789ABCDEF";
    std::string out;
    out.reserve(length);
    for (idx_t i = 0; i < length; i++) {
        uint8_t c = bytes[i];
        bool regular = c >= 32 && c <= 126 && c != '\\' && c != '\'' && c != '"';
        if (regular) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('\\');
            out.push_back('x');
            out.push_back(HEX[(c >> 4) & 0xF]);
            out.push_back(HEX[c & 0xF]);
        }
    }
    return crow::json::wvalue(out);
}

crow::json::wvalue QueryResult::convertVectorBitToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    // BIT is stored as its internal bitstring blob; the VARCHAR path renders
    // that raw storage (padding byte + bytes) as garbage. Round-trip through a
    // BIT value so it serializes as a "0101" string, matching to_json.
    auto data = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vector));
    auto length = duckdb_string_is_inlined(data[row_idx])
                ? data[row_idx].value.inlined.length
                : data[row_idx].value.pointer.length;
    auto bytes = duckdb_string_is_inlined(data[row_idx])
               ? reinterpret_cast<const uint8_t *>(data[row_idx].value.inlined.inlined)
               : reinterpret_cast<const uint8_t *>(data[row_idx].value.pointer.ptr);

    duckdb_bit bit { const_cast<uint8_t *>(bytes), length };
    auto value = duckdb_create_bit(bit);
    // duckdb_value_to_string renders a SQL literal for BIT since DuckDB 2.0 ('101010'::BIT);
    // duckdb_get_varchar is the plain bit string ('101010') both versions agree on.
    char* rendered = duckdb_get_varchar(value);
    std::string out = rendered ? rendered : "";
    duckdb_free(rendered);
    duckdb_destroy_value(&value);
    return crow::json::wvalue(out);
}

crow::json::wvalue QueryResult::convertVectorListToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    // A LIST column stores every row's elements back-to-back in a single child
    // vector. The per-row slice is described by the list_entry at `row_idx`
    // (offset + length); emitting the whole child vector instead would repeat
    // every other row's elements (issue #89).
    auto entries = static_cast<duckdb_list_entry *>(duckdb_vector_get_data(vector));
    auto entry = entries[row_idx];
    auto child_vector = duckdb_list_vector_get_child(vector);
    auto child_size = duckdb_list_vector_get_size(vector);

    std::vector<crow::json::wvalue> result;
    for (idx_t i = 0; i < entry.length; i++) {
        idx_t child_idx = entry.offset + i;
        if (child_idx >= child_size) {
            break;
        }
        result.push_back(convertVectorEntryToJson(child_vector, child_idx));
    }

    return crow::json::wvalue(result);
}

crow::json::wvalue QueryResult::convertVectorArrayToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    // A fixed-size ARRAY has no per-row list_entry: every row occupies a
    // constant `array_size` run in the child vector, so this row's slice
    // starts at row_idx * array_size (unlike LIST, which carries offsets).
    auto array_type = duckdb_vector_get_column_type(vector);
    auto array_size = duckdb_array_type_array_size(array_type);
    duckdb_destroy_logical_type(&array_type);

    auto child_vector = duckdb_array_vector_get_child(vector);

    std::vector<crow::json::wvalue> result;
    for (idx_t i = 0; i < array_size; i++) {
        result.push_back(convertVectorEntryToJson(child_vector, row_idx * array_size + i));
    }

    return crow::json::wvalue(result);
}

crow::json::wvalue QueryResult::convertVectorStructToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    auto struct_type = duckdb_vector_get_column_type(vector);
    auto child_size = duckdb_struct_type_child_count(struct_type);

    crow::json::wvalue result;

    for (idx_t i = 0; i < child_size; i++) {
        DuckDBString child_name_wrapper(duckdb_struct_type_child_name(struct_type, i));
        auto str_name = child_name_wrapper.to_string();

        // Each struct field is a parallel child vector; read this row's entry
        // (`row_idx`), not element 0, so multi-row results and structs nested
        // inside a list resolve the correct element (issue #89).
        auto child_vector = duckdb_struct_vector_get_child(vector, i);
        result[str_name] = convertVectorEntryToJson(child_vector, row_idx);
    }

    duckdb_destroy_logical_type(&struct_type);
    return result;
}

crow::json::wvalue QueryResult::convertVectorUnionToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    // A UNION is physically a STRUCT: child 0 is the tag (uint8_t), children
    // 1..n are the candidate members. Only the member selected by the row's
    // tag is valid, so emit just that member as {name: value} (matching
    // DuckDB's own to_json) rather than every member, which the generic
    // struct path did, exposing inactive members.
    auto union_type = duckdb_vector_get_column_type(vector);
    auto member_count = duckdb_union_type_member_count(union_type);

    auto tag_vector = duckdb_struct_vector_get_child(vector, 0);
    auto tags = static_cast<uint8_t *>(duckdb_vector_get_data(tag_vector));
    idx_t member_idx = static_cast<idx_t>(tags[row_idx]);
    if (member_idx >= member_count) {
        // Out-of-range tag should not happen for well-formed unions; fail
        // safe rather than reading past the struct children.
        duckdb_destroy_logical_type(&union_type);
        return crow::json::wvalue(nullptr);
    }

    DuckDBString member_name_wrapper(duckdb_union_type_member_name(union_type, member_idx));
    auto member_name = member_name_wrapper.to_string();
    duckdb_destroy_logical_type(&union_type);

    // Member i lives at struct child index i + 1 (the tag occupies slot 0).
    auto member_vector = duckdb_struct_vector_get_child(vector, member_idx + 1);

    crow::json::wvalue result;
    result[member_name] = convertVectorEntryToJson(member_vector, row_idx);
    return result;
}

std::string QueryResult::vectorEntryToMapKey(const duckdb_vector &vector, const idx_t row_idx) {
    auto type = duckdb_vector_get_column_type(vector);
    bool is_string = duckdb_get_type_id(type) == DUCKDB_TYPE_VARCHAR;
    duckdb_destroy_logical_type(&type);

    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return std::string();
    }

    if (is_string) {
        auto data = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vector));
        return duckdb_string_is_inlined(data[row_idx])
             ? std::string(data[row_idx].value.inlined.inlined, data[row_idx].value.inlined.length)
             : std::string(static_cast<const char *>(data[row_idx].value.pointer.ptr), data[row_idx].value.pointer.length);
    }

    // Non-string key: render the scalar and use its JSON form as the object
    // key (e.g. integer 10 -> "10"), matching DuckDB's to_json for scalar
    // keys. Strip the quotes a string-like rendering (date/UUID/etc.) adds.
    // Composite keys (STRUCT/LIST) are rare and fall back to their JSON
    // rendering rather than DuckDB's VARCHAR cast.
    auto rendered = convertVectorEntryToJson(vector, row_idx);
    auto dumped = rendered.dump();
    if (dumped.size() >= 2 && dumped.front() == '"' && dumped.back() == '"') {
        return dumped.substr(1, dumped.size() - 2);
    }
    return dumped;
}

crow::json::wvalue QueryResult::convertVectorMapToJson(const duckdb_vector &vector, const idx_t row_idx) {
    auto validity = duckdb_vector_get_validity(vector);
    if (!duckdb_validity_row_is_valid(validity, row_idx)) {
        return crow::json::wvalue(nullptr);
    }

    // A MAP is physically LIST(STRUCT(key, value)). Slice the row's entries
    // from the list child via its duckdb_list_entry, then emit a JSON object
    // {key: value} (DuckDB's own to_json shape). A non-null but empty map
    // serializes as {} rather than null.
    auto entries = static_cast<duckdb_list_entry *>(duckdb_vector_get_data(vector));
    auto entry = entries[row_idx];

    auto kv_struct = duckdb_list_vector_get_child(vector);
    auto child_size = duckdb_list_vector_get_size(vector);
    auto key_vector = duckdb_struct_vector_get_child(kv_struct, 0);
    auto value_vector = duckdb_struct_vector_get_child(kv_struct, 1);

    crow::json::wvalue result = crow::json::wvalue::empty_object();
    for (idx_t i = 0; i < entry.length; i++) {
        idx_t child_idx = entry.offset + i;
        if (child_idx >= child_size) {
            break;
        }
        result[vectorEntryToMapKey(key_vector, child_idx)] = convertVectorEntryToJson(value_vector, child_idx);
    }

    return result;
}

crow::json::wvalue QueryResult::convertVectorValueToJson(const duckdb_vector &vector, const idx_t row_idx) {
    // duckdb_vector is a reinterpret_cast of duckdb::Vector* (see the C API's
    // data_chunk-c.cpp), so we can borrow the C++ Vector to let DuckDB itself
    // produce the value's canonical string — covering BIGNUM/VARINT, GEOMETRY,
    // VARIANT and any type lacking a dedicated reader. Wrapped in try/catch so
    // an unconvertible extension value degrades to null instead of crashing.
    try {
        auto *vec = reinterpret_cast<duckdb::Vector *>(vector);
        duckdb::Value value = vec->GetValue(row_idx);
        if (value.IsNull()) {
            return crow::json::wvalue(nullptr);
        }

        // A VARIANT whose string form is already JSON (the common case for
        // JSON-derived values) is embedded as nested JSON so callers don't have
        // to parse twice. Other VARIANT renderings (DuckDB's SQL-ish form, e.g.
        // {'a': 1}) and every other fallback type are emitted as a string.
        if (value.type().id() == duckdb::LogicalTypeId::VARIANT) {
            auto str = value.ToString();
            auto parsed = crow::json::load(str);
            if (parsed) {
                return crow::json::wvalue(parsed);
            }
            return crow::json::wvalue(str);
        }

        return crow::json::wvalue(value.ToString());
    } catch (const std::exception &e) {
        CROW_LOG_WARNING << "Unable to serialize value at row " << row_idx << ": " << e.what();
        return crow::json::wvalue(nullptr);
    }
}

} // namespace flapi