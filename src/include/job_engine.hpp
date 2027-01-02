#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace flapi {

class CacheManager;
class ConfigManager;
class DatabaseManager;

enum class TriggerKind {
    Schedule,   // wire: "schedule"
    DataEvent,  // wire: "data"
    Api,        // wire: "api"
    Mcp,        // wire: "mcp"
    Manual      // wire: "manual"
};

enum class JobRunStatus {
    Queued,     // wire: "queued"
    Running,    // wire: "running"
    Succeeded,  // wire: "succeeded"
    Failed,     // wire: "failed"
    Cancelled,  // wire: "cancelled"
    Skipped     // wire: "skipped"
};

enum class ConcurrencyPolicy {
    Coalesce,   // wire: "coalesce": at most 1 running + 1 persisted pending follow-up run
    Queue,      // wire: "queue": bounded FIFO queue (global queue_depth)
    Reject      // wire: "reject": reject immediately with RejectedBusy if already running or queued
};

std::string triggerKindToString(TriggerKind kind);
std::optional<TriggerKind> parseTriggerKind(const std::string& s);
std::string jobRunStatusToString(JobRunStatus status);
std::optional<JobRunStatus> parseJobRunStatus(const std::string& s);
std::string concurrencyPolicyToString(ConcurrencyPolicy policy);
std::optional<ConcurrencyPolicy> parseConcurrencyPolicy(const std::string& s);

/// Standard 5-field UTC cron (`min hour dom month dow`):
/// Supports `*`, `*/n`, `a`, `a-b`, `a-b/n`, comma lists, and shorthands `@hourly`, `@daily`, `@weekly`.
/// Vixie semantics: ONLY literal `*` (not `*/n`) counts as wildcard for DOM/DOW union vs intersection.
/// Missed schedules during downtime or forward wall-clock jump coalesce to at most ONE fire (no misfire storm);
/// backward wall-clock jumps never re-fire an already-fired UTC minute slot.
class CronSchedule {
public:
    static std::optional<CronSchedule> parse(const std::string& expr, std::string* error_out = nullptr);
    bool matches(std::chrono::system_clock::time_point utc_tp) const;
    /// Earliest UTC minute strictly after `after_utc` that matches, bounded within 4 years.
    std::optional<std::chrono::system_clock::time_point> nextFireAfter(
        std::chrono::system_clock::time_point after_utc) const;
    const std::string& expression() const { return expr_; }

private:
    std::string expr_;
    std::uint64_t minutes_mask_ = 0;  // bits 0..59
    std::uint32_t hours_mask_ = 0;    // bits 0..23
    std::uint32_t dom_mask_ = 0;      // bits 1..31
    std::uint16_t months_mask_ = 0;   // bits 1..12
    std::uint8_t dow_mask_ = 0;       // bits 0..6 (0=Sun; 7 accepted as Sun)
    bool dom_wildcard_ = true;        // true ONLY for literal "*"
    bool dow_wildcard_ = true;        // true ONLY for literal "*"
};

struct JobTriggerConfig {
    TriggerKind kind = TriggerKind::Manual;
    // Schedule trigger: set EITHER `cron` OR `interval` ("@every 15m", "15m", "3600s"; anchored to steady_clock).
    std::string cron;
    std::string interval;
    // DataEvent trigger: canonical `catalog.schema.table` (case-insensitive) or custom event key;
    // `event` defaults to "*" (matches "cache_refreshed", "written", or custom host event).
    std::string table;
    std::string event = "*";
    int debounce_s = 0;  // 0..3600; coalesces bursts before enqueueing (capped at 1 pending debounce timer per job)
};

struct JobConfig {
    std::string id;       // ^[a-z][a-z0-9_-]{0,63}$
    std::string name;     // display name (defaults to id)
    std::string runner;   // built-in: "cache_refresh" | "sql_transform" | "compaction", or host-registered
    bool enabled = true;
    ConcurrencyPolicy concurrency_policy = ConcurrencyPolicy::Coalesce;
    int timeout_s = 300;         // 1..86400; enforced via monotonic steady_clock deadline
    int max_retries = 0;         // 0..10 (applies to Failed including timeout; NEVER to Cancelled)
    int retry_backoff_s = 5;     // 1..300; exponential backoff min(300, base * 2^(attempt-1))
    std::map<std::string, std::string> params;
    std::vector<JobTriggerConfig> triggers;
};

struct JobStepLog {
    std::string run_id;
    int step_index = 0;
    std::string step_name;
    std::string status;           // "running" | "succeeded" | "failed" | "cancelled"
    std::int64_t started_at_ms = 0;
    std::int64_t finished_at_ms = 0;
    std::string log_text;         // bounded to max_log_bytes_per_run (default 256 KiB)
};

struct JobRunRecord {
    std::string run_id;              // "jrun_" + 32 lowercase hex digits
    std::string job_id;
    std::string runner;
    std::string definition_sha256;   // SHA-256 of immutable snapshotted JobConfig at admission
    TriggerKind trigger_kind = TriggerKind::Manual;
    std::string triggered_by;        // principal | "scheduler" | "event:<table_ref>:<event>"
    std::string idempotency_key;     // optional caller-supplied key
    std::string request_fingerprint; // SHA-256 of canonical trigger payload
    std::string chain_id;            // propagated event chain correlation id
    int chain_depth = 0;             // incremented on each downstream data event (max kMaxEventChainDepth=8)
    JobRunStatus status = JobRunStatus::Queued;
    int attempt = 1;
    std::int64_t created_at_ms = 0;
    std::int64_t started_at_ms = 0;
    std::int64_t finished_at_ms = 0;
    std::int64_t next_attempt_at_ms = 0; // non-zero while waiting in delayed retry queue
    std::int64_t duration_ms = 0;
    std::optional<std::int64_t> rows_affected;
    std::string summary_json;        // bounded JSON object string (max 64 KiB)
    std::string error_message;       // redacted, bounded (max 4 KiB)
};

enum class JobTriggerOutcome {
    Accepted,             // Newly queued run
    Coalesced,            // Merged into (or created) a dedicated pending follow-up run_id
    IdempotencyReplay,    // Matching (job_id, triggered_by, idempotency_key, fingerprint) found
    IdempotencyConflict,  // Same (job_id, triggered_by, idempotency_key) with different fingerprint
    RejectedBusy,         // ConcurrencyPolicy::Reject and job already running/queued
    RejectedDisabled,     // Job exists but enabled == false
    RejectedTriggerKind,  // External Api/Mcp trigger called when job lacks matching trigger kind
    RejectedStopping,     // Engine admission closed (shutdown in progress)
    NotFound,             // Unknown job_id
    QueueFull,            // Global queue_depth full
    PersistenceFailed     // Durable SQL store failed while reserving the run
};

struct JobTriggerResult {
    JobTriggerOutcome outcome = JobTriggerOutcome::NotFound;
    std::string run_id;
    JobRunStatus status = JobRunStatus::Skipped;
    std::string message;
};

struct JobOutcome {
    bool ok = false;
    std::optional<std::int64_t> rows_affected;
    std::string summary_json;
    std::string error_message;
};

struct JobContext {
    std::string run_id;
    std::string job_id;
    std::string definition_sha256;
    std::string chain_id;
    int chain_depth = 0;
    int attempt = 1;
    TriggerKind trigger_kind = TriggerKind::Manual;
    std::string triggered_by;
    const std::map<std::string, std::string>& params;
    /// Attempt-scoped cancellation flag (reset to false on retry attempt N+1; set true on timeout or cancelRun).
    const std::atomic<bool>& cancelled;
    /// Lifetime-safe preemptive cancel hook registration:
    /// - Guarded by per-attempt mutex; if `cancelled` is ALREADY true at registration time, invokes `fn` immediately.
    /// - Engine clears the hook and waits for any in-flight interrupt call to finish BEFORE returning from step cleanup
    ///   (or runner may call `set_interrupt(nullptr)` before destroying its connection/process handle — zero UAF!).
    std::function<void(std::function<void()>)> set_interrupt;
    /// Append bounded log line(s) to current step (buffered in memory, flushed periodically & on terminal state).
    std::function<void(const std::string& step_name, const std::string& line)> append_log;
    /// Emit a downstream data event automatically carrying `(ctx.chain_id, ctx.chain_depth + 1)`.
    std::function<void(const std::string& table_ref, const std::string& event)> notify_data_event;
};

class IJobRunner {
public:
    virtual ~IJobRunner() = default;
    virtual JobOutcome run(JobContext& ctx) = 0;
};

/// Host-supplied executor for built-in `sql_transform` runner.
/// `sql` is validated as a single read-only SELECT; the host wraps it atomically into
/// `CREATE OR REPLACE TABLE <target_catalog>.<target_schema>.<target_table> AS (<sql>)`
/// under its own SQL access guard and cancellable catalog write mutex.
using SqlTransformExecutor = std::function<JobOutcome(JobContext& ctx,
                                                      const std::string& sql,
                                                      const std::string& target_catalog,
                                                      const std::string& target_schema,
                                                      const std::string& target_table)>;

/// Optional host gate asked right before each attempt starts (e.g. Outpost verifies writable audit
/// -> returns error text to fail closed). Returning std::nullopt permits execution; non-empty
/// string fails the attempt without running the runner.
using PreAttemptGuard = std::function<std::optional<std::string>(const JobRunRecord& run)>;

class JobEngine {
public:
    /// Positional `?` parameterized SQL callback with explicit SQL NULL support (`std::nullopt`).
    using SqlParam = std::optional<std::string>;
    using SqlRow = std::map<std::string, std::optional<std::string>>;
    using SqlExec = std::function<std::vector<SqlRow>(const std::string& sql,
                                                      const std::vector<SqlParam>& params)>;

    struct Options {
        bool enabled = true;
        std::size_t workers = 2;              // clamped 1..16
        std::size_t queue_depth = 64;         // global queued-run cap, clamped 1..4096
        std::size_t max_history_runs = 500;   // terminal run retention cap, clamped 10..50000
        int idempotency_ttl_s = 86400;        // 24h TTL independent of max_history_runs
        std::size_t max_log_bytes_per_run = 256 * 1024;
        std::chrono::milliseconds tick_interval{1000};
        std::chrono::seconds shutdown_timeout{10};
    };

    JobEngine(Options options,
              SqlExec sql_exec = nullptr,
              std::shared_ptr<ConfigManager> config_manager = nullptr,
              std::shared_ptr<DatabaseManager> db_manager = nullptr,
              std::shared_ptr<CacheManager> cache_manager = nullptr,
              SqlTransformExecutor sql_transform_executor = nullptr,
              PreAttemptGuard pre_attempt_guard = nullptr);
    ~JobEngine();

    JobEngine(const JobEngine&) = delete;
    JobEngine& operator=(const JobEngine&) = delete;

    void start();
    /// Phase 1 shutdown: immediately refuse new trigger admissions (returns RejectedStopping)
    /// and wait for in-flight admission reservations to finish.
    void closeAdmission();
    /// Phase 2 shutdown: cancels running/queued/coalesced/delayed runs, interrupts workers, joins
    /// within `shutdown_timeout`. Returns true if all worker threads joined cleanly; false if a
    /// runner overran `shutdown_timeout` (caller MUST NOT tear down shared DB under a live thread!).
    bool stop();

    void registerRunner(const std::string& type, std::shared_ptr<IJobRunner> runner);
    bool hasRunner(const std::string& type) const;

    /// Validates id, triggers, cron/interval, static self-trigger cycles; throws std::invalid_argument on invalid config.
    /// Existing running/queued runs keep their immutable snapshotted JobConfig revision.
    void upsertJob(JobConfig config);
    bool removeJob(const std::string& job_id, bool cancel_active = false);
    std::vector<JobConfig> listJobs() const;
    std::optional<JobConfig> getJob(const std::string& job_id) const;
    bool hasActiveRuns(const std::string& job_id) const;

    /// Atomic two-phase trigger admission (reserve under mu_ -> persist outside mu_ -> commit or rollback).
    JobTriggerResult triggerJob(const std::string& job_id,
                                TriggerKind trigger_kind,
                                const std::string& triggered_by,
                                const std::string& idempotency_key = "",
                                const std::string& request_fingerprint = "",
                                const std::string& chain_id = "",
                                int chain_depth = 0);

    /// Emit data event (e.g. "lake.sap_raw.sap_mara", "written" or "lake.cache.orders", "cache_refreshed").
    /// Drops and logs warning when `chain_depth >= kMaxEventChainDepth`.
    void notifyDataEvent(const std::string& table_ref,
                         const std::string& event,
                         const std::string& chain_id = "",
                         int chain_depth = 0);

    bool cancelRun(const std::string& run_id);

    std::vector<JobRunRecord> listRuns(const std::string& job_id = "", std::size_t limit = 50) const;
    std::optional<JobRunRecord> getRun(const std::string& run_id) const;
    std::vector<JobStepLog> getRunLogs(const std::string& run_id) const;
    std::optional<std::chrono::system_clock::time_point> nextScheduledRun(const std::string& job_id) const;

    static std::string newRunId();
    static std::string computeDefinitionSha256(const JobConfig& cfg);
    static constexpr int kMaxEventChainDepth = 8;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace flapi
