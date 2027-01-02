#include "job_engine.hpp"

#include "cache_manager.hpp"
#include "config_manager.hpp"
#include "database_manager.hpp"
#include "query_executor.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <iomanip>
#include <mutex>
#include <openssl/sha.h>
#include <random>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>

namespace flapi {

namespace {

constexpr std::size_t kMaxSummaryBytes = 64 * 1024;
constexpr std::size_t kMaxErrorBytes = 4 * 1024;
constexpr std::size_t kFlushLogBytesThreshold = 16 * 1024;
constexpr std::chrono::milliseconds kFlushLogInterval{1000};
constexpr int kPruneEveryCompletedRuns = 50;

std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string trimAscii(const std::string& s) {
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) {
        ++b;
    }
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) {
        --e;
    }
    return s.substr(b, e - b);
}

std::string clampUtf8Bytes(const std::string& s, std::size_t limit) {
    if (s.size() <= limit) {
        return s;
    }
    std::size_t end = limit;
    // Never split a multi-byte UTF-8 character (continuation bytes are 10xxxxxx).
    while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0u) == 0x80u) {
        --end;
    }
    return s.substr(0, end);
}

std::string clampSummaryJson(const std::string& s, std::size_t limit) {
    if (s.size() <= limit) {
        return s;
    }
    return "{\"truncated\":true}";
}

bool isSafeSqlIdentifier(const std::string& s) {
    static const std::regex kIdentRe("^[A-Za-z_][A-Za-z0-9_]*$");
    return !s.empty() && s.size() <= 128 && std::regex_match(s, kIdentRe);
}

std::string quoteSqlIdentifier(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (char c : s) {
        if (c == '"') out.push_back('"');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

std::int64_t nowWallMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::int64_t parseI64(const std::optional<std::string>& opt, std::int64_t fallback = 0) {
    if (!opt || opt->empty()) {
        return fallback;
    }
    std::int64_t v = fallback;
    const auto [ptr, ec] = std::from_chars(opt->data(), opt->data() + opt->size(), v);
    return ec == std::errc() ? v : fallback;
}

std::optional<std::int64_t> parseOptI64(const std::optional<std::string>& opt) {
    if (!opt || opt->empty()) {
        return std::nullopt;
    }
    std::int64_t v = 0;
    const auto [ptr, ec] = std::from_chars(opt->data(), opt->data() + opt->size(), v);
    if (ec != std::errc() || ptr != opt->data() + opt->size()) {
        return std::nullopt;
    }
    return v;
}

std::optional<std::string> colStr(const JobEngine::SqlRow& row, const char* key) {
    const auto it = row.find(key);
    if (it == row.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::string sha256Hex(const std::string& data) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    ::SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest.data());
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (unsigned char byte : digest) {
        oss << std::setw(2) << static_cast<unsigned int>(byte);
    }
    return oss.str();
}

std::optional<std::chrono::seconds> parseTriggerInterval(const std::string& raw) {
    std::string s = trimAscii(raw);
    if (s.size() >= 6 && toLowerAscii(s.substr(0, 6)) == "@every") {
        if (s.size() == 6 || !std::isspace(static_cast<unsigned char>(s[6]))) {
            return std::nullopt;
        }
        s = trimAscii(s.substr(6));
    }
    return TimeInterval::parseInterval(s);
}

std::tm toUtcTm(std::chrono::system_clock::time_point tp) {
    const std::time_t tt = std::chrono::system_clock::to_time_t(tp);
    std::tm out{};
#ifdef _WIN32
    gmtime_s(&out, &tt);
#else
    gmtime_r(&tt, &out);
#endif
    return out;
}

std::chrono::system_clock::time_point fromUtcTm(std::tm tm) {
    tm.tm_sec = 0;
    tm.tm_isdst = 0;
#ifdef _WIN32
    const std::time_t tt = _mkgmtime(&tm);
#else
    const std::time_t tt = timegm(&tm);
#endif
    return std::chrono::system_clock::from_time_t(tt);
}

bool parseNonNegInt(const std::string& s, int& out) {
    if (s.empty()) {
        return false;
    }
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    int v = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || ptr != s.data() + s.size()) {
        return false;
    }
    out = v;
    return true;
}

bool parseCronField(const std::string& field,
                    int min_val,
                    int max_val,
                    bool is_dow,
                    std::uint64_t& mask_out,
                    std::string* error_out) {
    if (field.empty()) {
        if (error_out) *error_out = "empty cron field";
        return false;
    }
    std::uint64_t mask = 0;
    std::size_t pos = 0;
    while (pos <= field.size()) {
        const auto comma = field.find(',', pos);
        const std::string item = comma == std::string::npos ? field.substr(pos) : field.substr(pos, comma - pos);
        if (item.empty()) {
            if (error_out) *error_out = "empty item in cron list";
            return false;
        }
        std::string range_part = item;
        int step = 1;
        const auto slash = item.find('/');
        if (slash != std::string::npos) {
            if (item.find('/', slash + 1) != std::string::npos) {
                if (error_out) *error_out = "multiple '/' in cron field";
                return false;
            }
            range_part = item.substr(0, slash);
            const std::string step_part = item.substr(slash + 1);
            if (!parseNonNegInt(step_part, step) || step <= 0) {
                if (error_out) *error_out = "invalid cron step: " + step_part;
                return false;
            }
        }
        int start = min_val;
        int end = max_val;
        if (range_part == "*") {
            start = min_val;
            end = max_val;
        } else {
            const auto dash = range_part.find('-');
            if (dash != std::string::npos) {
                if (range_part.find('-', dash + 1) != std::string::npos) {
                    if (error_out) *error_out = "invalid cron range: " + range_part;
                    return false;
                }
                const std::string a_str = range_part.substr(0, dash);
                const std::string b_str = range_part.substr(dash + 1);
                if (!parseNonNegInt(a_str, start) || !parseNonNegInt(b_str, end)) {
                    if (error_out) *error_out = "invalid cron range bounds: " + range_part;
                    return false;
                }
            } else {
                if (!parseNonNegInt(range_part, start)) {
                    if (error_out) *error_out = "invalid cron value: " + range_part;
                    return false;
                }
                end = (slash != std::string::npos) ? max_val : start;
            }
        }
        if (start < min_val || end > max_val || start > end) {
            if (error_out) *error_out = "cron value out of range: " + item;
            return false;
        }
        const int max_span = max_val - min_val + 1;
        if (step > max_span) {
            step = max_span;
        }
        for (int v = start; v <= end; v += step) {
            const int bit = (is_dow && v == 7) ? 0 : v;
            mask |= (std::uint64_t{1} << bit);
            if (end - v < step) {
                break;
            }
        }
        if (comma == std::string::npos) {
            break;
        }
        pos = comma + 1;
    }
    if (mask == 0) {
        if (error_out) *error_out = "cron field matches no values";
        return false;
    }
    mask_out = mask;
    return true;
}

std::string normalizeTableRef(const std::string& ref) {
    return toLowerAscii(trimAscii(ref));
}

bool tableRefMatches(const std::string& trigger_ref, const std::string& emitted_ref) {
    const std::string t = normalizeTableRef(trigger_ref);
    const std::string e = normalizeTableRef(emitted_ref);
    if (t.empty() || e.empty()) {
        return false;
    }
    if (t == e) {
        return true;
    }
    // Allow catalog-unqualified "schema.table" to match "catalog.schema.table".
    const auto dot_count = [](const std::string& s) {
        return std::count(s.begin(), s.end(), '.');
    };
    if (dot_count(t) == 1 && dot_count(e) == 2) {
        const auto first_dot = e.find('.');
        return e.substr(first_dot + 1) == t;
    }
    if (dot_count(t) == 2 && dot_count(e) == 1) {
        const auto first_dot = t.find('.');
        return t.substr(first_dot + 1) == e;
    }
    return false;
}

bool eventMatches(const std::string& trigger_event, const std::string& emitted_event) {
    const std::string t = trimAscii(trigger_event);
    if (t.empty() || t == "*") {
        return true;
    }
    return toLowerAscii(t) == toLowerAscii(trimAscii(emitted_event));
}

std::optional<std::string> selfOutputTable(const JobConfig& cfg) {
    auto get_param = [&](const char* k) -> std::string {
        const auto it = cfg.params.find(k);
        return it == cfg.params.end() ? std::string() : trimAscii(it->second);
    };
    if (cfg.runner == "cache_refresh") {
        const std::string table = get_param("table");
        if (table.empty()) return std::nullopt;
        const std::string catalog = get_param("catalog");
        const std::string schema = get_param("schema").empty() ? "main" : get_param("schema");
        return catalog.empty() ? (schema + "." + table) : (catalog + "." + schema + "." + table);
    }
    if (cfg.runner == "sql_transform") {
        const std::string table = get_param("target_table");
        const std::string schema = get_param("target_schema");
        if (table.empty() || schema.empty()) return std::nullopt;
        const std::string catalog = get_param("target_catalog");
        return catalog.empty() ? (schema + "." + table) : (catalog + "." + schema + "." + table);
    }
    return std::nullopt;
}

std::string stripLeadingComments(const std::string& sql) {
    std::size_t i = 0;
    while (i < sql.size()) {
        if (std::isspace(static_cast<unsigned char>(sql[i]))) {
            ++i;
            continue;
        }
        if (i + 1 < sql.size() && sql[i] == '-' && sql[i + 1] == '-') {
            const auto nl = sql.find('\n', i + 2);
            if (nl == std::string::npos) return "";
            i = nl + 1;
            continue;
        }
        if (i + 1 < sql.size() && sql[i] == '/' && sql[i + 1] == '*') {
            const auto end = sql.find("*/", i + 2);
            if (end == std::string::npos) return "";
            i = end + 2;
            continue;
        }
        break;
    }
    return sql.substr(i);
}

std::string firstKeywordUpper(const std::string& sql) {
    const std::string s = stripLeadingComments(sql);
    std::size_t end = 0;
    while (end < s.size() && (std::isalpha(static_cast<unsigned char>(s[end])) || s[end] == '_')) {
        ++end;
    }
    std::string kw = s.substr(0, end);
    std::transform(kw.begin(), kw.end(), kw.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return kw;
}

void appendLengthPrefixed(std::string& out, const std::string& s) {
    out += std::to_string(s.size());
    out.push_back(':');
    out += s;
    out.push_back('\n');
}

struct IdempotencyKey {
    std::string job_id;
    std::string triggered_by;
    std::string key;

    bool operator<(const IdempotencyKey& o) const {
        if (job_id != o.job_id) return job_id < o.job_id;
        if (triggered_by != o.triggered_by) return triggered_by < o.triggered_by;
        return key < o.key;
    }
};

struct IdempotencyEntry {
    std::string request_fingerprint;
    std::string run_id;
    std::int64_t expires_at_ms = 0;
};

struct AttemptControl {
    std::atomic<bool> cancelled{false};
    std::atomic<bool> timed_out{false};
    std::mutex mu;
    std::condition_variable cv;
    bool finished = false;
    int active_interrupts = 0;
    std::function<void()> interrupt;

    void setInterrupt(std::function<void()> fn) {
        if (!fn) {
            std::unique_lock<std::mutex> lock(mu);
            interrupt = nullptr;
            cv.wait(lock, [this] { return active_interrupts == 0; });
            return;
        }
        bool run_now = false;
        {
            std::unique_lock<std::mutex> lock(mu);
            // Wait for any in-flight invocation of a prior hook before replacing it.
            cv.wait(lock, [this] { return active_interrupts == 0; });
            if (cancelled.load()) {
                run_now = true;
                ++active_interrupts;
            } else {
                interrupt = std::move(fn);
                return;
            }
        }
        if (run_now) {
            try {
                fn();
            } catch (...) {
            }
            std::lock_guard<std::mutex> lock(mu);
            --active_interrupts;
            if (active_interrupts == 0) {
                cv.notify_all();
            }
        }
    }

    void triggerCancel(bool is_timeout) {
        std::function<void()> fn;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (is_timeout) {
                timed_out.store(true);
            }
            cancelled.store(true);
            if (interrupt) {
                fn = interrupt;
                ++active_interrupts;
            }
        }
        if (fn) {
            try {
                fn();
            } catch (...) {
            }
            std::lock_guard<std::mutex> lock(mu);
            --active_interrupts;
            if (active_interrupts == 0) {
                cv.notify_all();
            }
        }
    }
};

struct RunEntry {
    JobRunRecord record;
    std::shared_ptr<const JobConfig> snapshot;
    std::uint64_t state_seq = 0;
    std::uint64_t persisted_seq = 0;
    std::mutex persist_seq_mu;
    bool explicitly_cancelled = false;
    bool is_coalesced_followup = false;
    std::shared_ptr<AttemptControl> attempt_ctrl;
    std::chrono::steady_clock::time_point deadline{};
    std::vector<JobStepLog> steps;
    std::size_t total_log_bytes = 0;
    bool log_truncated = false;
};

struct JobScheduleState {
    struct IntervalSlot {
        std::chrono::seconds interval{0};
        std::chrono::steady_clock::time_point next_fire{};
    };
    struct CronSlot {
        std::size_t trigger_index = 0;
        CronSchedule schedule;
        std::int64_t last_fired_minute = -1;
        std::int64_t last_seen_minute = -1;
    };
    std::vector<IntervalSlot> intervals;
    std::vector<CronSlot> crons;
};

struct DebounceState {
    std::chrono::steady_clock::time_point fire_at{};
    std::string triggered_by;
    std::string chain_id;
    int chain_depth = 0;
};

struct DelayedRetry {
    std::string run_id;
    std::int64_t run_at_ms = 0;
};

// Built-in runners
class CacheRefreshJobRunner : public IJobRunner {
public:
    CacheRefreshJobRunner(std::shared_ptr<ConfigManager> cm, std::shared_ptr<CacheManager> cache_mgr)
        : cm_(std::move(cm)), cache_mgr_(std::move(cache_mgr)) {}

    struct InterruptClearGuard {
        std::function<void(std::function<void()>)>& set_interrupt;
        ~InterruptClearGuard() {
            if (set_interrupt) set_interrupt(nullptr);
        }
    };

    JobOutcome run(JobContext& ctx) override {
        if (!cm_ || !cache_mgr_) {
            return {false, std::nullopt, "", "cache_refresh runner requires ConfigManager and CacheManager"};
        }
        auto get_param = [&](const char* k) -> std::string {
            const auto it = ctx.params.find(k);
            return it == ctx.params.end() ? std::string() : trimAscii(it->second);
        };
        const std::string table = get_param("table");
        if (table.empty()) {
            return {false, std::nullopt, "", "cache_refresh requires param 'table'"};
        }
        const std::string catalog = get_param("catalog");
        if (!catalog.empty() && toLowerAscii(catalog) != toLowerAscii(cm_->getCacheCatalog())) {
            return {false, std::nullopt, "",
                    "cache_refresh catalog '" + catalog + "' does not match configured cache catalog '" +
                        cm_->getCacheCatalog() + "'"};
        }
        const std::string schema = get_param("schema").empty() ? "main" : get_param("schema");
        const std::string full_str = toLowerAscii(get_param("full"));
        const bool full = (full_str == "true" || full_str == "1");
        ctx.append_log("cache_refresh", "Refreshing " + schema + "." + table + (full ? " (full)" : ""));

        CacheRefreshRequest req;
        req.full = full;
        req.chain_id = ctx.chain_id;
        req.chain_depth = ctx.chain_depth;
        req.cancelled = &ctx.cancelled;
        req.set_interrupt = ctx.set_interrupt;
        const auto res = cache_mgr_->triggerCacheRefresh(cm_, schema, table, req);
        JobOutcome out;
        if (res.in_progress) {
            out.ok = true;
            out.rows_affected = std::nullopt;
            out.summary_json = "{\"status\":\"in_progress\",\"skipped\":true}";
            return out;
        }
        out.ok = res.ok;
        out.rows_affected = res.rows_affected;
        if (!res.ok) {
            out.error_message = res.message.empty() ? ("cache refresh " + res.status) : res.message;
        } else {
            out.summary_json = std::string("{\"status\":\"") + res.status + "\"}";
        }
        return out;
    }

private:
    std::shared_ptr<ConfigManager> cm_;
    std::shared_ptr<CacheManager> cache_mgr_;
};

class CompactionJobRunner : public IJobRunner {
public:
    CompactionJobRunner(std::shared_ptr<ConfigManager> cm, std::shared_ptr<CacheManager> cache_mgr)
        : cm_(std::move(cm)), cache_mgr_(std::move(cache_mgr)) {}

    JobOutcome run(JobContext& ctx) override {
        if (!cm_ || !cache_mgr_) {
            return {false, std::nullopt, "", "compaction runner requires ConfigManager and CacheManager"};
        }
        auto get_param = [&](const char* k) -> std::string {
            const auto it = ctx.params.find(k);
            return it == ctx.params.end() ? std::string() : trimAscii(it->second);
        };
        const std::string schema = get_param("schema");
        const std::string table = get_param("table");
        ctx.append_log("compaction",
                       table.empty() ? "Compacting catalog" : ("Compacting " + schema + "." + table));
        CacheMaintenanceRequest cancel;
        cancel.cancelled = &ctx.cancelled;
        cancel.set_interrupt = ctx.set_interrupt;
        const auto res = cache_mgr_->triggerCompaction(cm_, schema, table, cancel);
        JobOutcome out;
        out.ok = (res.status != "error");
        out.summary_json = std::string("{\"status\":\"") + res.status + "\"}";
        if (!out.ok) {
            out.error_message = res.message;
        }
        return out;
    }

private:
    std::shared_ptr<ConfigManager> cm_;
    std::shared_ptr<CacheManager> cache_mgr_;
};

class SqlTransformJobRunner : public IJobRunner {
public:
    SqlTransformJobRunner(std::shared_ptr<ConfigManager> cm,
                          std::shared_ptr<DatabaseManager> db_mgr,
                          std::shared_ptr<CacheManager> cache_mgr,
                          SqlTransformExecutor executor)
        : cm_(std::move(cm)),
          db_mgr_(std::move(db_mgr)),
          cache_mgr_(std::move(cache_mgr)),
          executor_(std::move(executor)) {}

    JobOutcome run(JobContext& ctx) override {
        auto get_param = [&](const char* k) -> std::string {
            const auto it = ctx.params.find(k);
            return it == ctx.params.end() ? std::string() : trimAscii(it->second);
        };
        const std::string sql = get_param("sql");
        const std::string target_schema = get_param("target_schema");
        const std::string target_table = get_param("target_table");
        std::string target_catalog = get_param("target_catalog");
        if (target_catalog.empty() && cm_) {
            target_catalog = cm_->getCacheCatalog();
        }
        if (sql.empty() || target_schema.empty() || target_table.empty()) {
            return {false, std::nullopt, "",
                    "sql_transform requires params 'sql', 'target_schema', and 'target_table'"};
        }
        if (!isSafeSqlIdentifier(target_schema) || !isSafeSqlIdentifier(target_table) ||
            (!target_catalog.empty() && !isSafeSqlIdentifier(target_catalog))) {
            return {false, std::nullopt, "",
                    "sql_transform target identifiers must match ^[A-Za-z_][A-Za-z0-9_]*$"};
        }
        const auto stmts = DatabaseManager::SplitStatements(sql);
        if (stmts.size() != 1) {
            return {false, std::nullopt, "", "sql_transform requires a single SQL SELECT statement"};
        }
        const std::string kw = firstKeywordUpper(stmts[0]);
        if (kw != "SELECT" && kw != "WITH" && kw != "FROM" && kw != "VALUES") {
            return {false, std::nullopt, "", "sql_transform only allows read-only SELECT queries"};
        }
        JobOutcome out;
        if (executor_) {
            out = executor_(ctx, stmts[0], target_catalog, target_schema, target_table);
        } else if (!db_mgr_) {
            return {false, std::nullopt, "",
                    "sql_transform requires a host SqlTransformExecutor or DatabaseManager"};
        } else {
            try {
                std::optional<CacheManager::CatalogWriteLock> cat_lock;
                if (cache_mgr_) {
                    cat_lock.emplace(cache_mgr_->lockCatalogWrites());
                }
                const auto tid = std::this_thread::get_id();
                if (ctx.set_interrupt) {
                    ctx.set_interrupt([tid]() { interruptActiveExecutor(tid); });
                }
                struct InterruptClearGuard {
                    const std::function<void(std::function<void()>)>& set_interrupt;
                    ~InterruptClearGuard() {
                        if (set_interrupt) set_interrupt(nullptr);
                    }
                } clear_guard{ctx.set_interrupt};
                if (ctx.cancelled.load()) {
                    return {false, std::nullopt, "", "sql_transform cancelled before start"};
                }
                const std::string qualified_quoted =
                    (target_catalog.empty() ? "" : quoteSqlIdentifier(target_catalog) + ".") +
                    quoteSqlIdentifier(target_schema) + "." + quoteSqlIdentifier(target_table);
                // Trailing newline prevents a '--' line comment in SQL from swallowing ')'.
                const std::string script =
                    "CREATE OR REPLACE TABLE " + qualified_quoted + " AS (\n" + stmts[0] + "\n)";
                const auto rows = db_mgr_->executeDuckLakeScript(script);
                out = {true, rows, "{\"status\":\"succeeded\"}", ""};
            } catch (const std::exception& e) {
                return {false, std::nullopt, "", e.what()};
            }
        }
        if (out.ok && ctx.notify_data_event) {
            const std::string qualified =
                (target_catalog.empty() ? "" : target_catalog + ".") + target_schema + "." + target_table;
            ctx.notify_data_event(qualified, "written");
        }
        return out;
    }

private:
    std::shared_ptr<ConfigManager> cm_;
    std::shared_ptr<DatabaseManager> db_mgr_;
    std::shared_ptr<CacheManager> cache_mgr_;
    SqlTransformExecutor executor_;
};

}  // namespace

std::string triggerKindToString(TriggerKind kind) {
    switch (kind) {
        case TriggerKind::Schedule:  return "schedule";
        case TriggerKind::DataEvent: return "data";
        case TriggerKind::Api:       return "api";
        case TriggerKind::Mcp:       return "mcp";
        case TriggerKind::Manual:    return "manual";
    }
    return "manual";
}

std::optional<TriggerKind> parseTriggerKind(const std::string& s) {
    const std::string l = toLowerAscii(trimAscii(s));
    if (l == "schedule") return TriggerKind::Schedule;
    if (l == "data")     return TriggerKind::DataEvent;
    if (l == "api")      return TriggerKind::Api;
    if (l == "mcp")      return TriggerKind::Mcp;
    if (l == "manual")   return TriggerKind::Manual;
    return std::nullopt;
}

std::string jobRunStatusToString(JobRunStatus status) {
    switch (status) {
        case JobRunStatus::Queued:    return "queued";
        case JobRunStatus::Running:   return "running";
        case JobRunStatus::Succeeded: return "succeeded";
        case JobRunStatus::Failed:    return "failed";
        case JobRunStatus::Cancelled: return "cancelled";
        case JobRunStatus::Skipped:   return "skipped";
    }
    return "failed";
}

std::optional<JobRunStatus> parseJobRunStatus(const std::string& s) {
    const std::string l = toLowerAscii(trimAscii(s));
    if (l == "queued")    return JobRunStatus::Queued;
    if (l == "running")   return JobRunStatus::Running;
    if (l == "succeeded") return JobRunStatus::Succeeded;
    if (l == "failed")    return JobRunStatus::Failed;
    if (l == "cancelled") return JobRunStatus::Cancelled;
    if (l == "skipped")   return JobRunStatus::Skipped;
    return std::nullopt;
}

std::string concurrencyPolicyToString(ConcurrencyPolicy policy) {
    switch (policy) {
        case ConcurrencyPolicy::Coalesce: return "coalesce";
        case ConcurrencyPolicy::Queue:    return "queue";
        case ConcurrencyPolicy::Reject:   return "reject";
    }
    return "coalesce";
}

std::optional<ConcurrencyPolicy> parseConcurrencyPolicy(const std::string& s) {
    const std::string l = toLowerAscii(trimAscii(s));
    if (l == "coalesce") return ConcurrencyPolicy::Coalesce;
    if (l == "queue")    return ConcurrencyPolicy::Queue;
    if (l == "reject")   return ConcurrencyPolicy::Reject;
    return std::nullopt;
}

std::optional<CronSchedule> CronSchedule::parse(const std::string& expr, std::string* error_out) {
    std::string trimmed = trimAscii(expr);
    if (trimmed.empty()) {
        if (error_out) *error_out = "cron expression is empty";
        return std::nullopt;
    }
    const std::string lower = toLowerAscii(trimmed);
    if (lower == "@hourly") {
        trimmed = "0 * * * *";
    } else if (lower == "@daily" || lower == "@midnight") {
        trimmed = "0 0 * * *";
    } else if (lower == "@weekly") {
        trimmed = "0 0 * * 0";
    }

    std::vector<std::string> fields;
    std::istringstream iss(trimmed);
    std::string tok;
    while (iss >> tok) {
        fields.push_back(std::move(tok));
    }
    if (fields.size() != 5) {
        if (error_out) *error_out = "cron expression must have 5 fields (min hour dom month dow)";
        return std::nullopt;
    }

    CronSchedule out;
    out.expr_ = trimAscii(expr);
    std::uint64_t m = 0;
    if (!parseCronField(fields[0], 0, 59, false, m, error_out)) return std::nullopt;
    out.minutes_mask_ = m;
    if (!parseCronField(fields[1], 0, 23, false, m, error_out)) return std::nullopt;
    out.hours_mask_ = static_cast<std::uint32_t>(m);
    if (!parseCronField(fields[2], 1, 31, false, m, error_out)) return std::nullopt;
    out.dom_mask_ = static_cast<std::uint32_t>(m);
    if (!parseCronField(fields[3], 1, 12, false, m, error_out)) return std::nullopt;
    out.months_mask_ = static_cast<std::uint16_t>(m);
    if (!parseCronField(fields[4], 0, 7, true, m, error_out)) return std::nullopt;
    out.dow_mask_ = static_cast<std::uint8_t>(m);

    // Vixie rule: ONLY literal "*" counts as wildcard.
    out.dom_wildcard_ = (fields[2] == "*");
    out.dow_wildcard_ = (fields[4] == "*");
    return out;
}

bool CronSchedule::matches(std::chrono::system_clock::time_point utc_tp) const {
    const std::tm tm = toUtcTm(utc_tp);
    const int min = tm.tm_min;
    const int hour = tm.tm_hour;
    const int dom = tm.tm_mday;
    const int month = tm.tm_mon + 1;
    const int dow = tm.tm_wday;
    if (((minutes_mask_ >> min) & 1ULL) == 0) return false;
    if (((hours_mask_ >> hour) & 1U) == 0) return false;
    if (((months_mask_ >> month) & 1U) == 0) return false;
    const bool dom_ok = ((dom_mask_ >> dom) & 1U) != 0;
    const bool dow_ok = ((dow_mask_ >> dow) & 1U) != 0;
    if (!dom_wildcard_ && !dow_wildcard_) {
        return dom_ok || dow_ok;
    }
    return dom_ok && dow_ok;
}

std::optional<std::chrono::system_clock::time_point> CronSchedule::nextFireAfter(
    std::chrono::system_clock::time_point after_utc) const {
    const std::int64_t after_epoch_min =
        std::chrono::duration_cast<std::chrono::seconds>(after_utc.time_since_epoch()).count() / 60;
    auto cur = std::chrono::system_clock::time_point(std::chrono::minutes(after_epoch_min + 1));
    const auto limit = after_utc + std::chrono::hours(24 * 366 * 4);

    while (cur <= limit) {
        std::tm tm = toUtcTm(cur);
        const int month = tm.tm_mon + 1;
        if (((months_mask_ >> month) & 1U) == 0) {
            tm.tm_mon += 1;
            if (tm.tm_mon >= 12) {
                tm.tm_mon = 0;
                tm.tm_year += 1;
            }
            tm.tm_mday = 1;
            tm.tm_hour = 0;
            tm.tm_min = 0;
            cur = fromUtcTm(tm);
            continue;
        }
        const bool dom_ok = ((dom_mask_ >> tm.tm_mday) & 1U) != 0;
        const bool dow_ok = ((dow_mask_ >> tm.tm_wday) & 1U) != 0;
        const bool day_ok = (!dom_wildcard_ && !dow_wildcard_) ? (dom_ok || dow_ok) : (dom_ok && dow_ok);
        if (!day_ok) {
            tm.tm_mday += 1;
            tm.tm_hour = 0;
            tm.tm_min = 0;
            cur = fromUtcTm(tm);
            continue;
        }
        if (((hours_mask_ >> tm.tm_hour) & 1U) == 0) {
            tm.tm_hour += 1;
            tm.tm_min = 0;
            cur = fromUtcTm(tm);
            continue;
        }
        if (((minutes_mask_ >> tm.tm_min) & 1ULL) == 0) {
            cur += std::chrono::minutes(1);
            continue;
        }
        return cur;
    }
    return std::nullopt;
}

std::string JobEngine::newRunId() {
    thread_local std::mt19937_64 rng{std::random_device{}()};
    std::uniform_int_distribution<std::uint64_t> dist;
    std::ostringstream oss;
    oss << std::hex << std::setw(16) << std::setfill('0') << dist(rng)
        << std::setw(16) << std::setfill('0') << dist(rng);
    return "jrun_" + oss.str();
}

std::string JobEngine::computeDefinitionSha256(const JobConfig& cfg) {
    std::string canonical;
    appendLengthPrefixed(canonical, cfg.id);
    appendLengthPrefixed(canonical, cfg.name);
    appendLengthPrefixed(canonical, cfg.runner);
    appendLengthPrefixed(canonical, cfg.enabled ? "1" : "0");
    appendLengthPrefixed(canonical, concurrencyPolicyToString(cfg.concurrency_policy));
    appendLengthPrefixed(canonical, std::to_string(cfg.timeout_s));
    appendLengthPrefixed(canonical, std::to_string(cfg.max_retries));
    appendLengthPrefixed(canonical, std::to_string(cfg.retry_backoff_s));
    appendLengthPrefixed(canonical, std::to_string(cfg.params.size()));
    for (const auto& [k, v] : cfg.params) {
        appendLengthPrefixed(canonical, k);
        appendLengthPrefixed(canonical, v);
    }
    appendLengthPrefixed(canonical, std::to_string(cfg.triggers.size()));
    for (const auto& t : cfg.triggers) {
        appendLengthPrefixed(canonical, triggerKindToString(t.kind));
        appendLengthPrefixed(canonical, t.cron);
        appendLengthPrefixed(canonical, t.interval);
        appendLengthPrefixed(canonical, t.table);
        appendLengthPrefixed(canonical, t.event);
        appendLengthPrefixed(canonical, std::to_string(t.debounce_s));
    }
    return sha256Hex(canonical);
}

struct JobEngine::Impl : std::enable_shared_from_this<JobEngine::Impl> {
    Options options;
    SqlExec sql_exec;
    std::shared_ptr<ConfigManager> config_manager;
    std::shared_ptr<DatabaseManager> db_manager;
    std::shared_ptr<CacheManager> cache_manager;
    SqlTransformExecutor sql_transform_executor;
    PreAttemptGuard pre_attempt_guard;

    mutable std::mutex persist_mu;
    mutable std::mutex mu;
    std::condition_variable worker_cv;
    std::condition_variable sched_cv;
    std::condition_variable admission_cv;
    std::condition_variable stop_cv;

    bool started = false;
    bool admission_closed = false;
    bool stopping = false;
    bool stop_completed = false;
    bool all_threads_joined = true;
    int running_threads = 0;

    std::map<std::string, std::shared_ptr<const JobConfig>> jobs;
    std::map<std::string, std::shared_ptr<IJobRunner>> runners;
    std::map<std::string, JobScheduleState> schedules;
    std::map<std::pair<std::string, std::size_t>, std::int64_t> persisted_cron_minutes;

    std::unordered_map<std::string, std::shared_ptr<RunEntry>> runs;
    std::deque<std::string> run_order;
    std::deque<std::string> queue;
    std::vector<DelayedRetry> delayed_retries;
    std::size_t pending_reservations = 0;
    std::set<std::string> job_reserving;

    std::map<std::string, std::size_t> active_by_job;
    std::map<std::string, std::size_t> pending_by_job;
    std::map<std::string, std::string> coalesced_next_by_job;
    std::map<std::string, std::uint64_t> job_cancel_epoch;

    std::map<IdempotencyKey, IdempotencyEntry> idempotency;
    std::map<IdempotencyKey, IdempotencyEntry> pending_idempotency;
    std::map<std::string, DebounceState> debounce_timers;

    int completed_since_prune = 0;
    std::vector<std::thread> workers;
    std::thread scheduler_thread;

    Impl(Options opts,
         SqlExec sql,
         std::shared_ptr<ConfigManager> cm,
         std::shared_ptr<DatabaseManager> db,
         std::shared_ptr<CacheManager> cache,
         SqlTransformExecutor sql_tf,
         PreAttemptGuard guard)
        : options(std::move(opts)),
          sql_exec(std::move(sql)),
          config_manager(std::move(cm)),
          db_manager(std::move(db)),
          cache_manager(std::move(cache)),
          sql_transform_executor(std::move(sql_tf)),
          pre_attempt_guard(std::move(guard)) {
        options.workers = std::clamp<std::size_t>(options.workers, 1, 16);
        options.queue_depth = std::clamp<std::size_t>(options.queue_depth, 1, 4096);
        options.max_history_runs = std::clamp<std::size_t>(options.max_history_runs, 10, 50000);
        if (options.tick_interval.count() <= 0) {
            options.tick_interval = std::chrono::milliseconds(1000);
        }
        if (options.idempotency_ttl_s <= 0) {
            options.idempotency_ttl_s = 86400;
        }
        if (options.max_log_bytes_per_run == 0) {
            options.max_log_bytes_per_run = 256 * 1024;
        }

        // Register built-in runners.
        runners["cache_refresh"] = std::make_shared<CacheRefreshJobRunner>(config_manager, cache_manager);
        runners["compaction"] = std::make_shared<CompactionJobRunner>(config_manager, cache_manager);
        runners["sql_transform"] =
            std::make_shared<SqlTransformJobRunner>(config_manager, db_manager, cache_manager, sql_transform_executor);

        initAndRecoverStore();
    }

    void execSql(const std::string& sql, const std::vector<SqlParam>& params) {
        if (!sql_exec) return;
        std::lock_guard<std::mutex> lock(persist_mu);
        sql_exec(sql, params);
    }

    std::vector<SqlRow> querySql(const std::string& sql, const std::vector<SqlParam>& params) const {
        if (!sql_exec) return {};
        std::lock_guard<std::mutex> lock(persist_mu);
        return sql_exec(sql, params);
    }

    void initAndRecoverStore() {
        if (!sql_exec) return;
        std::vector<SqlRow> run_rows;
        std::vector<SqlRow> step_rows;
        std::vector<SqlRow> idem_rows;
        std::vector<SqlRow> sched_rows;
        {
            std::lock_guard<std::mutex> persist_lock(persist_mu);
            sql_exec(
                "CREATE TABLE IF NOT EXISTS flapi_job_runs ("
                "run_id VARCHAR PRIMARY KEY, "
                "job_id VARCHAR NOT NULL, "
                "runner VARCHAR NOT NULL, "
                "definition_sha256 VARCHAR NOT NULL DEFAULT '', "
                "trigger_kind VARCHAR NOT NULL, "
                "triggered_by VARCHAR NOT NULL, "
                "idempotency_key VARCHAR NOT NULL DEFAULT '', "
                "request_fingerprint VARCHAR NOT NULL DEFAULT '', "
                "chain_id VARCHAR NOT NULL DEFAULT '', "
                "chain_depth INTEGER NOT NULL DEFAULT 0, "
                "status VARCHAR NOT NULL, "
                "attempt INTEGER NOT NULL DEFAULT 1, "
                "created_at_ms BIGINT NOT NULL, "
                "started_at_ms BIGINT NOT NULL DEFAULT 0, "
                "finished_at_ms BIGINT NOT NULL DEFAULT 0, "
                "next_attempt_at_ms BIGINT NOT NULL DEFAULT 0, "
                "duration_ms BIGINT NOT NULL DEFAULT 0, "
                "rows_affected BIGINT, "
                "summary_json VARCHAR NOT NULL DEFAULT '', "
                "error_message VARCHAR NOT NULL DEFAULT '')",
                {});
            sql_exec(
                "CREATE TABLE IF NOT EXISTS flapi_job_steps ("
                "run_id VARCHAR NOT NULL, "
                "step_index INTEGER NOT NULL, "
                "step_name VARCHAR NOT NULL, "
                "status VARCHAR NOT NULL, "
                "started_at_ms BIGINT NOT NULL DEFAULT 0, "
                "finished_at_ms BIGINT NOT NULL DEFAULT 0, "
                "log_text VARCHAR NOT NULL DEFAULT '', "
                "PRIMARY KEY (run_id, step_index))",
                {});
            sql_exec(
                "CREATE TABLE IF NOT EXISTS flapi_job_idempotency ("
                "job_id VARCHAR NOT NULL, "
                "triggered_by VARCHAR NOT NULL, "
                "idempotency_key VARCHAR NOT NULL, "
                "request_fingerprint VARCHAR NOT NULL, "
                "run_id VARCHAR NOT NULL, "
                "created_at_ms BIGINT NOT NULL, "
                "expires_at_ms BIGINT NOT NULL, "
                "PRIMARY KEY (job_id, triggered_by, idempotency_key))",
                {});
            sql_exec(
                "CREATE TABLE IF NOT EXISTS flapi_job_schedule_state ("
                "job_id VARCHAR NOT NULL, "
                "trigger_index INTEGER NOT NULL, "
                "last_fired_utc_min BIGINT NOT NULL, "
                "PRIMARY KEY (job_id, trigger_index))",
                {});

            const std::string now_s = std::to_string(nowWallMs());
            sql_exec(
                "UPDATE flapi_job_runs "
                "SET status = 'failed', "
                "    error_message = 'interrupted by restart', "
                "    finished_at_ms = ?, "
                "    next_attempt_at_ms = 0, "
                "    duration_ms = CASE WHEN started_at_ms > 0 THEN GREATEST(0, ? - started_at_ms) ELSE 0 END "
                "WHERE status IN ('queued', 'running')",
                {now_s, now_s});
            sql_exec(
                "UPDATE flapi_job_steps SET status = 'failed', finished_at_ms = ? WHERE status = 'running'",
                {now_s});

            pruneLockedStore(nowWallMs());

            run_rows = sql_exec(
                "SELECT run_id, job_id, runner, definition_sha256, trigger_kind, triggered_by, "
                "idempotency_key, request_fingerprint, chain_id, chain_depth, status, attempt, "
                "created_at_ms, started_at_ms, finished_at_ms, next_attempt_at_ms, duration_ms, "
                "rows_affected, summary_json, error_message "
                "FROM flapi_job_runs "
                "WHERE run_id IN (SELECT run_id FROM flapi_job_runs ORDER BY created_at_ms DESC LIMIT ?) "
                "   OR run_id IN (SELECT run_id FROM flapi_job_idempotency WHERE expires_at_ms >= ?) "
                "ORDER BY created_at_ms ASC",
                {std::to_string(options.max_history_runs), now_s});

            step_rows = sql_exec(
                "SELECT run_id, step_index, step_name, status, started_at_ms, finished_at_ms, log_text "
                "FROM flapi_job_steps ORDER BY run_id ASC, step_index ASC",
                {});

            idem_rows = sql_exec(
                "SELECT job_id, triggered_by, idempotency_key, request_fingerprint, run_id, expires_at_ms "
                "FROM flapi_job_idempotency WHERE expires_at_ms >= ?",
                {now_s});

            sched_rows = sql_exec(
                "SELECT job_id, trigger_index, last_fired_utc_min FROM flapi_job_schedule_state",
                {});
        }

        std::lock_guard<std::mutex> lock(mu);
        for (const auto& r : run_rows) {
            auto entry = std::make_shared<RunEntry>();
            entry->record.run_id = colStr(r, "run_id").value_or("");
            if (entry->record.run_id.empty()) continue;
            entry->record.job_id = colStr(r, "job_id").value_or("");
            entry->record.runner = colStr(r, "runner").value_or("");
            entry->record.definition_sha256 = colStr(r, "definition_sha256").value_or("");
            entry->record.trigger_kind =
                parseTriggerKind(colStr(r, "trigger_kind").value_or("")).value_or(TriggerKind::Manual);
            entry->record.triggered_by = colStr(r, "triggered_by").value_or("");
            entry->record.idempotency_key = colStr(r, "idempotency_key").value_or("");
            entry->record.request_fingerprint = colStr(r, "request_fingerprint").value_or("");
            entry->record.chain_id = colStr(r, "chain_id").value_or("");
            entry->record.chain_depth = static_cast<int>(parseI64(colStr(r, "chain_depth")));
            entry->record.status =
                parseJobRunStatus(colStr(r, "status").value_or("")).value_or(JobRunStatus::Failed);
            entry->record.attempt = static_cast<int>(parseI64(colStr(r, "attempt"), 1));
            entry->record.created_at_ms = parseI64(colStr(r, "created_at_ms"));
            entry->record.started_at_ms = parseI64(colStr(r, "started_at_ms"));
            entry->record.finished_at_ms = parseI64(colStr(r, "finished_at_ms"));
            entry->record.next_attempt_at_ms = parseI64(colStr(r, "next_attempt_at_ms"));
            entry->record.duration_ms = parseI64(colStr(r, "duration_ms"));
            entry->record.rows_affected = parseOptI64(colStr(r, "rows_affected"));
            entry->record.summary_json = colStr(r, "summary_json").value_or("");
            entry->record.error_message = colStr(r, "error_message").value_or("");
            runs[entry->record.run_id] = entry;
            run_order.push_back(entry->record.run_id);
        }
        for (const auto& s : step_rows) {
            const std::string rid = colStr(s, "run_id").value_or("");
            auto it = runs.find(rid);
            if (it == runs.end()) continue;
            JobStepLog step;
            step.run_id = rid;
            step.step_index = static_cast<int>(parseI64(colStr(s, "step_index")));
            step.step_name = colStr(s, "step_name").value_or("");
            step.status = colStr(s, "status").value_or("");
            step.started_at_ms = parseI64(colStr(s, "started_at_ms"));
            step.finished_at_ms = parseI64(colStr(s, "finished_at_ms"));
            step.log_text = colStr(s, "log_text").value_or("");
            it->second->steps.push_back(std::move(step));
        }
        for (const auto& ir : idem_rows) {
            IdempotencyKey key{
                colStr(ir, "job_id").value_or(""),
                colStr(ir, "triggered_by").value_or(""),
                colStr(ir, "idempotency_key").value_or("")
            };
            if (key.job_id.empty() || key.key.empty()) continue;
            idempotency[key] = IdempotencyEntry{
                colStr(ir, "request_fingerprint").value_or(""),
                colStr(ir, "run_id").value_or(""),
                parseI64(colStr(ir, "expires_at_ms"))
            };
        }
        for (const auto& sr : sched_rows) {
            const std::string jid = colStr(sr, "job_id").value_or("");
            if (jid.empty()) continue;
            const std::size_t tidx = static_cast<std::size_t>(std::max<std::int64_t>(0, parseI64(colStr(sr, "trigger_index"))));
            persisted_cron_minutes[{jid, tidx}] = parseI64(colStr(sr, "last_fired_utc_min"), -1);
        }
    }

    // Caller holds persist_mu.
    void pruneLockedStore(std::int64_t now_ms) {
        if (!sql_exec) return;
        const std::string now_s = std::to_string(now_ms);
        sql_exec("DELETE FROM flapi_job_idempotency WHERE expires_at_ms < ?", {now_s});
        // Pin terminal runs still referenced by unexpired idempotency rows.
        sql_exec(
            "DELETE FROM flapi_job_steps WHERE run_id IN ("
            "  SELECT run_id FROM flapi_job_runs "
            "  WHERE status IN ('succeeded', 'failed', 'cancelled', 'skipped') "
            "    AND run_id NOT IN (SELECT run_id FROM flapi_job_idempotency WHERE expires_at_ms >= ?) "
            "  ORDER BY created_at_ms DESC OFFSET ?)",
            {now_s, std::to_string(options.max_history_runs)});
        sql_exec(
            "DELETE FROM flapi_job_runs WHERE run_id IN ("
            "  SELECT run_id FROM flapi_job_runs "
            "  WHERE status IN ('succeeded', 'failed', 'cancelled', 'skipped') "
            "    AND run_id NOT IN (SELECT run_id FROM flapi_job_idempotency WHERE expires_at_ms >= ?) "
            "  ORDER BY created_at_ms DESC OFFSET ?)",
            {now_s, std::to_string(options.max_history_runs)});
    }

    void persistScheduleSlotBestEffort(const std::string& job_id, std::size_t trigger_index, std::int64_t utc_min) {
        if (!sql_exec) return;
        try {
            execSql(
                "INSERT OR REPLACE INTO flapi_job_schedule_state (job_id, trigger_index, last_fired_utc_min) "
                "VALUES (?,?,?)",
                {job_id, std::to_string(trigger_index), std::to_string(utc_min)});
        } catch (...) {
        }
    }

    // Caller holds persist_mu.
    void persistRunUnlocked(const JobRunRecord& r) {
        std::vector<SqlParam> params;
        params.reserve(20);
        params.push_back(r.run_id);
        params.push_back(r.job_id);
        params.push_back(r.runner);
        params.push_back(r.definition_sha256);
        params.push_back(triggerKindToString(r.trigger_kind));
        params.push_back(r.triggered_by);
        params.push_back(r.idempotency_key);
        params.push_back(r.request_fingerprint);
        params.push_back(r.chain_id);
        params.push_back(std::to_string(r.chain_depth));
        params.push_back(jobRunStatusToString(r.status));
        params.push_back(std::to_string(r.attempt));
        params.push_back(std::to_string(r.created_at_ms));
        params.push_back(std::to_string(r.started_at_ms));
        params.push_back(std::to_string(r.finished_at_ms));
        params.push_back(std::to_string(r.next_attempt_at_ms));
        params.push_back(std::to_string(r.duration_ms));
        params.push_back(r.rows_affected ? SqlParam(std::to_string(*r.rows_affected)) : SqlParam(std::nullopt));
        params.push_back(clampSummaryJson(r.summary_json, kMaxSummaryBytes));
        params.push_back(clampUtf8Bytes(r.error_message, kMaxErrorBytes));
        sql_exec(
            "INSERT OR REPLACE INTO flapi_job_runs ("
            "run_id, job_id, runner, definition_sha256, trigger_kind, triggered_by, "
            "idempotency_key, request_fingerprint, chain_id, chain_depth, status, attempt, "
            "created_at_ms, started_at_ms, finished_at_ms, next_attempt_at_ms, duration_ms, "
            "rows_affected, summary_json, error_message) "
            "VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            params);
    }

    // Caller holds persist_mu.
    void persistIdempotencyUnlocked(const IdempotencyKey& k, const IdempotencyEntry& e, std::int64_t created_ms) {
        sql_exec(
            "INSERT OR REPLACE INTO flapi_job_idempotency ("
            "job_id, triggered_by, idempotency_key, request_fingerprint, run_id, created_at_ms, expires_at_ms) "
            "VALUES (?,?,?,?,?,?,?)",
            {k.job_id,
             k.triggered_by,
             k.key,
             e.request_fingerprint,
             e.run_id,
             std::to_string(created_ms),
             std::to_string(e.expires_at_ms)});
    }

    void persistAdmissionTx(const JobRunRecord* r,
                            const IdempotencyKey* ik,
                            const IdempotencyEntry* ie,
                            std::int64_t created_ms) {
        if (!sql_exec) return;
        std::lock_guard<std::mutex> lock(persist_mu);
        bool in_tx = false;
        try {
            sql_exec("BEGIN TRANSACTION", {});
            in_tx = true;
            if (r) {
                persistRunUnlocked(*r);
            }
            if (ik && ie) {
                persistIdempotencyUnlocked(*ik, *ie, created_ms);
            }
            sql_exec("COMMIT", {});
        } catch (...) {
            if (in_tx) {
                try {
                    sql_exec("ROLLBACK", {});
                } catch (...) {
                }
            }
            throw;
        }
    }

    void persistRun(const JobRunRecord& r) {
        if (!sql_exec) return;
        std::lock_guard<std::mutex> lock(persist_mu);
        persistRunUnlocked(r);
    }

    void persistRunBestEffort(const JobRunRecord& r) {
        try {
            persistRun(r);
        } catch (...) {
        }
    }

    // Never lets an older snapshot (e.g. delayed retry Queued) overwrite a newer
    // state (e.g. concurrent cancelRun() Cancelled) in the durable store.
    void persistRunOrderedBestEffort(const std::shared_ptr<RunEntry>& entry,
                                     const JobRunRecord& snapshot,
                                     std::uint64_t seq) {
        if (!sql_exec || !entry) return;
        std::lock_guard<std::mutex> seq_lock(entry->persist_seq_mu);
        if (seq < entry->persisted_seq) {
            return;
        }
        try {
            persistRun(snapshot);
            entry->persisted_seq = seq;
        } catch (...) {
        }
    }

    void persistStepBestEffort(const JobStepLog& s) {
        if (!sql_exec) return;
        try {
            execSql(
                "INSERT OR REPLACE INTO flapi_job_steps ("
                "run_id, step_index, step_name, status, started_at_ms, finished_at_ms, log_text) "
                "VALUES (?,?,?,?,?,?,?)",
                {s.run_id,
                 std::to_string(s.step_index),
                 s.step_name,
                 s.status,
                 std::to_string(s.started_at_ms),
                 std::to_string(s.finished_at_ms),
                 s.log_text});
        } catch (...) {
        }
    }

    void persistIdempotency(const IdempotencyKey& k, const IdempotencyEntry& e, std::int64_t created_ms) {
        if (!sql_exec) return;
        execSql(
            "INSERT OR REPLACE INTO flapi_job_idempotency ("
            "job_id, triggered_by, idempotency_key, request_fingerprint, run_id, created_at_ms, expires_at_ms) "
            "VALUES (?,?,?,?,?,?,?)",
            {k.job_id,
             k.triggered_by,
             k.key,
             e.request_fingerprint,
             e.run_id,
             std::to_string(created_ms),
             std::to_string(e.expires_at_ms)});
    }

    static bool isTerminal(JobRunStatus s) {
        return s == JobRunStatus::Succeeded || s == JobRunStatus::Failed ||
               s == JobRunStatus::Cancelled || s == JobRunStatus::Skipped;
    }

    void pruneMemoryLocked(std::int64_t now_ms) {
        std::set<std::string> pinned_runs;
        for (auto it = idempotency.begin(); it != idempotency.end();) {
            if (it->second.expires_at_ms < now_ms) {
                it = idempotency.erase(it);
            } else {
                pinned_runs.insert(it->second.run_id);
                ++it;
            }
        }
        std::size_t terminal_count = 0;
        for (const auto& id : run_order) {
            auto it = runs.find(id);
            if (it != runs.end() && isTerminal(it->second->record.status)) {
                ++terminal_count;
            }
        }
        if (terminal_count <= options.max_history_runs) {
            return;
        }
        std::size_t to_remove = terminal_count - options.max_history_runs;
        for (auto it = run_order.begin(); it != run_order.end() && to_remove > 0;) {
            auto rit = runs.find(*it);
            if (rit != runs.end() && isTerminal(rit->second->record.status) &&
                pinned_runs.count(*it) == 0) {
                runs.erase(rit);
                it = run_order.erase(it);
                --to_remove;
            } else {
                ++it;
            }
        }
    }

    JobScheduleState buildScheduleState(const JobConfig& cfg) {
        JobScheduleState st;
        const auto steady_now = std::chrono::steady_clock::now();
        const auto utc_now = std::chrono::system_clock::now();
        const std::int64_t cur_min =
            std::chrono::duration_cast<std::chrono::seconds>(utc_now.time_since_epoch()).count() / 60;
        for (std::size_t i = 0; i < cfg.triggers.size(); ++i) {
            const auto& t = cfg.triggers[i];
            if (t.kind != TriggerKind::Schedule) continue;
            if (!t.interval.empty()) {
                if (const auto d = parseTriggerInterval(t.interval)) {
                    st.intervals.push_back({*d, steady_now + *d});
                }
            } else if (!t.cron.empty()) {
                if (const auto c = CronSchedule::parse(t.cron)) {
                    std::int64_t last_fired = -1;
                    if (const auto pit = persisted_cron_minutes.find({cfg.id, i});
                        pit != persisted_cron_minutes.end()) {
                        last_fired = pit->second;
                    }
                    st.crons.push_back({i, *c, last_fired, last_fired >= 0 ? last_fired : cur_min - 1});
                }
            }
        }
        return st;
    }

    void validateJobConfig(JobConfig& cfg) {
        static const std::regex kIdRe("^[a-z][a-z0-9_-]{0,63}$");
        if (!std::regex_match(cfg.id, kIdRe)) {
            throw std::invalid_argument("invalid job id '" + cfg.id + "'");
        }
        if (cfg.name.empty()) {
            cfg.name = cfg.id;
        }
        if (trimAscii(cfg.runner).empty()) {
            throw std::invalid_argument("job '" + cfg.id + "' must specify a runner");
        }
        if (cfg.timeout_s < 1 || cfg.timeout_s > 86400) {
            throw std::invalid_argument("job '" + cfg.id + "' timeout_s must be in [1, 86400]");
        }
        if (cfg.max_retries < 0 || cfg.max_retries > 10) {
            throw std::invalid_argument("job '" + cfg.id + "' max_retries must be in [0, 10]");
        }
        if (cfg.retry_backoff_s < 1 || cfg.retry_backoff_s > 300) {
            throw std::invalid_argument("job '" + cfg.id + "' retry_backoff_s must be in [1, 300]");
        }
        if (cfg.runner == "sql_transform") {
            auto get_p = [&](const char* k) -> std::string {
                const auto it = cfg.params.find(k);
                return it == cfg.params.end() ? std::string() : trimAscii(it->second);
            };
            const std::string tcat = get_p("target_catalog");
            const std::string tsch = get_p("target_schema");
            const std::string ttbl = get_p("target_table");
            if (!tcat.empty() && !isSafeSqlIdentifier(tcat)) {
                throw std::invalid_argument("job '" + cfg.id + "' invalid target_catalog identifier");
            }
            if (!tsch.empty() && !isSafeSqlIdentifier(tsch)) {
                throw std::invalid_argument("job '" + cfg.id + "' invalid target_schema identifier");
            }
            if (!ttbl.empty() && !isSafeSqlIdentifier(ttbl)) {
                throw std::invalid_argument("job '" + cfg.id + "' invalid target_table identifier");
            }
        }
        const auto self_out = selfOutputTable(cfg);
        for (const auto& t : cfg.triggers) {
            if (t.debounce_s < 0 || t.debounce_s > 3600) {
                throw std::invalid_argument("job '" + cfg.id + "' debounce_s must be in [0, 3600]");
            }
            if (t.kind == TriggerKind::Schedule) {
                const bool has_cron = !trimAscii(t.cron).empty();
                const bool has_int = !trimAscii(t.interval).empty();
                if (has_cron == has_int) {
                    throw std::invalid_argument(
                        "job '" + cfg.id + "' schedule trigger must set exactly one of cron or interval");
                }
                if (has_cron) {
                    std::string err;
                    if (!CronSchedule::parse(t.cron, &err)) {
                        throw std::invalid_argument("job '" + cfg.id + "' invalid cron: " + err);
                    }
                } else {
                    if (!parseTriggerInterval(t.interval)) {
                        throw std::invalid_argument("job '" + cfg.id + "' invalid interval: " + t.interval);
                    }
                }
            } else if (t.kind == TriggerKind::DataEvent) {
                if (trimAscii(t.table).empty()) {
                    throw std::invalid_argument("job '" + cfg.id + "' data trigger must specify table");
                }
                if (self_out && tableRefMatches(t.table, *self_out)) {
                    throw std::invalid_argument(
                        "job '" + cfg.id + "' has a static self-trigger cycle on " + *self_out);
                }
            }
        }
    }

    JobTriggerResult triggerJobImpl(const std::string& job_id,
                                    TriggerKind trigger_kind,
                                    const std::string& triggered_by,
                                    const std::string& idempotency_key,
                                    const std::string& request_fingerprint,
                                    const std::string& chain_id,
                                    int chain_depth) {
        const std::int64_t now_ms = nowWallMs();
        std::shared_ptr<RunEntry> entry;
        std::shared_ptr<RunEntry> coalesced_existing;
        std::optional<IdempotencyKey> idem_key_opt;
        IdempotencyEntry idem_entry;
        bool is_coalesce_new = false;
        bool is_coalesce_merge = false;
        std::uint64_t admission_cancel_epoch = 0;

        {
            std::unique_lock<std::mutex> lock(mu);
            // Serialize concurrent admissions for the same job_id so Reject/Coalesce never race across Phase 2 persistence.
            admission_cv.wait(lock, [this, &job_id] {
                return admission_closed || stopping || job_reserving.count(job_id) == 0;
            });
            if (admission_closed || stopping) {
                return {JobTriggerOutcome::RejectedStopping, "", JobRunStatus::Skipped, "job engine stopping"};
            }
            admission_cancel_epoch = job_cancel_epoch[job_id];
            const auto jit = jobs.find(job_id);
            if (jit == jobs.end()) {
                return {JobTriggerOutcome::NotFound, "", JobRunStatus::Skipped, "job not found"};
            }
            const auto& cfg = jit->second;
            if (!cfg->enabled) {
                return {JobTriggerOutcome::RejectedDisabled, "", JobRunStatus::Skipped, "job is disabled"};
            }
            if (trigger_kind == TriggerKind::Api || trigger_kind == TriggerKind::Mcp) {
                const bool allowed = std::any_of(cfg->triggers.begin(), cfg->triggers.end(),
                                                 [trigger_kind](const JobTriggerConfig& t) {
                                                     return t.kind == trigger_kind;
                                                 });
                if (!allowed) {
                    return {JobTriggerOutcome::RejectedTriggerKind,
                            "",
                            JobRunStatus::Skipped,
                            "job does not allow " + triggerKindToString(trigger_kind) + " trigger"};
                }
            }

            // Purge expired idempotency entries in memory.
            if (!idempotency_key.empty()) {
                for (auto it = idempotency.begin(); it != idempotency.end();) {
                    if (it->second.expires_at_ms < now_ms) {
                        it = idempotency.erase(it);
                    } else {
                        ++it;
                    }
                }
                IdempotencyKey ik{job_id, triggered_by, idempotency_key};
                auto check_map = [&](const std::map<IdempotencyKey, IdempotencyEntry>& m)
                    -> std::optional<JobTriggerResult> {
                    const auto it = m.find(ik);
                    if (it == m.end() || it->second.expires_at_ms < now_ms) {
                        return std::nullopt;
                    }
                    if (it->second.request_fingerprint != request_fingerprint) {
                        return JobTriggerResult{JobTriggerOutcome::IdempotencyConflict,
                                                it->second.run_id,
                                                JobRunStatus::Skipped,
                                                "idempotency key reused with different request fingerprint"};
                    }
                    JobRunStatus st = JobRunStatus::Queued;
                    if (const auto rit = runs.find(it->second.run_id); rit != runs.end()) {
                        st = rit->second->record.status;
                    }
                    return JobTriggerResult{JobTriggerOutcome::IdempotencyReplay,
                                            it->second.run_id,
                                            st,
                                            "idempotent replay"};
                };
                if (const auto hit = check_map(idempotency)) return *hit;
                if (const auto hit = check_map(pending_idempotency)) return *hit;
                idem_key_opt = ik;
            }

            const std::size_t active = active_by_job[job_id];
            const std::size_t pending = pending_by_job[job_id];
            const auto coal_it = coalesced_next_by_job.find(job_id);
            const std::size_t global_pending =
                queue.size() + coalesced_next_by_job.size() + delayed_retries.size() + pending_reservations;

            bool has_backing_off_retry = false;
            for (const auto& dr : delayed_retries) {
                const auto rit = runs.find(dr.run_id);
                if (rit != runs.end() && rit->second->record.job_id == job_id) {
                    has_backing_off_retry = true;
                    break;
                }
            }

            if (cfg->concurrency_policy == ConcurrencyPolicy::Reject) {
                if (active > 0 || pending > 0 || coal_it != coalesced_next_by_job.end() || has_backing_off_retry) {
                    return {JobTriggerOutcome::RejectedBusy, "", JobRunStatus::Skipped, "job already active or queued"};
                }
            } else if (cfg->concurrency_policy == ConcurrencyPolicy::Coalesce) {
                if (coal_it != coalesced_next_by_job.end()) {
                    const auto rit = runs.find(coal_it->second);
                    if (rit != runs.end()) {
                        coalesced_existing = rit->second;
                        is_coalesce_merge = true;
                        coalesced_existing->record.chain_depth =
                            std::max(coalesced_existing->record.chain_depth, chain_depth);
                    }
                } else if (active == 0 && pending > 0) {
                    // Never coalesce a fresh trigger into a backing-off retry (attempt > 1 or next_attempt_at_ms > 0).
                    for (const auto& qid : queue) {
                        const auto rit = runs.find(qid);
                        if (rit != runs.end() && rit->second->record.job_id == job_id &&
                            rit->second->record.attempt == 1 && rit->second->record.next_attempt_at_ms == 0) {
                            coalesced_existing = rit->second;
                            is_coalesce_merge = true;
                            coalesced_existing->record.chain_depth =
                                std::max(coalesced_existing->record.chain_depth, chain_depth);
                            break;
                        }
                    }
                    if (!is_coalesce_merge) {
                        is_coalesce_new = true;
                    }
                } else if (active > 0 || has_backing_off_retry) {
                    is_coalesce_new = true;
                }
            }

            if (is_coalesce_merge) {
                if (idem_key_opt) {
                    idem_entry = IdempotencyEntry{request_fingerprint,
                                                  coalesced_existing->record.run_id,
                                                  now_ms + static_cast<std::int64_t>(options.idempotency_ttl_s) * 1000};
                    pending_idempotency[*idem_key_opt] = idem_entry;
                }
                job_reserving.insert(job_id);
                ++pending_reservations;
            } else {
                if (global_pending >= options.queue_depth) {
                    return {JobTriggerOutcome::QueueFull, "", JobRunStatus::Skipped, "job queue is full"};
                }
                entry = std::make_shared<RunEntry>();
                entry->snapshot = cfg;
                entry->is_coalesced_followup = is_coalesce_new;
                entry->record.run_id = newRunId();
                entry->record.job_id = cfg->id;
                entry->record.runner = cfg->runner;
                entry->record.definition_sha256 = computeDefinitionSha256(*cfg);
                entry->record.trigger_kind = trigger_kind;
                entry->record.triggered_by = triggered_by;
                entry->record.idempotency_key = idempotency_key;
                entry->record.request_fingerprint = request_fingerprint;
                entry->record.chain_id = chain_id;
                entry->record.chain_depth = chain_depth;
                entry->record.status = JobRunStatus::Queued;
                entry->record.attempt = 1;
                entry->record.created_at_ms = now_ms;
                job_reserving.insert(job_id);
                ++pending_reservations;
                // Keep entry private until Phase 3 commit so promoteCoalesced() can
                // never execute an unpersisted run during Phase 2.
                if (idem_key_opt) {
                    idem_entry = IdempotencyEntry{request_fingerprint,
                                                  entry->record.run_id,
                                                  now_ms + static_cast<std::int64_t>(options.idempotency_ttl_s) * 1000};
                    pending_idempotency[*idem_key_opt] = idem_entry;
                }
            }
        }

        // Phase 2: persist run + idempotency in a single SQL transaction outside mu_.
        std::string persist_err;
        bool persist_failed = false;
        try {
            if (is_coalesce_merge) {
                if (idem_key_opt) {
                    persistAdmissionTx(nullptr, &*idem_key_opt, &idem_entry, now_ms);
                }
            } else {
                persistAdmissionTx(&entry->record,
                                   idem_key_opt ? &*idem_key_opt : nullptr,
                                   idem_key_opt ? &idem_entry : nullptr,
                                   now_ms);
            }
        } catch (const std::exception& e) {
            persist_failed = true;
            persist_err = e.what();
        } catch (...) {
            persist_failed = true;
            persist_err = "unknown persistence error";
        }

        if (persist_failed) {
            {
                std::lock_guard<std::mutex> lock(mu);
                job_reserving.erase(job_id);
                if (pending_reservations > 0) --pending_reservations;
                if (idem_key_opt) {
                    pending_idempotency.erase(*idem_key_opt);
                }
            }
            admission_cv.notify_all();
            return {JobTriggerOutcome::PersistenceFailed,
                    "",
                    JobRunStatus::Skipped,
                    "failed to persist job run: " + persist_err};
        }

        // Phase 3: commit under mu_.
        bool cancelled_on_stop = false;
        bool enqueued_directly = false;
        JobRunRecord cancelled_record;
        std::uint64_t cancelled_seq = 0;
        {
            std::lock_guard<std::mutex> lock(mu);
            job_reserving.erase(job_id);
            if (pending_reservations > 0) --pending_reservations;
            if (idem_key_opt) {
                pending_idempotency.erase(*idem_key_opt);
                idempotency[*idem_key_opt] = idem_entry;
            }
            if (is_coalesce_merge) {
                admission_cv.notify_all();
                return {JobTriggerOutcome::Coalesced,
                        coalesced_existing->record.run_id,
                        coalesced_existing->record.status,
                        "coalesced into pending run"};
            }
            const bool removed_during_persist = (job_cancel_epoch[job_id] != admission_cancel_epoch);
            if (stopping || admission_closed || removed_during_persist) {
                entry->record.status = JobRunStatus::Cancelled;
                entry->record.finished_at_ms = nowWallMs();
                entry->record.error_message = removed_during_persist ? "job removed" : "job engine stopping";
                cancelled_seq = ++entry->state_seq;
                cancelled_record = entry->record;
                cancelled_on_stop = true;
                runs[entry->record.run_id] = entry;
                run_order.push_back(entry->record.run_id);
            } else {
                runs[entry->record.run_id] = entry;
                run_order.push_back(entry->record.run_id);
                bool has_active_pending_or_retry = (active_by_job[job_id] > 0 || pending_by_job[job_id] > 0);
                if (!has_active_pending_or_retry) {
                    for (const auto& dr : delayed_retries) {
                        const auto rit = runs.find(dr.run_id);
                        if (rit != runs.end() && rit->second->record.job_id == job_id) {
                            has_active_pending_or_retry = true;
                            break;
                        }
                    }
                }
                if (is_coalesce_new && has_active_pending_or_retry) {
                    coalesced_next_by_job[job_id] = entry->record.run_id;
                } else {
                    ++pending_by_job[job_id];
                    queue.push_back(entry->record.run_id);
                    enqueued_directly = true;
                }
            }
        }
        admission_cv.notify_all();

        if (cancelled_on_stop) {
            persistRunOrderedBestEffort(entry, cancelled_record, cancelled_seq);
            return {JobTriggerOutcome::RejectedStopping, "", JobRunStatus::Cancelled, "job engine stopping"};
        }
        if (enqueued_directly) {
            worker_cv.notify_all();
        }
        if (!is_coalesce_new) {
            return {JobTriggerOutcome::Accepted, entry->record.run_id, JobRunStatus::Queued, "accepted"};
        }
        return {JobTriggerOutcome::Coalesced, entry->record.run_id, JobRunStatus::Queued,
                "coalesced into new pending follow-up run"};
    }

    void workerLoop() {
        for (;;) {
            std::shared_ptr<RunEntry> entry;
            std::shared_ptr<IJobRunner> runner;
            std::shared_ptr<AttemptControl> ctrl;
            std::int64_t started_ms = 0;
            int step_index = 0;
            std::string step_name;
            bool skip_as_cancelled = false;
            std::string missing_runner_error;
            JobRunRecord snapshot_record;
            std::uint64_t snapshot_seq = 0;

            {
                std::unique_lock<std::mutex> lock(mu);
                auto findRunnable = [this]() -> std::optional<std::size_t> {
                    for (std::size_t i = 0; i < queue.size(); ++i) {
                        const auto rit = runs.find(queue[i]);
                        if (rit == runs.end()) return i;
                        const auto& jid = rit->second->record.job_id;
                        if (stopping || rit->second->explicitly_cancelled || active_by_job[jid] == 0) {
                            return i;
                        }
                    }
                    return std::nullopt;
                };
                worker_cv.wait(lock, [this, &findRunnable] {
                    return stopping || findRunnable().has_value();
                });
                const auto idx_opt = findRunnable();
                if (!idx_opt) {
                    if (stopping) return;
                    continue;
                }
                const auto qit = queue.begin() + static_cast<std::ptrdiff_t>(*idx_opt);
                const std::string rid = *qit;
                queue.erase(qit);
                auto rit = runs.find(rid);
                if (rit == runs.end()) {
                    continue;
                }
                entry = rit->second;
                if (pending_by_job[entry->record.job_id] > 0) {
                    --pending_by_job[entry->record.job_id];
                }
                if (entry->explicitly_cancelled || stopping) {
                    entry->record.status = JobRunStatus::Cancelled;
                    entry->record.finished_at_ms = nowWallMs();
                    entry->record.error_message = stopping ? "job engine stopped" : "cancelled before start";
                    snapshot_seq = ++entry->state_seq;
                    snapshot_record = entry->record;
                    skip_as_cancelled = true;
                } else {
                    const auto runner_it = runners.find(entry->snapshot->runner);
                    if (runner_it == runners.end()) {
                        missing_runner_error = "unknown runner: " + entry->snapshot->runner;
                        entry->record.status = JobRunStatus::Failed;
                        entry->record.finished_at_ms = nowWallMs();
                        entry->record.error_message = missing_runner_error;
                        snapshot_seq = ++entry->state_seq;
                        snapshot_record = entry->record;
                    } else {
                        runner = runner_it->second;
                        ctrl = std::make_shared<AttemptControl>();
                        entry->attempt_ctrl = ctrl;
                        entry->deadline =
                            std::chrono::steady_clock::now() + std::chrono::seconds(entry->snapshot->timeout_s);
                        started_ms = nowWallMs();
                        entry->record.status = JobRunStatus::Running;
                        if (entry->record.started_at_ms == 0) {
                            entry->record.started_at_ms = started_ms;
                        }
                        entry->record.next_attempt_at_ms = 0;
                        step_index = static_cast<int>(entry->steps.size());
                        step_name = "attempt_" + std::to_string(entry->record.attempt);
                        JobStepLog step;
                        step.run_id = entry->record.run_id;
                        step.step_index = step_index;
                        step.step_name = step_name;
                        step.status = "running";
                        step.started_at_ms = started_ms;
                        entry->steps.push_back(std::move(step));
                        ++active_by_job[entry->record.job_id];
                        snapshot_seq = ++entry->state_seq;
                        snapshot_record = entry->record;
                    }
                }
            }

            if (skip_as_cancelled || !missing_runner_error.empty()) {
                persistRunOrderedBestEffort(entry, snapshot_record, snapshot_seq);
                promoteCoalesced(entry->record.job_id);
                worker_cv.notify_all();
                continue;
            }

            persistRunOrderedBestEffort(entry, snapshot_record, snapshot_seq);
            JobStepLog initial_step;
            {
                std::lock_guard<std::mutex> lock(mu);
                initial_step = entry->steps[step_index];
            }
            persistStepBestEffort(initial_step);

            auto last_flush_ms = std::make_shared<std::atomic<std::int64_t>>(nowWallMs());
            auto bytes_since_flush = std::make_shared<std::atomic<std::size_t>>(0);

            auto append_log = [this, entry, step_index, last_flush_ms, bytes_since_flush](
                                  const std::string& /*s_name*/, const std::string& line) {
                std::optional<JobStepLog> flush_copy;
                {
                    std::lock_guard<std::mutex> lock(mu);
                    if (entry->log_truncated) return;
                    auto& step = entry->steps[step_index];
                    std::string chunk = line;
                    if (!chunk.empty() && chunk.back() != '\n') chunk.push_back('\n');
                    if (entry->total_log_bytes + chunk.size() > options.max_log_bytes_per_run) {
                        const std::size_t rem = options.max_log_bytes_per_run > entry->total_log_bytes
                                                    ? (options.max_log_bytes_per_run - entry->total_log_bytes)
                                                    : 0;
                        if (rem > 0) {
                            const std::string safe_prefix = clampUtf8Bytes(chunk, rem);
                            step.log_text.append(safe_prefix);
                            entry->total_log_bytes += safe_prefix.size();
                        }
                        step.log_text.append("\n[truncated]");
                        entry->log_truncated = true;
                        flush_copy = step;
                    } else {
                        step.log_text.append(chunk);
                        entry->total_log_bytes += chunk.size();
                        bytes_since_flush->fetch_add(chunk.size());
                        const std::int64_t now = nowWallMs();
                        if (bytes_since_flush->load() >= kFlushLogBytesThreshold ||
                            now - last_flush_ms->load() >= kFlushLogInterval.count()) {
                            last_flush_ms->store(now);
                            bytes_since_flush->store(0);
                            flush_copy = step;
                        }
                    }
                }
                if (flush_copy) {
                    persistStepBestEffort(*flush_copy);
                }
            };

            const std::string cid = entry->record.chain_id;
            const int cdepth = entry->record.chain_depth;
            JobContext ctx{
                entry->record.run_id,
                entry->record.job_id,
                entry->record.definition_sha256,
                cid,
                cdepth,
                entry->record.attempt,
                entry->record.trigger_kind,
                entry->record.triggered_by,
                entry->snapshot->params,
                ctrl->cancelled,
                [ctrl](std::function<void()> fn) { ctrl->setInterrupt(std::move(fn)); },
                append_log,
                [this, cid, cdepth](const std::string& table_ref, const std::string& event) {
                    notifyDataEventImpl(table_ref, event, cid, cdepth + 1);
                }
            };

            JobOutcome outcome;
            std::optional<std::string> guard_error;
            if (pre_attempt_guard) {
                try {
                    guard_error = pre_attempt_guard(snapshot_record);
                } catch (const std::exception& e) {
                    guard_error = std::string("pre-attempt guard failed: ") + e.what();
                } catch (...) {
                    guard_error = "pre-attempt guard threw unknown exception";
                }
            }
            if (guard_error && !guard_error->empty()) {
                outcome.ok = false;
                outcome.error_message = *guard_error;
                append_log("guard", outcome.error_message);
            } else {
                try {
                    outcome = runner->run(ctx);
                } catch (const std::exception& e) {
                    outcome.ok = false;
                    outcome.error_message = e.what();
                } catch (...) {
                    outcome.ok = false;
                    outcome.error_message = "job runner threw an unknown exception";
                }
            }

            // Ensure any in-flight interrupt callback finishes before step cleanup.
            ctrl->setInterrupt(nullptr);

            const std::int64_t finished_ms = nowWallMs();
            bool should_retry = false;
            bool should_prune = false;
            JobRunRecord final_record;
            std::uint64_t final_seq = 0;
            JobStepLog final_step;
            std::string job_id = entry->record.job_id;
            {
                std::lock_guard<std::mutex> lock(mu);
                if (active_by_job[job_id] > 0) {
                    --active_by_job[job_id];
                }
                const bool timed_out = ctrl->timed_out.load();
                const bool exp_cancel = entry->explicitly_cancelled;
                entry->attempt_ctrl.reset();
                auto& step = entry->steps[step_index];
                step.finished_at_ms = finished_ms;

                if (exp_cancel) {
                    entry->record.status = JobRunStatus::Cancelled;
                    entry->record.finished_at_ms = finished_ms;
                    entry->record.duration_ms = std::max<std::int64_t>(0, finished_ms - entry->record.started_at_ms);
                    entry->record.error_message = "cancelled";
                    step.status = "cancelled";
                } else if (timed_out) {
                    const std::string msg = "timed out after " + std::to_string(entry->snapshot->timeout_s) + "s";
                    step.status = "failed";
                    entry->record.error_message = msg;
                    if (entry->record.attempt <= entry->snapshot->max_retries && !stopping) {
                        should_retry = true;
                    } else {
                        entry->record.status = JobRunStatus::Failed;
                        entry->record.finished_at_ms = finished_ms;
                        entry->record.duration_ms =
                            std::max<std::int64_t>(0, finished_ms - entry->record.started_at_ms);
                    }
                } else if (!outcome.ok) {
                    step.status = "failed";
                    entry->record.error_message = clampUtf8Bytes(outcome.error_message, kMaxErrorBytes);
                    entry->record.rows_affected = outcome.rows_affected;
                    entry->record.summary_json = clampSummaryJson(outcome.summary_json, kMaxSummaryBytes);
                    if (entry->record.attempt <= entry->snapshot->max_retries && !stopping) {
                        should_retry = true;
                    } else {
                        entry->record.status = JobRunStatus::Failed;
                        entry->record.finished_at_ms = finished_ms;
                        entry->record.duration_ms =
                            std::max<std::int64_t>(0, finished_ms - entry->record.started_at_ms);
                    }
                } else {
                    entry->record.status = JobRunStatus::Succeeded;
                    entry->record.finished_at_ms = finished_ms;
                    entry->record.duration_ms = std::max<std::int64_t>(0, finished_ms - entry->record.started_at_ms);
                    entry->record.rows_affected = outcome.rows_affected;
                    entry->record.summary_json = clampSummaryJson(outcome.summary_json, kMaxSummaryBytes);
                    entry->record.error_message.clear();
                    step.status = "succeeded";
                }

                if (should_retry) {
                    const int exp = std::min(10, entry->record.attempt - 1);
                    const std::int64_t backoff_s =
                        std::min<std::int64_t>(300, static_cast<std::int64_t>(entry->snapshot->retry_backoff_s) << exp);
                    const std::int64_t next_ms = finished_ms + backoff_s * 1000;
                    entry->record.attempt += 1;
                    entry->record.status = JobRunStatus::Queued;
                    entry->record.next_attempt_at_ms = next_ms;
                    delayed_retries.push_back(DelayedRetry{entry->record.run_id, next_ms});
                    sched_cv.notify_one();
                } else {
                    ++completed_since_prune;
                    if (completed_since_prune >= kPruneEveryCompletedRuns) {
                        completed_since_prune = 0;
                        should_prune = true;
                    }
                    pruneMemoryLocked(finished_ms);
                }
                final_seq = ++entry->state_seq;
                final_record = entry->record;
                final_step = step;
            }

            persistStepBestEffort(final_step);
            persistRunOrderedBestEffort(entry, final_record, final_seq);
            if (should_prune && sql_exec) {
                try {
                    std::lock_guard<std::mutex> lock(persist_mu);
                    pruneLockedStore(finished_ms);
                } catch (...) {
                }
            }
            if (!should_retry) {
                promoteCoalesced(job_id);
            }
            worker_cv.notify_all();
        }
    }

    void notifyDataEventImpl(const std::string& table_ref,
                             const std::string& event,
                             const std::string& chain_id,
                             int chain_depth) {
        if (chain_depth >= kMaxEventChainDepth) {
            CROW_LOG_WARNING << "JobEngine: dropping data event on " << table_ref << " (" << event
                             << ") — chain_depth " << chain_depth << " reached max " << kMaxEventChainDepth;
            return;
        }
        const std::string actor = "event:" + table_ref + ":" + event;
        std::vector<std::string> immediate_jobs;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (admission_closed || stopping) {
                return;
            }
            const auto steady_now = std::chrono::steady_clock::now();
            for (const auto& [job_id, cfg] : jobs) {
                if (!cfg->enabled) continue;
                for (const auto& t : cfg->triggers) {
                    if (t.kind != TriggerKind::DataEvent) continue;
                    if (!tableRefMatches(t.table, table_ref) || !eventMatches(t.event, event)) {
                        continue;
                    }
                    if (t.debounce_s > 0) {
                        auto& db = debounce_timers[job_id];
                        db.fire_at = steady_now + std::chrono::seconds(t.debounce_s);
                        db.triggered_by = actor;
                        db.chain_id = chain_id;
                        db.chain_depth = std::max(db.chain_depth, chain_depth);
                        sched_cv.notify_one();
                    } else {
                        immediate_jobs.push_back(job_id);
                    }
                    break;  // Trigger each matching job at most once per event.
                }
            }
        }
        for (const auto& job_id : immediate_jobs) {
            triggerJobImpl(job_id, TriggerKind::DataEvent, actor, "", "", chain_id, chain_depth);
        }
    }

    void promoteCoalesced(const std::string& job_id) {
        bool woke = false;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (stopping || active_by_job[job_id] > 0) {
                return;
            }
            const auto cit = coalesced_next_by_job.find(job_id);
            if (cit == coalesced_next_by_job.end()) {
                return;
            }
            const std::string next_rid = cit->second;
            coalesced_next_by_job.erase(cit);
            const auto rit = runs.find(next_rid);
            if (rit == runs.end() || rit->second->explicitly_cancelled) {
                return;
            }
            ++pending_by_job[job_id];
            queue.push_back(next_rid);
            woke = true;
        }
        if (woke) {
            worker_cv.notify_one();
        }
    }

    void schedulerLoop() {
        for (;;) {
            struct PendingTrigger {
                std::string job_id;
                TriggerKind kind;
                std::string triggered_by;
                std::string chain_id;
                int chain_depth = 0;
                std::size_t cron_trigger_index = 0;
                std::int64_t cron_utc_min = -1;
            };
            std::vector<PendingTrigger> to_fire;
            std::vector<std::shared_ptr<AttemptControl>> to_timeout;
            std::vector<std::tuple<std::shared_ptr<RunEntry>, JobRunRecord, std::uint64_t>> promoted_retries;
            bool woke_workers = false;

            {
                std::unique_lock<std::mutex> lock(mu);
                sched_cv.wait_for(lock, options.tick_interval, [this] { return stopping; });
                if (stopping) {
                    return;
                }
                const auto steady_now = std::chrono::steady_clock::now();
                const auto utc_now = std::chrono::system_clock::now();
                const std::int64_t wall_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(utc_now.time_since_epoch()).count();
                const std::int64_t cur_min =
                    std::chrono::duration_cast<std::chrono::seconds>(utc_now.time_since_epoch()).count() / 60;

                // 1. Monotonic timeouts on running attempts.
                for (auto& [rid, entry] : runs) {
                    if (entry->record.status == JobRunStatus::Running && entry->attempt_ctrl &&
                        steady_now >= entry->deadline && !entry->attempt_ctrl->cancelled.load()) {
                        to_timeout.push_back(entry->attempt_ctrl);
                    }
                }

                // 2. Promote due delayed retries.
                for (auto it = delayed_retries.begin(); it != delayed_retries.end();) {
                    if (wall_ms >= it->run_at_ms) {
                        const auto rit = runs.find(it->run_id);
                        if (rit != runs.end() && !rit->second->explicitly_cancelled) {
                            rit->second->record.next_attempt_at_ms = 0;
                            ++pending_by_job[rit->second->record.job_id];
                            queue.push_back(it->run_id);
                            const auto seq = ++rit->second->state_seq;
                            promoted_retries.emplace_back(rit->second, rit->second->record, seq);
                            woke_workers = true;
                        }
                        it = delayed_retries.erase(it);
                    } else {
                        ++it;
                    }
                }

                if (!admission_closed) {
                    // 3. Fire due debounced data-event triggers.
                    for (auto it = debounce_timers.begin(); it != debounce_timers.end();) {
                        if (steady_now >= it->second.fire_at) {
                            to_fire.push_back({it->first,
                                               TriggerKind::DataEvent,
                                               it->second.triggered_by,
                                               it->second.chain_id,
                                               it->second.chain_depth});
                            it = debounce_timers.erase(it);
                        } else {
                            ++it;
                        }
                    }

                    // 4. Fire due interval and cron schedules.
                    if (options.enabled) {
                        for (auto& [job_id, st] : schedules) {
                            const auto jit = jobs.find(job_id);
                            if (jit == jobs.end() || !jit->second->enabled) {
                                continue;
                            }
                            for (auto& slot : st.intervals) {
                                if (steady_now >= slot.next_fire) {
                                    to_fire.push_back({job_id, TriggerKind::Schedule, "scheduler", "", 0});
                                    slot.next_fire = steady_now + slot.interval;
                                }
                            }
                            for (auto& slot : st.crons) {
                                if (cur_min <= slot.last_seen_minute) {
                                    // Backward wall-clock jump: never re-fire already-seen slot.
                                    continue;
                                }
                                const auto prev_seen = std::chrono::system_clock::time_point(
                                    std::chrono::minutes(slot.last_seen_minute));
                                if (slot.last_fired_minute == cur_min) {
                                    slot.last_seen_minute = cur_min;
                                    continue;
                                }
                                // Misfire coalescing: fire at most ONCE if any scheduled minute in
                                // (prev_seen, utc_now] matched (downtime or forward clock jump).
                                // Only advance last_fired_minute / last_seen_minute after admission succeeds.
                                const auto next_due = slot.schedule.nextFireAfter(prev_seen);
                                if (next_due && *next_due <= utc_now) {
                                    to_fire.push_back({job_id, TriggerKind::Schedule, "scheduler", "", 0,
                                                       slot.trigger_index, cur_min});
                                } else {
                                    slot.last_seen_minute = cur_min;
                                }
                            }
                        }
                    }
                }
            }

            for (const auto& [entry, r, seq] : promoted_retries) {
                persistRunOrderedBestEffort(entry, r, seq);
            }
            if (woke_workers) {
                worker_cv.notify_all();
            }
            for (auto& ctrl : to_timeout) {
                ctrl->triggerCancel(/*is_timeout=*/true);
            }
            for (const auto& pt : to_fire) {
                const auto res =
                    triggerJobImpl(pt.job_id, pt.kind, pt.triggered_by, "", "", pt.chain_id, pt.chain_depth);
                if (pt.cron_utc_min >= 0 &&
                    (res.outcome == JobTriggerOutcome::Accepted || res.outcome == JobTriggerOutcome::Coalesced)) {
                    {
                        std::lock_guard<std::mutex> lock(mu);
                        persisted_cron_minutes[{pt.job_id, pt.cron_trigger_index}] = pt.cron_utc_min;
                        if (const auto sit = schedules.find(pt.job_id); sit != schedules.end()) {
                            for (auto& slot : sit->second.crons) {
                                if (slot.trigger_index == pt.cron_trigger_index) {
                                    slot.last_fired_minute = pt.cron_utc_min;
                                    slot.last_seen_minute = pt.cron_utc_min;
                                    break;
                                }
                            }
                        }
                    }
                    persistScheduleSlotBestEffort(pt.job_id, pt.cron_trigger_index, pt.cron_utc_min);
                }
            }
        }
    }
};

JobEngine::JobEngine(Options options,
                     SqlExec sql_exec,
                     std::shared_ptr<ConfigManager> config_manager,
                     std::shared_ptr<DatabaseManager> db_manager,
                     std::shared_ptr<CacheManager> cache_manager,
                     SqlTransformExecutor sql_transform_executor,
                     PreAttemptGuard pre_attempt_guard)
    : impl_(std::make_shared<Impl>(std::move(options),
                                   std::move(sql_exec),
                                   std::move(config_manager),
                                   std::move(db_manager),
                                   std::move(cache_manager),
                                   std::move(sql_transform_executor),
                                   std::move(pre_attempt_guard))) {}

JobEngine::~JobEngine() {
    stop();
}

void JobEngine::start() {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->started || impl_->stopping) {
        return;
    }
    impl_->started = true;
    auto self = impl_;
    for (std::size_t i = 0; i < impl_->options.workers; ++i) {
        ++impl_->running_threads;
        impl_->workers.emplace_back([self] {
            self->workerLoop();
            {
                std::lock_guard<std::mutex> lock(self->mu);
                if (self->running_threads > 0) --self->running_threads;
            }
            self->stop_cv.notify_all();
        });
    }
    ++impl_->running_threads;
    impl_->scheduler_thread = std::thread([self] {
        self->schedulerLoop();
        {
            std::lock_guard<std::mutex> lock(self->mu);
            if (self->running_threads > 0) --self->running_threads;
        }
        self->stop_cv.notify_all();
    });
}

void JobEngine::closeAdmission() {
    std::unique_lock<std::mutex> lock(impl_->mu);
    impl_->admission_closed = true;
    impl_->admission_cv.notify_all();
    impl_->admission_cv.wait(lock, [this] { return impl_->pending_reservations == 0; });
}

bool JobEngine::stop() {
    const auto deadline = std::chrono::steady_clock::now() + impl_->options.shutdown_timeout;
    std::vector<std::shared_ptr<AttemptControl>> to_cancel;
    std::vector<std::thread> workers;
    std::thread sched;
    std::vector<std::tuple<std::shared_ptr<RunEntry>, JobRunRecord, std::uint64_t>> cancelled_pending;
    {
        std::unique_lock<std::mutex> lock(impl_->mu);
        if (impl_->stopping) {
            impl_->stop_cv.wait(lock, [this] { return impl_->stop_completed; });
            return impl_->all_threads_joined;
        }
        impl_->admission_closed = true;
        impl_->stopping = true;
        impl_->admission_cv.notify_all();
        for (auto& [rid, entry] : impl_->runs) {
            if (entry->record.status == JobRunStatus::Running || entry->record.status == JobRunStatus::Queued) {
                entry->explicitly_cancelled = true;
                if (entry->attempt_ctrl) {
                    to_cancel.push_back(entry->attempt_ctrl);
                } else if (entry->record.status == JobRunStatus::Queued) {
                    entry->record.status = JobRunStatus::Cancelled;
                    entry->record.finished_at_ms = nowWallMs();
                    entry->record.next_attempt_at_ms = 0;
                    entry->record.error_message = "job engine stopped";
                    const auto seq = ++entry->state_seq;
                    cancelled_pending.emplace_back(entry, entry->record, seq);
                }
            }
        }
        impl_->queue.clear();
        impl_->pending_by_job.clear();
        impl_->coalesced_next_by_job.clear();
        impl_->delayed_retries.clear();
        impl_->debounce_timers.clear();
        workers = std::move(impl_->workers);
        sched = std::move(impl_->scheduler_thread);
    }
    impl_->worker_cv.notify_all();
    impl_->sched_cv.notify_all();
    for (const auto& [entry, rec, seq] : cancelled_pending) {
        impl_->persistRunOrderedBestEffort(entry, rec, seq);
    }
    // Mark all cancelled immediately, then fire each interrupt hook on a detached
    // thread so a wedged hook can never delay other hooks or block stop() past shutdown_timeout.
    for (auto& ctrl : to_cancel) {
        ctrl->cancelled.store(true);
        std::thread([ctrl]() {
            ctrl->triggerCancel(/*is_timeout=*/false);
        }).detach();
    }

    bool joined_all = false;
    {
        std::unique_lock<std::mutex> lock(impl_->mu);
        joined_all = impl_->stop_cv.wait_until(lock, deadline, [this] {
            return impl_->running_threads == 0;
        });
        impl_->all_threads_joined = joined_all;
        impl_->stop_completed = true;
    }
    impl_->stop_cv.notify_all();
    if (joined_all) {
        if (sched.joinable()) sched.join();
        for (auto& w : workers) {
            if (w.joinable()) w.join();
        }
    } else {
        // Threads still hold shared_ptr<Impl> so detaching on overrun avoids terminate() and UAF.
        if (sched.joinable()) sched.detach();
        for (auto& w : workers) {
            if (w.joinable()) w.detach();
        }
    }
    return joined_all;
}

void JobEngine::registerRunner(const std::string& type, std::shared_ptr<IJobRunner> runner) {
    if (type.empty() || !runner) {
        throw std::invalid_argument("registerRunner requires non-empty type and non-null runner");
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->runners[type] = std::move(runner);
}

bool JobEngine::hasRunner(const std::string& type) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->runners.count(type) != 0;
}

void JobEngine::upsertJob(JobConfig config) {
    impl_->validateJobConfig(config);
    auto snap = std::make_shared<const JobConfig>(config);
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto sched = impl_->buildScheduleState(config);
    impl_->jobs[config.id] = std::move(snap);
    impl_->schedules[config.id] = std::move(sched);
    impl_->sched_cv.notify_one();
}

bool JobEngine::removeJob(const std::string& job_id, bool cancel_active) {
    std::vector<std::shared_ptr<AttemptControl>> to_cancel;
    std::vector<std::tuple<std::shared_ptr<RunEntry>, JobRunRecord, std::uint64_t>> cancelled_pending;
    bool existed = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        existed = impl_->jobs.erase(job_id) > 0;
        impl_->schedules.erase(job_id);
        impl_->debounce_timers.erase(job_id);
        if (cancel_active) {
            ++impl_->job_cancel_epoch[job_id];
            for (auto qit = impl_->queue.begin(); qit != impl_->queue.end();) {
                const auto rit = impl_->runs.find(*qit);
                if (rit != impl_->runs.end() && rit->second->record.job_id == job_id) {
                    qit = impl_->queue.erase(qit);
                    if (impl_->pending_by_job[job_id] > 0) --impl_->pending_by_job[job_id];
                } else {
                    ++qit;
                }
            }
            for (auto dit = impl_->delayed_retries.begin(); dit != impl_->delayed_retries.end();) {
                const auto rit = impl_->runs.find(dit->run_id);
                if (rit != impl_->runs.end() && rit->second->record.job_id == job_id) {
                    dit = impl_->delayed_retries.erase(dit);
                } else {
                    ++dit;
                }
            }
            impl_->coalesced_next_by_job.erase(job_id);
            for (auto& [rid, entry] : impl_->runs) {
                if (entry->record.job_id == job_id &&
                    (entry->record.status == JobRunStatus::Running || entry->record.status == JobRunStatus::Queued)) {
                    entry->explicitly_cancelled = true;
                    if (entry->attempt_ctrl) {
                        to_cancel.push_back(entry->attempt_ctrl);
                    } else if (entry->record.status == JobRunStatus::Queued) {
                        entry->record.status = JobRunStatus::Cancelled;
                        entry->record.finished_at_ms = nowWallMs();
                        entry->record.next_attempt_at_ms = 0;
                        entry->record.error_message = "job removed";
                        const auto seq = ++entry->state_seq;
                        cancelled_pending.emplace_back(entry, entry->record, seq);
                    }
                }
            }
        }
    }
    for (const auto& [entry, rec, seq] : cancelled_pending) {
        impl_->persistRunOrderedBestEffort(entry, rec, seq);
    }
    for (auto& ctrl : to_cancel) {
        ctrl->triggerCancel(/*is_timeout=*/false);
    }
    return existed;
}

std::vector<JobConfig> JobEngine::listJobs() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    std::vector<JobConfig> out;
    out.reserve(impl_->jobs.size());
    for (const auto& [id, ptr] : impl_->jobs) {
        out.push_back(*ptr);
    }
    return out;
}

std::optional<JobConfig> JobEngine::getJob(const std::string& job_id) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto it = impl_->jobs.find(job_id);
    if (it == impl_->jobs.end()) {
        return std::nullopt;
    }
    return *it->second;
}

bool JobEngine::hasActiveRuns(const std::string& job_id) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto ait = impl_->active_by_job.find(job_id);
    const auto pit = impl_->pending_by_job.find(job_id);
    if ((ait != impl_->active_by_job.end() && ait->second > 0) ||
        (pit != impl_->pending_by_job.end() && pit->second > 0) ||
        impl_->coalesced_next_by_job.count(job_id) != 0 ||
        impl_->job_reserving.count(job_id) != 0) {
        return true;
    }
    for (const auto& dr : impl_->delayed_retries) {
        const auto rit = impl_->runs.find(dr.run_id);
        if (rit != impl_->runs.end() && rit->second->record.job_id == job_id) {
            return true;
        }
    }
    return false;
}

JobTriggerResult JobEngine::triggerJob(const std::string& job_id,
                                       TriggerKind trigger_kind,
                                       const std::string& triggered_by,
                                       const std::string& idempotency_key,
                                       const std::string& request_fingerprint,
                                       const std::string& chain_id,
                                       int chain_depth) {
    return impl_->triggerJobImpl(job_id,
                                 trigger_kind,
                                 triggered_by,
                                 idempotency_key,
                                 request_fingerprint,
                                 chain_id,
                                 chain_depth);
}

void JobEngine::notifyDataEvent(const std::string& table_ref,
                                const std::string& event,
                                const std::string& chain_id,
                                int chain_depth) {
    impl_->notifyDataEventImpl(table_ref, event, chain_id, chain_depth);
}

bool JobEngine::cancelRun(const std::string& run_id) {
    std::shared_ptr<AttemptControl> ctrl;
    std::shared_ptr<RunEntry> entry_ref;
    bool cancelled_queued = false;
    JobRunRecord updated;
    std::uint64_t updated_seq = 0;
    std::string job_id;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        const auto it = impl_->runs.find(run_id);
        if (it == impl_->runs.end()) {
            return false;
        }
        auto& entry = it->second;
        if (Impl::isTerminal(entry->record.status)) {
            return false;
        }
        entry->explicitly_cancelled = true;
        job_id = entry->record.job_id;
        entry_ref = entry;
        if (entry->attempt_ctrl) {
            ctrl = entry->attempt_ctrl;
        } else {
            // Remove from queue_, delayed_retries_, or coalesced_next_by_job immediately.
            for (auto qit = impl_->queue.begin(); qit != impl_->queue.end();) {
                if (*qit == run_id) {
                    qit = impl_->queue.erase(qit);
                    if (impl_->pending_by_job[job_id] > 0) --impl_->pending_by_job[job_id];
                } else {
                    ++qit;
                }
            }
            for (auto dit = impl_->delayed_retries.begin(); dit != impl_->delayed_retries.end();) {
                if (dit->run_id == run_id) {
                    dit = impl_->delayed_retries.erase(dit);
                } else {
                    ++dit;
                }
            }
            auto cit = impl_->coalesced_next_by_job.find(job_id);
            if (cit != impl_->coalesced_next_by_job.end() && cit->second == run_id) {
                impl_->coalesced_next_by_job.erase(cit);
            }
            entry->record.status = JobRunStatus::Cancelled;
            entry->record.finished_at_ms = nowWallMs();
            entry->record.next_attempt_at_ms = 0;
            entry->record.error_message = "cancelled";
            updated_seq = ++entry->state_seq;
            updated = entry->record;
            cancelled_queued = true;
        }
    }
    if (ctrl) {
        ctrl->triggerCancel(/*is_timeout=*/false);
        return true;
    }
    if (cancelled_queued) {
        impl_->persistRunOrderedBestEffort(entry_ref, updated, updated_seq);
        impl_->promoteCoalesced(job_id);
    }
    return true;
}

std::vector<JobRunRecord> JobEngine::listRuns(const std::string& job_id, std::size_t limit) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    std::vector<JobRunRecord> out;
    for (auto it = impl_->run_order.rbegin(); it != impl_->run_order.rend() && out.size() < limit; ++it) {
        const auto rit = impl_->runs.find(*it);
        if (rit == impl_->runs.end()) continue;
        if (!job_id.empty() && rit->second->record.job_id != job_id) continue;
        out.push_back(rit->second->record);
    }
    return out;
}

std::optional<JobRunRecord> JobEngine::getRun(const std::string& run_id) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto it = impl_->runs.find(run_id);
    if (it == impl_->runs.end()) {
        return std::nullopt;
    }
    return it->second->record;
}

std::vector<JobStepLog> JobEngine::getRunLogs(const std::string& run_id) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto it = impl_->runs.find(run_id);
    if (it == impl_->runs.end()) {
        return {};
    }
    return it->second->steps;
}

std::optional<std::chrono::system_clock::time_point> JobEngine::nextScheduledRun(const std::string& job_id) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto jit = impl_->jobs.find(job_id);
    if (jit == impl_->jobs.end() || !jit->second->enabled) {
        return std::nullopt;
    }
    const auto sit = impl_->schedules.find(job_id);
    if (sit == impl_->schedules.end()) {
        return std::nullopt;
    }
    const auto steady_now = std::chrono::steady_clock::now();
    const auto utc_now = std::chrono::system_clock::now();
    std::optional<std::chrono::system_clock::time_point> best;
    auto consider = [&](std::chrono::system_clock::time_point tp) {
        if (!best || tp < *best) best = tp;
    };
    for (const auto& slot : sit->second.intervals) {
        const auto rem = slot.next_fire > steady_now ? (slot.next_fire - steady_now) : std::chrono::steady_clock::duration::zero();
        consider(utc_now + std::chrono::duration_cast<std::chrono::system_clock::duration>(rem));
    }
    for (const auto& slot : sit->second.crons) {
        if (const auto next = slot.schedule.nextFireAfter(utc_now)) {
            consider(*next);
        }
    }
    return best;
}

}  // namespace flapi
