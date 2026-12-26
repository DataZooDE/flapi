#include <argparse/argparse.hpp>
#include <exception>
#include <fstream>
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <cerrno>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif
#include <atomic>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#endif

#include "api_server.hpp"
#include "usable_cpus.hpp"
#include "archive_io.hpp"
#include "auth_middleware.hpp"
#include "bundle_locator.hpp"
#include "config_manager.hpp"
#include "flapi_log_handler.hpp"
#include "flapi_tracing.hpp"
#include "database_manager.hpp"
#include "pack.hpp"
#include <optional>
#include "flapi_telemetry.hpp"
#include "rate_limit_middleware.hpp"
#include "config_token_utils.hpp"
#include "credential_manager.hpp"
#include "security_auditor.hpp"
#include "selfpath.hpp"
#include "vfs_adapter.hpp"
#include "datazoo_banner.hpp"
#include "cache_refresh_command.hpp"
#include "server_startup.hpp"
#include "extension_installer.hpp"
#include "external_access_policy.hpp"

using namespace flapi;

// Add global variable for signal handling
std::atomic<bool> should_exit(false);

// Set by the server thread when run() throws during startup (EADDRINUSE, an
// unresolvable bind address, a failed validate()), read by main to pick its
// exit status. Distinct from should_exit, which is also set by a clean signal.
static std::atomic<bool> server_start_failed(false);

// Written by main, read by the shutdown supervisor thread. A std::shared_ptr
// is not safe for concurrent read/write, and the supervisor now starts before
// main builds the server - so both sides go through this mutex.
static std::mutex api_server_mutex;
std::shared_ptr<APIServer> api_server;

static void setApiServer(std::shared_ptr<APIServer> server) {
    std::lock_guard<std::mutex> lock(api_server_mutex);
    api_server = std::move(server);
}

static std::shared_ptr<APIServer> getApiServer() {
    std::lock_guard<std::mutex> lock(api_server_mutex);
    return api_server;
}

// Derive a single, bounded auth_kind for the server_started envelope.
// flapi auth is per-endpoint with an optional global block and a separate MCP
// block; we collapse that to one enum {none,basic,bearer,oidc} for telemetry.
// Counts/kinds only — never routes, users, secrets.
static std::string deriveAuthKind(const ConfigManager& cfg) {
    auto normalize = [](const std::string& t) -> std::string {
        if (t == "basic" || t == "bearer" || t == "oidc") {
            return t;
        }
        return "";
    };

    if (cfg.isAuthEnabled()) {
        std::string t = normalize(cfg.getGlobalAuthConfig().type);
        if (!t.empty()) {
            return t;
        }
    }
    const auto endpoint_table = cfg.getEndpoints();
    for (const auto& endpoint : *endpoint_table) {
        if (endpoint.auth.enabled) {
            std::string t = normalize(endpoint.auth.type);
            if (!t.empty()) {
                return t;
            }
        }
    }
    const auto& mcp_auth = cfg.getMCPConfig().auth;
    if (mcp_auth.enabled) {
        std::string t = normalize(mcp_auth.type);
        if (!t.empty()) {
            return t;
        }
    }
    return "none";
}

void set_log_level(const std::string& log_level) {
    if (log_level == "debug") {
        crow::logger::setLogLevel(crow::LogLevel::Debug);
    } else if (log_level == "info") {
        crow::logger::setLogLevel(crow::LogLevel::Info);
    } else if (log_level == "warning") {
        crow::logger::setLogLevel(crow::LogLevel::Warning);
    } else if (log_level == "error") {
        crow::logger::setLogLevel(crow::LogLevel::Error);
    } else {
        std::cerr << "Invalid log level: " << log_level << ". Using default (info)." << std::endl;
        crow::logger::setLogLevel(crow::LogLevel::Info);
    }
}

// `collect_load_errors`: --validate-config mode - an endpoint file that fails to load is
// recorded (ConfigManager::getLoadErrors) instead of aborting, so every one is reported.
std::shared_ptr<ConfigManager> initializeConfig(const std::string& config_file,
                                              bool collect_load_errors = false,
                                              bool open_audit_sink = true) {
    std::shared_ptr<ConfigManager> config_manager = std::make_shared<ConfigManager>(std::filesystem::path(config_file));
    config_manager->setCollectLoadErrors(collect_load_errors);
    config_manager->setOpenAuditSink(open_audit_sink);
    try {
        config_manager->loadConfig();
    } catch (const RemovedDuckLakeBlockError&) {
        throw;
    } catch (const std::exception& e) {
        throw std::runtime_error("Error while loading configuration, Details: " + std::string(e.what()));
    }
    return config_manager;
}

// Detects whether the running binary has a ZIP bundle appended to it and,
// if so, decompresses it once and hands it to FileProviderFactory so all
// later config / SQL-template reads come from the in-memory map.
// A bundle that is present but unreadable is FATAL: silently falling back to the
// filesystem would serve a different configuration than the one packaged (#190).
void detectAndRegisterEmbeddedBundle() {
    auto loc = LocateBundleInSelf();
    if (!loc.has_value()) {
        return;
    }

    try {
        const auto self_path = GetSelfPath();
        std::ifstream f(self_path, std::ios::binary);
        if (!f.is_open()) {
            std::cerr << "flapi: this binary carries a bundle but cannot read itself; refusing to start "
                         "(it would otherwise serve whatever configuration sits beside it)\n";
            std::exit(1);
        }

        std::vector<std::uint8_t> bytes(loc->size);
        f.seekg(static_cast<std::streamoff>(loc->offset), std::ios::beg);
        f.read(reinterpret_cast<char*>(bytes.data()),
               static_cast<std::streamsize>(loc->size));
        if (!f) {
            std::cerr << "flapi: the bundle in this binary is truncated; refusing to start\n";
            std::exit(1);
        }

        auto entries = std::make_shared<ArchiveEntries>(ReadArchive(bytes));
        // Extensions packed with --with-extensions: extract once (content-addressed), use
        // them as the extension directory, and drop them from the in-memory map - they are
        // the bulk of the bundle and nothing serves them as config files.
        if (auto dir = MaterializeBundledExtensions(*entries, std::filesystem::temp_directory_path() / "flapi-extensions")) {
            SetBundledExtensionDirectory(*dir);
            for (auto it = entries->begin(); it != entries->end();) {
                it = it->first.rfind(kBundledExtensionsPrefix, 0) == 0 ? entries->erase(it) : std::next(it);
            }
            CROW_LOG_INFO << "Bundled DuckDB extensions extracted to " << dir->string();
        }
        const std::size_t entry_count = entries->size();
        FileProviderFactory::SetBundleContents(std::move(entries));
        CROW_LOG_INFO << "Bundle detected and registered (" << entry_count << " entries)";
    } catch (const std::exception& e) {
        // A bundle is there but unusable. Falling back to a flapi.yaml on disk would
        // run a DIFFERENT configuration than the one that was packaged, silently.
        std::cerr << "flapi: the bundle in this binary is damaged or unsafe (" << e.what()
                  << "); refusing to start\n";
        std::exit(1);
    }
}

std::string getEndpointName(const EndpointConfig& endpoint) {
    if (!endpoint.urlPath.empty()) {
        return endpoint.urlPath;
    }
    if (endpoint.mcp_tool) {
        return endpoint.mcp_tool->name;
    }
    if (endpoint.mcp_resource) {
        return endpoint.mcp_resource->name;
    }
    if (endpoint.mcp_prompt) {
        return endpoint.mcp_prompt->name;
    }
    return "unknown";
}

void printValidationErrors(const std::string& endpoint_name, const std::vector<std::string>& errors, int& errors_count) {
    std::cerr << "\n✗ Endpoint: " << endpoint_name << std::endl;
    for (const auto& error : errors) {
        std::cerr << "  ERROR: " << flapi::RedactUrlsInText(error) << std::endl;
        errors_count++;
    }
}

void printValidationWarnings(const std::string& endpoint_name, const std::vector<std::string>& warnings, int& warnings_count) {
    std::cout << "\n⚠ Endpoint: " << endpoint_name << std::endl;
    for (const auto& warning : warnings) {
        std::cout << "  WARNING: " << flapi::RedactUrlsInText(warning) << std::endl;
        warnings_count++;
    }
}

void printSecurityWarnings(const std::vector<SecurityWarning>& warnings) {
    if (warnings.empty()) {
        return;
    }
    std::cerr << "\n" << std::string(60, '=') << std::endl;
    std::cerr << "SECURITY WARNINGS (" << warnings.size() << ")" << std::endl;
    std::cerr << std::string(60, '=') << std::endl;
    for (const auto& w : warnings) {
        std::cerr << "[" << w.code << "] " << w.message;
        if (!w.location.empty()) {
            std::cerr << " (at: " << w.location << ")";
        }
        std::cerr << std::endl;
    }
    std::cerr << std::endl;
}

void printValidationSummary(bool all_valid, int errors_count, int warnings_count) {
    std::cout << "\n" << std::string(60, '=') << std::endl;
    if (all_valid) {
        std::cout << "✓ Validation PASSED" << std::endl;
        if (warnings_count > 0) {
            std::cout << "  " << warnings_count << " warning(s)" << std::endl;
        }
    } else {
        std::cerr << "✗ Validation FAILED" << std::endl;
        std::cerr << "  " << errors_count << " error(s)" << std::endl;
        if (warnings_count > 0) {
            std::cerr << "  " << warnings_count << " warning(s)" << std::endl;
        }
    }
}

int validateConfiguration(std::shared_ptr<ConfigManager> config_manager, const std::string& config_file) {
    std::cout << "Validating configuration file: " << flapi::PathSchemeUtils::RedactUrl(config_file) << std::endl;
    std::cout << "✓ Configuration file loaded successfully" << std::endl;
    std::cout << "✓ Parsed " << config_manager->getEndpoints()->size() << " endpoint(s)" << std::endl;

    bool all_valid = true;
    int warnings_count = 0;
    int errors_count = 0;

    const auto& load_warnings = config_manager->getLoadWarnings();
    if (!load_warnings.empty()) {
        std::cout << "\n⚠ Configuration" << std::endl;
        for (const auto& warning : load_warnings) {
            std::cout << "  WARNING: " << flapi::RedactUrlsInText(warning) << std::endl;
            warnings_count++;
        }
    }

    // Endpoint files that did not load at all (a Mustache syntax error, a
    // malformed endpoint): every one, not just the first.
    const auto& load_errors = config_manager->getLoadErrors();
    if (!load_errors.empty()) {
        all_valid = false;
        std::cerr << "\n✗ " << load_errors.size() << " endpoint file(s) failed to load" << std::endl;
        for (const auto& error : load_errors) {
            std::cerr << "  ERROR: " << flapi::RedactUrlsInText(error) << std::endl;
            errors_count++;
        }
    }

    flapi::VFSReadMemoScope read_memo;  // validation re-reads every template: fetch each remote file once
    const auto endpoint_table = config_manager->getEndpoints();
    for (const auto& endpoint : *endpoint_table) {
        auto result = config_manager->validateEndpointConfig(endpoint);
        std::string endpoint_name = getEndpointName(endpoint);
        
        if (!result.valid) {
            all_valid = false;
            printValidationErrors(endpoint_name, result.errors, errors_count);
        }
        
        // A template-source file that is not there answers every request with a 500;
        // for a configuration check that is a failure, not a hint (#236). Only this
        // command promotes it: creating an endpoint through the config service may
        // still precede writing its SQL file.
        std::vector<std::string> missing_templates;
        std::vector<std::string> other_warnings;
        for (const auto& warning : result.warnings) {
            (flapi::ConfigManager::IsMissingTemplateWarning(warning) ? missing_templates : other_warnings)
                .push_back(warning);
        }
        if (!missing_templates.empty()) {
            all_valid = false;
            printValidationErrors(endpoint_name, missing_templates, errors_count);
        }
        if (!other_warnings.empty()) {
            printValidationWarnings(endpoint_name, other_warnings, warnings_count);
        }
    }
    
    if (!config_manager->getDashboards()->empty() ||
        !config_manager->getDashboardsGlobalConfig().ui_assets_dir.empty()) {
        auto dash_db = std::make_shared<DatabaseManager>();
        try {
            dash_db->initializeDBManagerFromConfig(config_manager);
        } catch (const std::exception& e) {
            all_valid = false;
            std::cerr << "  ERROR: " << flapi::RedactUrlsInText(e.what()) << std::endl;
            errors_count++;
        }
        dash_db->shutdown();
    }

    printValidationSummary(all_valid, errors_count, warnings_count);
    return all_valid ? 0 : 1;
}

void initializeDatabase(std::shared_ptr<ConfigManager> config_manager, DatabaseManager& db_manager) {
    try {
        db_manager.initializeDBManagerFromConfig(config_manager);
    } catch (const std::exception& e) {
        throw std::runtime_error("Error creating database, Details: " + std::string(e.what()));
    }
}

void terminateHandler() {
    CROW_LOG_ERROR << "Unhandled exception caught! flapi is giving up :-(";

    auto ex = std::current_exception();
    try {
        std::rethrow_exception (ex);
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "exception caught: " << e.what();
    }
    std::abort();
}

#ifdef _WIN32

void writeMiniDump(EXCEPTION_POINTERS* exceptionInfo, const std::string& filename) {
    HANDLE hFile = CreateFile(filename.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (!hFile || hFile == INVALID_HANDLE_VALUE) {
        CROW_LOG_ERROR << "Failed to create dump file " << filename;
        return;
    }

    MINIDUMP_EXCEPTION_INFORMATION mdei;
    mdei.ThreadId = GetCurrentThreadId();
    mdei.ExceptionPointers = exceptionInfo;
    mdei.ClientPointers = FALSE;

    MiniDumpWriteDump(
        GetCurrentProcess(),
        GetCurrentProcessId(),
        hFile,
        MiniDumpNormal,
        &mdei,
        NULL,
        NULL
    );
    CloseHandle(hFile);
}

LONG WINAPI windowsExceptionHandler(EXCEPTION_POINTERS* exceptionInfo) {
    CROW_LOG_ERROR << "Unhandled Windows exception caught!";
    CROW_LOG_ERROR << "Exception code: " << std::hex << exceptionInfo->ExceptionRecord->ExceptionCode;
    CROW_LOG_ERROR << "Address: " << exceptionInfo->ExceptionRecord->ExceptionAddress;

    std::string filename = "crash_dump_" + std::to_string(GetCurrentProcessId()) + ".dmp";
    CROW_LOG_ERROR << "Writing crash dump to " << filename;
    
    writeMiniDump(exceptionInfo, filename);

    return EXCEPTION_EXECUTE_HANDLER;
}

#endif


// The work a SIGTERM has to cause. NOT run in the signal handler - see below.
static void performShutdown(int signal_number) {
    CROW_LOG_INFO << "Received " << (signal_number == SIGINT ? "SIGINT" : "SIGTERM")
                  << ", shutting down...";
    // May run before the server exists: the supervisor starts as soon as the
    // handlers are installed, so that a SIGTERM arriving during config load
    // or DB init is acted on rather than dropped. Everything below is
    // null-tolerant; api_server is checked at the end.
    // Drain buffered telemetry before exit: the library's at-exit handler
    // discards in-flight events by design, so a server must flush explicitly.
    // Flush spans before the process dies. On a platform with a short
    // SIGTERM grace (Cloud Run, App Runner) this is the difference between
    // having the trace of the request that killed you and not.
    // flush.timeout_ms, not a hardcoded 2s: an operator who tunes the flush
    // budget expects it to apply to the path that matters most here.
    flapi::Tracing().forceFlush(flapi::Tracing().shutdownFlushBudget());
    flapi::GlobalTelemetry().flush();
    if (auto server = getApiServer()) {
        server->stop();
    }
}

#ifndef _WIN32
// Self-pipe. The only thing a signal handler may touch here besides an
// atomic: write(2) is async-signal-safe, everything performShutdown does is
// not.
//
// It used to run performShutdown's work directly in the handler: logging,
// two flushes that take locks and do I/O, and APIServer::stop(), which now
// calls HandlerPool::shutdown() - a mutex plus a join of every worker. A
// signal is delivered on whichever thread happens to be running, so SIGTERM
// landing on a pool worker meant that worker joining ITSELF, and a signal
// arriving while any thread held the pool mutex meant re-entering it. Either
// hangs the process until the platform SIGKILLs it, mid-write.
static int g_shutdown_pipe_read = -1;

// Atomic, and set to -1 BEFORE the close. The handler tests it before
// writing, so a plain int left a window in which a signal could write into an
// fd number that teardown had already closed and something else had reopened.
static std::atomic<int> g_shutdown_pipe_write{-1};

// Creates the self-pipe with both ends close-on-exec.
//
// `pipe2` is a Linux extension. macOS has no such symbol, which is how this
// first reached CI: the Linux and Windows builds were green and
// osx-universal-build failed to compile main.cpp outright. The portable
// spelling is `pipe` plus two `fcntl(F_SETFD)` calls; the only thing lost is
// atomicity against a concurrent `fork` in another thread, and this runs at
// the top of main() before any thread or child exists.
//
// Returns true and fills `fds` on success; on failure nothing is left open.
static bool createCloexecPipe(int fds[2]) {
#if defined(__linux__)
    if (::pipe2(fds, O_CLOEXEC) == 0) {
        return true;
    }
    fds[0] = fds[1] = -1;
    return false;
#else
    if (::pipe(fds) != 0) {
        fds[0] = fds[1] = -1;
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        const int flags = ::fcntl(fds[i], F_GETFD, 0);
        if (flags < 0 || ::fcntl(fds[i], F_SETFD, flags | FD_CLOEXEC) < 0) {
            ::close(fds[0]);
            ::close(fds[1]);
            fds[0] = fds[1] = -1;
            return false;
        }
    }
    return true;
#endif
}

static void shutdownSupervisor() {
    // Loops. It used to return after the FIRST signal, which left a window:
    // if that signal arrived before Crow had assigned its server (so
    // app.stop() was a no-op), the process carried on serving with no
    // supervisor left to read a second byte - terminable only by SIGKILL.
    // It now keeps handling signals until the write end is closed, which is
    // main's way of saying the process is leaving.
    for (;;) {
        char byte = 0;
        const ssize_t n = ::read(g_shutdown_pipe_read, &byte, 1);
        if (n == 1) {
            performShutdown(static_cast<int>(static_cast<unsigned char>(byte)));
            continue;
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
            continue;   // interrupted, or a spurious wakeup; keep waiting
        }
        return;   // write end closed: clean exit, nothing more to do
    }
}
#endif

void signal_handler(int signal) {
    if (signal != SIGINT && signal != SIGTERM) {
        return;
    }
    should_exit.store(true, std::memory_order_relaxed);
#ifndef _WIN32
    // Read once into a local: the value must not be re-checked after the
    // test, or teardown could close it in between.
    const int fd = g_shutdown_pipe_write.load(std::memory_order_acquire);
    if (fd >= 0) {
        const char byte = static_cast<char>(signal);
        // EAGAIN on a non-blocking pipe means the pipe is full, i.e. a
        // shutdown is already pending and the supervisor has not drained it
        // yet - nothing more to do. The write end is non-blocking precisely so
        // this cannot block inside a signal handler.
        const ssize_t written = ::write(fd, &byte, 1);
        (void)written;
    }
#else
    // Windows runs console handlers on a dedicated thread, so there is no
    // self-join hazard and no async-signal-safety constraint to respect.
    performShutdown(signal);
#endif
}

// Identity for the feedback banner and the issue link on error payloads.
static constexpr datazoo::BannerInfo kBanner {"flapi", FLAPI_VERSION,
                                              "https://github.com/DataZooDE/flapi"};

#if defined(__linux__)
// DuckDB's jemalloc keeps one arena per host CPU, each holding freed pages for its decay time.
// Under flAPI's many short concurrent queries memory freed by one thread is rarely reused by
// another, so the retained pool grew with the request rate. Measured (#241): one arena on 8-11
// CPUs, four on 24 CPUs - i.e. one per 6 usable CPUs - used 30-45% less memory than DuckDB's
// default with equal or better throughput (fewer arenas starved 24 CPUs). jemalloc reads its
// options when DuckDB's allocator initialises, before main, so this runs as an early static
// constructor. An operator's own DUCKDB_JE_MALLOC_CONF wins (setenv does not overwrite).
__attribute__((constructor(101))) static void FlapiJemallocDefaults() {
    const unsigned arenas = flapi::UsableCpus() / 6 > 1 ? flapi::UsableCpus() / 6 : 1;
    char conf[32];
    std::snprintf(conf, sizeof(conf), "narenas:%u", arenas);
    setenv("DUCKDB_JE_MALLOC_CONF", conf, /*overwrite=*/0);
}
#endif

int main(int argc, char* argv[]) 
{
    std::set_terminate(terminateHandler);
#ifdef _WIN32
    SetUnhandledExceptionFilter(windowsExceptionHandler);
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
#else
    // O_CLOEXEC on both ends: the fds must not leak into a subprocess, or a
    // child holding the write end open defeats the close-the-write-end wakeup
    // on a clean exit.
    //
    // O_NONBLOCK on the WRITE end only. write(2) in a signal handler must
    // never block, and a full pipe simply means a shutdown is already pending.
    // The READ end stays blocking: that is how the supervisor waits. Setting
    // it non-blocking made read() return EAGAIN immediately, the supervisor
    // treated that as "pipe closed" and exited during startup, and SIGTERM
    // then did nothing at all - caught by the offload suite's termination
    // tests going red.
    int shutdown_pipe[2] = {-1, -1};
    bool shutdown_pipe_ready = createCloexecPipe(shutdown_pipe);
    if (shutdown_pipe_ready) {
        const int flags = ::fcntl(shutdown_pipe[1], F_GETFL, 0);
        if (flags < 0 || ::fcntl(shutdown_pipe[1], F_SETFL, flags | O_NONBLOCK) < 0) {
            ::close(shutdown_pipe[0]);
            ::close(shutdown_pipe[1]);
            shutdown_pipe_ready = false;
        } else {
            g_shutdown_pipe_read = shutdown_pipe[0];
            g_shutdown_pipe_write.store(shutdown_pipe[1], std::memory_order_release);
        }
    }
    if (!shutdown_pipe_ready) {
        shutdown_pipe[0] = shutdown_pipe[1] = -1;
        CROW_LOG_ERROR << "could not create the shutdown pipe; SIGINT/SIGTERM keep "
                          "their default disposition and will terminate the process "
                          "immediately, without draining in-flight requests";
    }
    struct sigaction sa;
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    // SA_RESTART: without it the signal makes every blocking syscall in every
    // thread return EINTR at once, and code that does not check for it -
    // inside DuckDB, asio and the C++ runtime - misreads a partial or failed
    // operation as a real one. Measured: SIGTERM delivered to all threads
    // aborted the process with "corrupted double-linked list" rather than
    // shutting it down. The handler only sets a flag and writes a byte, so
    // there is nothing here that needs an interrupted syscall to observe.
    sa.sa_flags = SA_RESTART;
    // Only install the handler if there is something for it to signal.
    // Installing an inert handler would make the process IGNORE SIGTERM
    // entirely - strictly worse than the in-handler shutdown this replaced,
    // and worse than the default disposition.
    // RAII, because main() returns from a dozen places - every CLI subcommand
    // (`pack`, `unpack`, `info`), every argument-parsing error, and the server
    // path itself. A joinable std::thread whose destructor runs calls
    // std::terminate, so starting the supervisor early (which is what closes
    // the SIGTERM-during-startup window) turned `flapi pack` into an abort.
    // Caught by test_self_packaging.py and test_security_warnings.py.
    struct SupervisorGuard {
        std::thread thread;
        ~SupervisorGuard() {
            if (!thread.joinable()) {
                return;
            }
            // Closing the write end wakes a supervisor still blocked in
            // read(); one already running performShutdown is simply waited
            // for, which is the point - the process must not exit out from
            // under a drain in progress.
            const int fd = g_shutdown_pipe_write.exchange(-1, std::memory_order_acq_rel);
            if (fd >= 0) {
                ::close(fd);
            }
            thread.join();
        }
    } supervisor_guard;
    std::thread& shutdown_supervisor = supervisor_guard.thread;

    if (shutdown_pipe_ready) {
        sigaction(SIGINT, &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);
        // Started HERE, not after the server is up. Between installing the
        // handler and starting the supervisor, a signal writes a byte nobody
        // reads - and the default disposition is already gone, so the process
        // ignores SIGTERM until SIGKILL. Config load and DB init sit in that
        // window and can take seconds.
        shutdown_supervisor = std::thread(shutdownSupervisor);
    }
#endif

    // The version argparse prints for --version; without it argparse's own
    // default ("1.0") was printed, whatever the build.
    static argparse::ArgumentParser program("flapi", FLAPI_VERSION);

    program.add_argument("-c", "--config")
        .help("Path to the flapi.yaml configuration file")
        .default_value(std::string("flapi.yaml"));

    program.add_argument("-p", "--port")
        .help("Port number for the web server")
        .default_value(-1)
        .scan<'i', int>();

    program.add_argument("--host")
        .help("Bind address for the web server (e.g. 0.0.0.0, 127.0.0.1)")
        .default_value(std::string(""));

    program.add_argument("--log-level")
        .help("Set the log level (debug, info, warning|warn, error)")
        .default_value(std::string("info"));

    program.add_argument("--validate-config")
        .help("Validate the configuration file and exit")
        .default_value(false)
        .implicit_value(true);

    program.add_argument("--config-service")
        .help("Enable the configuration service API")
        .default_value(false)
        .implicit_value(true);

    program.add_argument("--config-service-token")
        .help("Authentication token for configuration service API")
        .default_value(std::string(""));

    program.add_argument("--no-telemetry")
        .help("Disable telemetry (startup/shutdown events)")
        .default_value(false)
        .implicit_value(true);

    program.add_argument("--cache-warmup")
        .help("Override the cache warm-up mode for this run: always, if-empty or never "
              "(env: FLAPI_CACHE_WARMUP)")
        .default_value(std::string(""));

    program.add_argument("--no-cache-warmup")
        .help("Start without building any cache (same as --cache-warmup never)")
        .default_value(false)
        .implicit_value(true);

    program.add_argument("--external-access-floor")
        .help("Minimum external-access policy that flapi.yaml cannot lower: full or restricted "
              "(env: FLAPI_EXTERNAL_ACCESS_FLOOR)")
        .default_value(std::string(""));

    // ------------------------------------------------------------------
    // Self-packaging subcommands (#45). Each subcommand is optional; if
    // none is given the binary runs as the API server, preserving the
    // pre-existing `./flapi -c flapi.yaml` invocation.
    // ------------------------------------------------------------------

    argparse::ArgumentParser pack_cmd("pack");
    pack_cmd.add_description(
        "Package a flapi config tree into a self-contained executable.");
    pack_cmd.add_argument("--in")
        .help("Directory containing flapi.yaml + sqls/ + data/")
        .required();
    pack_cmd.add_argument("--out")
        .help("Output path for the new bundled executable")
        .required();
    pack_cmd.add_argument("--allow-secrets")
        .help("Bundle files matching the default secret exclude list "
              "(*.env, secrets/*, *.pem, *.key). Testing only.")
        .default_value(false)
        .implicit_value(true);
    pack_cmd.add_argument("--macos-append")
        .help("macOS only: append the archive after __LINKEDIT instead of "
              "overwriting the reserved __FLAPI/__bundle segment. "
              "Result is ad-hoc signed and NOT notarisable.")
        .default_value(false)
        .implicit_value(true);
    pack_cmd.add_argument("--with-extensions")
        .help("Install the config's DuckDB extensions (core_functions, duckdb.default-extensions, "
              "INSTALLs in connections.*.init) for this platform and embed them; the packed "
              "binary then starts offline")
        .default_value(false)
        .implicit_value(true);
    pack_cmd.add_argument("--extensions-dir")
        .help("Embed this already filled extension directory instead (e.g. for another platform)")
        .default_value(std::string(""));
    pack_cmd.add_argument("--exclude")
        .help("Do not bundle files matching this glob (relative to --in; * within a segment, ** across; "
              "a name without / matches at any depth); repeatable. The DuckLake catalog "
              "(metadata-path, data-path, *.ducklake, *.ducklake.wal) and the database file of native caches "
              "(flapi_cache.db or duckdb.db_path) are always excluded: a deployment builds its own.")
        .append()
        .default_value(std::vector<std::string>{});
    pack_cmd.add_argument("--skip-validation")
        .help("Pack without validating the config first. A bundle built from an "
              "invalid config fails at startup on every host it is copied to.")
        .default_value(false)
        .implicit_value(true);
    program.add_subparser(pack_cmd);

    argparse::ArgumentParser info_cmd("info");
    info_cmd.add_description(
        "Print bundle info (offset, size, entries) for this binary.");
    program.add_subparser(info_cmd);

    argparse::ArgumentParser unpack_cmd("unpack");
    unpack_cmd.add_description(
        "Dump the bundle of this binary into a directory.");
    unpack_cmd.add_argument("--to")
        .help("Destination directory (will be created if missing)")
        .required();
    program.add_subparser(unpack_cmd);

    // ------------------------------------------------------------------
    // Operations subcommands: a refresh job, and build-time extension install.
    // ------------------------------------------------------------------
    argparse::ArgumentParser cache_cmd("cache");
    cache_cmd.add_description("Cache operations that run once and exit.");
    argparse::ArgumentParser cache_refresh_cmd("refresh");
    cache_refresh_cmd.add_description(
        "Refresh caches once and exit (0 ok, 1 a refresh failed, 2 usage). For a writer job.");
    cache_refresh_cmd.add_argument("-c", "--config")
        .help("Path to flapi.yaml (env: FLAPI_CONFIG)")
        .default_value(std::string(""));
    cache_refresh_cmd.add_argument("--endpoint")
        .help("URL path of a cached endpoint; repeatable")
        .append()
        .default_value(std::vector<std::string>{});
    cache_refresh_cmd.add_argument("--method")
        .help("HTTP method of the --endpoint, when several endpoints on that path have a cache")
        .default_value(std::string(""));
    cache_refresh_cmd.add_argument("--all")
        .help("Refresh every cached endpoint")
        .default_value(false)
        .implicit_value(true);
    cache_refresh_cmd.add_argument("--full")
        .help("Force a full rebuild: ignore the incremental watermark and rebuild the table")
        .default_value(false)
        .implicit_value(true);
    // The global flags, accepted after the subcommand too: argparse scopes
    // options to the parser they follow, so `flapi cache refresh --all
    // --no-telemetry` was rejected as an unknown argument.
    cache_refresh_cmd.add_argument("--log-level")
        .help("Set the log level (debug, info, warning|warn, error); default warning")
        .default_value(std::string(""));
    cache_refresh_cmd.add_argument("--no-telemetry")
        .help("Disable telemetry (the one-shot sends none; accepted for symmetry)")
        .default_value(false)
        .implicit_value(true);
    cache_cmd.add_subparser(cache_refresh_cmd);
    program.add_subparser(cache_cmd);

    argparse::ArgumentParser extensions_cmd("extensions");
    extensions_cmd.add_description("DuckDB extension management.");
    argparse::ArgumentParser extensions_install_cmd("install");
    extensions_install_cmd.add_description(
        "Pre-install DuckDB extensions, e.g. at image build time, then exit.");
    extensions_install_cmd.add_argument("-c", "--config")
        .help("Install what this config needs: duckdb.default-extensions + INSTALLs in connections.*.init")
        .default_value(std::string(""));
    extensions_install_cmd.add_argument("--dir")
        .help("Extension directory (default: FLAPI_EXTENSION_DIRECTORY, then DuckDB's default)")
        .default_value(std::string(""));
    extensions_install_cmd.add_argument("--defaults")
        .help("Install flapi's default extension set (what releases ship in extensions/ next to the binary)")
        .default_value(false)
        .implicit_value(true);
    extensions_install_cmd.add_argument("extensions")
        .help("Extensions to install, name or name@repository")
        .remaining();
    extensions_cmd.add_subparser(extensions_install_cmd);
    program.add_subparser(extensions_cmd);

    try {
        program.parse_args(argc, argv);
    } catch (const std::runtime_error& err) {
        std::cerr << err.what() << std::endl;
        // `flapi cache refresh` documents 2 for a usage error (0 ok, 1 a refresh
        // failed); a parse error there exited 1, indistinguishable from a
        // failed refresh in a cron job's exit code.
        bool cache_command = false;
        for (int i = 1; i < argc; ++i) {
            if (std::string(argv[i]) == "cache") {
                cache_command = true;
                break;
            }
        }
        if (cache_command) {
            std::cerr << cache_refresh_cmd;
            return 2;
        }
        std::cerr << program;
        return 1;
    }

    // ------------------------------------------------------------------
    // Subcommand dispatch. Returns early; never reaches server startup.
    // ------------------------------------------------------------------
    if (program.is_subcommand_used("pack")) {
        try {
            PackOptions opts;
            opts.allow_secrets = pack_cmd.get<bool>("--allow-secrets");
            opts.macos_mode = pack_cmd.get<bool>("--macos-append")
                ? MacOSPackMode::kAppend
                : MacOSPackMode::kReservedSegment;
            const auto in_dir = pack_cmd.get<std::string>("--in");
            const auto out_path = pack_cmd.get<std::string>("--out");
            if (!pack_cmd.get<bool>("--skip-validation")) {
                // Refuse before anything is written: a bundle of a broken config
                // is only discovered at startup, on the deploy target (#162).
                std::filesystem::path main_config;
                for (const char* name : {"flapi.yaml", "flapi.yml"}) {
                    auto candidate = std::filesystem::path(in_dir) / name;
                    if (std::filesystem::exists(candidate)) {
                        main_config = candidate;
                        break;
                    }
                }
                if (main_config.empty()) {
                    std::cerr << "flapi pack: warning: no flapi.yaml in " << in_dir
                              << "; the bundle will have no main config\n";
                } else {
                    int rc = 0;
                    try {
                        auto cm = initializeConfig(main_config.string(), /*collect_load_errors=*/true, /*open_audit_sink=*/false);
                        if (flapi::PathSchemeUtils::IsRemotePath(cm->getTemplatePath())) {
                            std::cerr << "flapi pack: warning: template.path is remote ("
                                      << flapi::PathSchemeUtils::RedactUrl(cm->getTemplatePath())
                                      << "): the endpoint YAML and SQL are NOT bundled, and the packed binary "
                                         "still reads them from that storage at runtime (with its credentials).\n";
                        }
                        rc = validateConfiguration(cm, main_config.string());
                    } catch (const std::exception& e) {
                        std::cerr << "✗ " << e.what() << "\n";
                        rc = 1;
                    }
                    if (rc != 0) {
                        std::cerr << "flapi pack: refusing to pack an invalid configuration "
                                     "(fix it, or pass --skip-validation)\n";
                        return 1;
                    }
                }
            }
            std::filesystem::path installed_extensions;
            const auto extensions_dir = pack_cmd.get<std::string>("--extensions-dir");
            if (pack_cmd.get<bool>("--with-extensions")) {
                if (!extensions_dir.empty()) {
                    std::cerr << "flapi pack: --with-extensions and --extensions-dir are exclusive\n";
                    return 1;
                }
                std::filesystem::path main_config;
                for (const char* name : {"flapi.yaml", "flapi.yml"}) {
                    if (std::filesystem::exists(std::filesystem::path(in_dir) / name)) {
                        main_config = std::filesystem::path(in_dir) / name;
                        break;
                    }
                }
                if (main_config.empty()) {
                    std::cerr << "flapi pack: --with-extensions needs a flapi.yaml in " << in_dir << "\n";
                    return 1;
                }
                crow::logger::setLogLevel(crow::LogLevel::Warning);
                const auto specs = CollectExtensionSpecs(*initializeConfig(main_config.string()));
                installed_extensions = std::filesystem::temp_directory_path() /
                                       ("flapi-pack-extensions-" + std::to_string(CurrentProcessId()));
                std::filesystem::remove_all(installed_extensions);
                if (InstallExtensions(specs, installed_extensions.string(), std::cout) > 0) {
                    std::filesystem::remove_all(installed_extensions);
                    std::cerr << "flapi pack: could not install every extension; nothing was packed\n";
                    return 1;
                }
                opts.extensions_dir = installed_extensions;
            } else if (!extensions_dir.empty()) {
                opts.extensions_dir = std::filesystem::path(extensions_dir);
            }
            opts.exclude_globs = pack_cmd.get<std::vector<std::string>>("--exclude");
            // Where the configured caches live, a DuckLake catalog or a DuckDB file: runtime
            // state that a bundle never opens, and often the largest thing in the tree.
            for (const char* name : {"flapi.yaml", "flapi.yml"}) {
                const auto candidate = std::filesystem::path(in_dir) / name;
                if (!std::filesystem::exists(candidate)) {
                    continue;
                }
                try {
                    crow::logger::setLogLevel(crow::LogLevel::Warning);
                    const auto cm = initializeConfig(candidate.string());
                    const auto& ducklake = cm->getDuckLakeConfig();
                    const auto root = std::filesystem::weakly_canonical(std::filesystem::path(in_dir));
                    std::vector<std::string> cache_files{ducklake.metadata_path, ducklake.metadata_path + ".wal",
                                                         ducklake.data_path};
                    if (cm->hasNativeCaches()) {
                        const std::string& db_path = cm->getDuckDBConfig().db_path;
                        if (!db_path.empty()) {
                            cache_files = {db_path, db_path + ".wal", db_path + ".tmp"};
                        } else {
                            cache_files.clear();   // flapi_cache.db: a default exclusion
                        }
                    }
                    for (const auto& configured : cache_files) {
                        const auto colon = configured.find(':');
                        if (configured.empty() || (colon != std::string::npos && colon != 1)) {
                            continue;   // a DSN or URL, not a file in the tree
                        }
                        std::filesystem::path path(configured);
                        if (path.is_relative()) {
                            path = std::filesystem::path(cm->getBasePath()) / path;
                        }
                        const auto rel = std::filesystem::weakly_canonical(path).lexically_relative(root);
                        if (!rel.empty() && *rel.begin() != "..") {
                            opts.exclude_globs.push_back(rel.generic_string());
                        }
                    }
                    const auto& ui_assets = cm->getDashboardsGlobalConfig().ui_assets_dir;
                    if (!ui_assets.empty() && !flapi::PathSchemeUtils::IsRemotePath(ui_assets) &&
                        ui_assets.rfind("embed://", 0) != 0) {
                        const auto ui_canon = std::filesystem::weakly_canonical(std::filesystem::path(ui_assets));
                        const auto rel = ui_canon.lexically_relative(root);
                        if (rel.empty() || *rel.begin() == "..") {
                            opts.extra_ui_assets_dir = ui_canon;
                        }
                    }
                } catch (const RemovedDuckLakeBlockError& e) {
                    // Refused even with --skip-validation: the block names a catalog and a data directory
                    // that this version does not look up, and cached rows would end up in the binary.
                    std::cerr << "✗ " << e.what() << "\nflapi pack: nothing was packed\n";
                    return 1;
                } catch (const std::exception& e) {
                    // Only reached with --skip-validation; validation (above) refuses it otherwise.
                    std::cerr << "flapi pack: warning: the configuration does not load, so the files of its caches "
                                 "below " << in_dir << " are only left out if --exclude names them: "
                              << e.what() << "\n";
                }
                break;
            }
            const auto result = Pack(in_dir, out_path, opts);
            if (!result.excluded.empty()) {
                std::cout << "Excluded " << result.excluded.size()
                          << " file(s) (caches / --exclude), e.g. " << result.excluded.front() << "\n";
            }
            if (!installed_extensions.empty()) {
                std::filesystem::remove_all(installed_extensions);
            }
            std::cout << "Packed " << result.entry_count
                      << " entries (" << result.archive_size
                      << " bytes) into " << result.output.string() << "\n";
            return 0;
        } catch (const PackError& e) {
            std::cerr << "flapi pack: " << e.what() << "\n";
            return 1;
        } catch (const std::exception& e) {
            std::cerr << "flapi pack: unexpected error: " << e.what() << "\n";
            return 1;
        }
    }

    if (program.is_subcommand_used("info")) {
        try {
            return PrintBundleInfo(std::cout);
        } catch (const std::exception& e) {
            std::cerr << "flapi info: bundle error: " << e.what() << "\n";
            return 1;
        }
    }

    if (program.is_subcommand_used("unpack")) {
        try {
            const auto dst = unpack_cmd.get<std::string>("--to");
            const auto result = UnpackBundle(dst);
            std::cout << "Unpacked " << result.entries_written
                      << " entries to " << dst << "\n";
            return 0;
        } catch (const PackError& e) {
            std::cerr << "flapi unpack: " << e.what() << "\n";
            return 1;
        } catch (const std::exception& e) {
            std::cerr << "flapi unpack: bundle error: " << e.what() << "\n";
            return 1;
        }
    }

    if (program.is_subcommand_used("cache")) {
        if (!cache_cmd.is_subcommand_used("refresh")) {
            std::cerr << cache_cmd;
            return 2;
        }
        std::string config_path = cache_refresh_cmd.get<std::string>("--config");
        if (config_path.empty()) {
            const char* env = std::getenv("FLAPI_CONFIG");
            config_path = (env != nullptr && *env != '\0') ? env : "flapi.yaml";
        }
        crow::logger::setLogLevel(crow::LogLevel::Warning);
        {
            std::string level = cache_refresh_cmd.get<std::string>("--log-level");
            if (level.empty() && program.is_used("--log-level")) {
                level = program.get<std::string>("--log-level");
            }
            std::transform(level.begin(), level.end(), level.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (level == "debug") {
                crow::logger::setLogLevel(crow::LogLevel::Debug);
            } else if (level == "info") {
                crow::logger::setLogLevel(crow::LogLevel::Info);
            } else if (level == "error") {
                crow::logger::setLogLevel(crow::LogLevel::Error);
            } else if (!level.empty() && level != "warning" && level != "warn") {
                crow::json::wvalue body;
                body["error"] = "invalid --log-level '" + level + "': use debug, info, warning|warn or error";
                std::cout << body.dump() << std::endl;
                return 2;
            }
        }
        // The bundle first: a packed binary's `cache refresh` read flapi.yaml from
        // the working directory ("Could not open file: flapi.yaml") because the
        // subcommand ran before the server path registered it. With a bundle,
        // the default flapi.yaml is the bundled one.
        detectAndRegisterEmbeddedBundle();
        if (const char* env_floor = std::getenv("FLAPI_EXTERNAL_ACCESS_FLOOR");
            env_floor != nullptr && *env_floor != '\0') {
            const auto parsed_floor = ParseExternalAccessFloor(env_floor);
            if (!parsed_floor) {
                std::cerr << "flapi cache refresh: invalid FLAPI_EXTERNAL_ACCESS_FLOOR '" << env_floor
                          << "'; must be one of: full, restricted\n";
                return 2;
            }
            SetExternalAccessFloorOverride(parsed_floor);
        }
        int rc = 0;
        auto db_manager = std::make_shared<DatabaseManager>();
        try {
            auto cm = initializeConfig(config_path);
            CacheRefreshOptions options;
            options.endpoints = cache_refresh_cmd.get<std::vector<std::string>>("--endpoint");
            options.all = cache_refresh_cmd.get<bool>("--all");
            options.full = cache_refresh_cmd.get<bool>("--full");
            options.method = cache_refresh_cmd.get<std::string>("--method");
            rc = RunCacheRefreshCommand(cm, db_manager, options, std::cout);
        } catch (const std::exception& e) {
            // A failed external access policy quotes its SET statement, which may carry a signed URL.
            std::cerr << "flapi cache refresh: " << flapi::RedactUrlsInText(e.what()) << "\n";
            rc = 1;
        }
        // Release the catalog cleanly (DuckLake detach) before the process exits.
        db_manager->reset();
        return rc;
    }

    if (program.is_subcommand_used("extensions")) {
        if (!extensions_cmd.is_subcommand_used("install")) {
            std::cerr << extensions_cmd;
            return 2;
        }
        std::vector<ExtensionSpec> specs;
        std::vector<std::string> args;
        try {
            args = extensions_install_cmd.get<std::vector<std::string>>("extensions");
        } catch (const std::logic_error&) {
            // no positional extensions given
        }
        for (const auto& arg : args) {
            auto spec = ParseExtensionSpec(arg);
            if (!spec) {
                std::cerr << "flapi extensions install: invalid extension '" << arg
                          << "' (expected name or name@repository)\n";
                return 2;
            }
            specs.push_back(*spec);
        }
        if (extensions_install_cmd.get<bool>("--defaults")) {
            for (const auto& name : DefaultExtensions()) {
                specs.push_back({name, ""});
            }
        }
        // As for `cache refresh`: a packed binary reads its own bundled config,
        // and with no names and no --config installs what the bundled flapi.yaml needs.
        detectAndRegisterEmbeddedBundle();
        auto config_path = extensions_install_cmd.get<std::string>("--config");
        if (config_path.empty() && specs.empty() && FileProviderFactory::GetBundleContents() != nullptr) {
            config_path = "flapi.yaml";
        }
        if (!config_path.empty()) {
            try {
                crow::logger::setLogLevel(crow::LogLevel::Warning);
                auto cm = initializeConfig(config_path);
                for (const auto& spec : CollectExtensionSpecs(*cm)) {
                    specs.push_back(spec);
                }
            } catch (const std::exception& e) {
                std::cerr << "flapi extensions install: " << e.what() << "\n";
                return 1;
            }
        }
        if (specs.empty()) {
            std::cerr << "flapi extensions install: nothing to install; pass --config or extension names\n";
            return 2;
        }
        std::string dir = extensions_install_cmd.get<std::string>("--dir");
        if (dir.empty()) {
            if (const char* env = std::getenv("FLAPI_EXTENSION_DIRECTORY"); env != nullptr) {
                dir = env;
            }
        }
        const int failures = InstallExtensions(specs, dir, std::cout);
        if (failures > 0) {
            std::cerr << "flapi extensions install: " << failures << " extension(s) failed\n";
            return 1;
        }
        return 0;
    }

    std::string config_file = program.get<std::string>("--config");
    int cmd_port = program.get<int>("--port");
    std::string cmd_host = program.get<std::string>("--host");
    std::string log_level = program.get<std::string>("--log-level");
    bool validate_config = program.get<bool>("--validate-config");

    // Cache warm-up override. Precedence: --no-cache-warmup > --cache-warmup > FLAPI_CACHE_WARMUP.
    // Checked before anything is loaded: a typo must not start a server that warms everything.
    std::optional<CacheWarmupMode> warmup_override;
    {
        std::string requested = program.get<std::string>("--cache-warmup");
        std::string source = "--cache-warmup";
        if (program.get<bool>("--no-cache-warmup")) {
            requested = "never";
        } else if (requested.empty()) {
            if (const char* env = std::getenv("FLAPI_CACHE_WARMUP"); env != nullptr && *env != '\0') {
                requested = env;
                source = "FLAPI_CACHE_WARMUP";
            }
        }
        if (!requested.empty()) {
            warmup_override = ParseCacheWarmupMode(requested);
            if (!warmup_override) {
                std::cerr << "Invalid " << source << " '" << requested
                          << "'. Expected always, if-empty or never.\n";
                return 1;
            }
        }
    }

    // External-access policy floor (#262). Precedence: --external-access-floor > FLAPI_EXTERNAL_ACCESS_FLOOR.
    // Validated before loading config so invalid values exit 1 immediately and --validate-config
    // sees the same effective policy as server startup.
    std::optional<ExternalAccessFloor> external_access_floor;
    {
        std::string requested = program.get<std::string>("--external-access-floor");
        std::string source = "--external-access-floor";
        const bool cli_used = program.is_used("--external-access-floor");
        if (!cli_used) {
            if (const char* env = std::getenv("FLAPI_EXTERNAL_ACCESS_FLOOR"); env != nullptr && *env != '\0') {
                requested = env;
                source = "FLAPI_EXTERNAL_ACCESS_FLOOR";
            }
        }
        if (cli_used || !requested.empty()) {
            external_access_floor = ParseExternalAccessFloor(requested);
            if (!external_access_floor) {
                std::cerr << "flapi: invalid " << source << " '" << requested
                          << "'; must be one of: full, restricted\n";
                return 1;
            }
        }
        SetExternalAccessFloorOverride(external_access_floor);
    }

    // 12-factor env-var fallback (#47, #63). Precedence:
    //   CLI flag > env var > config file > built-in default.
    // CLI wins because we only consult the env when the user didn't
    // pass the flag; config-file values are applied later in
    // initializeConfig() and only kick in when neither CLI nor env
    // provided a value.
    if (!program.is_used("--config")) {
        if (const char* env = std::getenv("FLAPI_CONFIG"); env != nullptr && *env != '\0') {
            config_file = env;
        }
    }
    if (!program.is_used("--log-level")) {
        if (const char* env = std::getenv("FLAPI_LOG_LEVEL"); env != nullptr && *env != '\0') {
            log_level = env;
        }
    }
    if (!program.is_used("--port")) {
        if (const char* env = std::getenv("FLAPI_PORT"); env != nullptr && *env != '\0') {
            // Reject non-int / out-of-range early so a typo doesn't
            // silently fall through to the config-file value.
            try {
                size_t consumed = 0;
                const int parsed = std::stoi(env, &consumed);
                if (consumed != std::strlen(env) || parsed < 1 || parsed > 65535) {
                    throw std::invalid_argument("out of range");
                }
                cmd_port = parsed;
            } catch (const std::exception&) {
                std::cerr << "flapi: invalid FLAPI_PORT '" << env
                          << "'; must be an integer in 1..65535\n";
                return 1;
            }
        }
    }
    if (!program.is_used("--host")) {
        if (const char* env = std::getenv("FLAPI_HOST"); env != nullptr && *env != '\0') {
            cmd_host = env;
        }
    }
    // `warn` is what most loggers (and the docs) call it; crow says `warning`.
    if (log_level == "warn") {
        log_level = "warning";
    }
    // Validate log_level. Invalid values are an error, not a silent
    // fallback -- typos like FLAPI_LOG_LEVEL=DEBUG should surface
    // immediately, not run the server at the wrong verbosity.
    if (log_level != "debug" && log_level != "info" &&
        log_level != "warning" && log_level != "error") {
        std::cerr << "flapi: invalid log level '" << log_level
                  << "'; must be one of: debug, info, warning (or warn), error\n";
        return 1;
    }
    // Installed BEFORE anything is logged, holding its lines until the
    // configuration says which `log-format` it wants (setFormat below). Lines
    // logged while reading the configuration used to bypass it: with
    // `log-format: json` the first ~30 startup lines were plain text.
    static flapi::FlapiLogHandler log_handler(flapi::FlapiLogHandler::Format::Text, /*hold=*/true);
    crow::logger::setHandler(&log_handler);

    bool config_service_enabled = program.get<bool>("--config-service");
    std::string config_service_token = program.get<std::string>("--config-service-token");
    bool no_telemetry = program.get<bool>("--no-telemetry");

    // Check environment variable for config service token if not provided via CLI
    if (config_service_token.empty()) {
        const char* env_token = std::getenv("FLAPI_CONFIG_SERVICE_TOKEN");
        if (env_token != nullptr) {
            config_service_token = env_token;
        }
    }

    // If config service is enabled but no token provided, generate one
    bool config_service_token_generated = false;
    if (config_service_enabled && config_service_token.empty()) {
        config_service_token_generated = true;
        config_service_token = ConfigTokenUtils::generateSecureToken();
        CROW_LOG_INFO << "Generated config service token (no token was provided)";
    }

    // Apply the CLI/env level now so configuration loading itself is logged at
    // the requested verbosity; the config file can lower it further below.
    set_log_level(log_level);

    detectAndRegisterEmbeddedBundle();

    // A configuration error is a user error, not a crash. This used to be an
    // uncaught throw: terminateHandler logged it and called std::abort(), so a
    // typo in flapi.yaml raised SIGABRT, dumped core, and exited 134. In a
    // container that is reported as a crash - indistinguishable from a real
    // fault - and on a host with core dumps enabled every restart attempt
    // wrote one, of a ~77 MB binary.
    //
    // terminateHandler stays for genuinely unexpected exceptions; that is what
    // it is for. Startup config loading is not one of them (#126).
    // One memo for the whole startup (load + validation): each remote file is fetched once, not once per
    // pass. Released before the server starts answering, so requests never see a memoised copy.
    std::optional<flapi::VFSReadMemoScope> startup_read_memo;
    startup_read_memo.emplace();
    std::shared_ptr<ConfigManager> config_manager;
    try {
        config_manager = initializeConfig(config_file,
                                          /*collect_load_errors=*/validate_config,
                                          /*open_audit_sink=*/!validate_config);
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Configuration error: " << e.what();
        CROW_LOG_ERROR << "flAPI cannot start until the configuration is valid.";
        // The format is unknown (the configuration did not load): text.
        log_handler.setFormat(flapi::FlapiLogHandler::Format::Text);
        return 1;
    }
    config_manager->setCacheWarmupOverride(warmup_override);

    // Precedence: CLI > environment > config file > default. An operator who
    // passed --log-level meant it, but absent that the config file must be
    // honoured - three example files shipped a log level that did nothing.
    const bool log_level_from_cli_or_env =
        program.is_used("--log-level") ||
        (std::getenv("FLAPI_LOG_LEVEL") != nullptr && *std::getenv("FLAPI_LOG_LEVEL") != '\0');
    if (!log_level_from_cli_or_env && config_manager) {
        const std::string& configured = config_manager->getLogLevel();
        if (!configured.empty() && configured != log_level) {
            log_level = configured;
            set_log_level(log_level);
        }
    }
    if (config_manager) {
        config_manager->setLogLevel(log_level);
    }

    // Tracing lifecycle. configure() is a no-op unless an operator explicitly
    // enabled it: an injected OTEL_EXPORTER_OTLP_ENDPOINT is a platform default,
    // not consent to ship data off the machine (BR-6).
    //
    // The guard shuts the provider down deterministically at scope exit. A
    // BatchSpanProcessor owns an export thread, and letting static destruction
    // race it is an intermittent crash at exit - which is why Tracing(), unlike
    // GlobalTelemetry(), is not a leaked singleton.
    flapi::TracingGuard tracing_guard;
    if (config_manager) {
        const auto& tracing_config = config_manager->getTracingConfig();
#if !FLAPI_WITH_TRACING
        if (tracing_config.enabled) {
            CROW_LOG_WARNING << "tracing.enabled is set, but this binary was built "
                                "with FLAPI_WITH_TRACING=OFF - no spans will be produced";
        }
#endif
        flapi::Tracing().configure(tracing_config);
        if (flapi::Tracing().isEnabled()) {
            CROW_LOG_INFO << "Tracing enabled: exporter=" << tracing_config.exporter
                          << " capture=" << flapi::captureTierName(tracing_config.capture);
            if (tracing_config.capture == flapi::CaptureTier::Payload) {
                // Payload capture exports customer data. An operator must not be
                // able to reach that without seeing it said out loud.
                CROW_LOG_WARNING << "Tracing capture tier is PAYLOAD: argument values and "
                                    "result rows will be exported. Ensure this is intended.";
            }
        }
    }

    // Settle the correlating log handler's format and write out what it held.
    // Every existing CROW_LOG_* call site - and every future one - gains the
    // request id without being touched.
    log_handler.setFormat(config_manager && config_manager->getLogFormat() == "json"
                              ? flapi::FlapiLogHandler::Format::Json
                              : flapi::FlapiLogHandler::Format::Text);

    // Surface configuration-level security warnings (plaintext passwords, MCP without auth, etc.)
    // Runs in both --validate-config mode and normal server start; never aborts startup.
    {
        SecurityAuditor auditor;
        printSecurityWarnings(auditor.audit(*config_manager));
    }

    // If validate-config flag is set, validate and exit
    if (validate_config) {
        return validateConfiguration(config_manager, config_file);
    }

    // Resolve no_telemetry: CLI flag > FLAPI_NO_TELEMETRY env > config file
    if (!no_telemetry) {
        const char* env_val = std::getenv("FLAPI_NO_TELEMETRY");
        if (env_val) {
            std::string s(env_val);
            no_telemetry = (s == "1" || s == "true" || s == "yes");
        }
    }
    if (!no_telemetry && !config_manager->isTelemetryEnabled()) {
        no_telemetry = true;
    }

    // Initialize cloud storage credentials (reads environment variables)
    LoadCloudCredentialsFromEnvironment();

    if (cmd_port != -1) {
        config_manager->setHttpPort(cmd_port);
    }
    if (!cmd_host.empty()) {
        config_manager->setHttpHost(cmd_host);
    }

    // Same reasoning as the configuration catch above (#126), on the sibling
    // call one screen below it - this one was missed. initializeDatabase
    // rethrows as std::runtime_error, nothing above it caught, so the throw
    // escaped main, reached terminateHandler and hit std::abort().
    //
    // Measured (#145): two instances against examples/flapi.yaml, the second
    // unable to take the DuckLake file lock -
    //     Error creating database, Details: Failed to attach DuckLake catalog:
    //     ... Could not set lock on file ".../cache.ducklake": Conflicting
    //     lock is held in .../flapi (PID ...) by user jr.
    //     timeout: the monitored command dumped core
    // exit 134 (SIGABRT) plus a core dump of the ~77 MB binary.
    //
    // That is the single most likely failure in a restart loop: the previous
    // process has not yet released the DuckLake or DuckDB file. A crash-looping
    // container therefore filled its disk with core dumps of a recoverable,
    // operator-fixable condition - an unreadable db_path, a cache file on a
    // volume that has not mounted yet, bad attach credentials all land here too.
    //
    // terminateHandler keeps abort() for genuinely unexpected exceptions; a
    // locked cache file is not one of them.
    auto db_manager = std::make_shared<DatabaseManager>();
    try {
        ChooseNativeCacheDatabase(*config_manager);
        initializeDatabase(config_manager, *db_manager);
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Database initialization error: " << e.what();
        CROW_LOG_ERROR << "flAPI cannot start until the database can be opened.";
        return 1;
    }

    PrepareDatabaseForServing(config_manager, *db_manager);

    // duckdb-hardening (#253, #262), LAST in the database's startup: after the DuckLake
    // ATTACH, the connection inits, the cloud credentials and embed://. Everything
    // after it - the APIServer and its AWS Secrets Manager init statements, the
    // heartbeat, warm-up, every request - runs under the policy. A policy that could
    // not be applied in full stops the server rather than serve without it.
    {
        const auto& hardening = config_manager->getDuckDBHardeningConfig();
        const auto floor = CurrentExternalAccessFloor();
        const auto mode_name = [](ExternalAccessMode m) -> const char* {
            switch (m) {
                case ExternalAccessMode::Auto: return "auto";
                case ExternalAccessMode::Full: return "full";
                case ExternalAccessMode::Restricted: return "restricted";
            }
            return "auto";
        };
        const bool effective_restricted =
            hardening.external_access == ExternalAccessMode::Restricted ||
            (hardening.external_access == ExternalAccessMode::Auto && config_manager->isRemoteConfig());
        CROW_LOG_INFO << "duckdb-hardening policy: configured=" << mode_name(hardening.configured_external_access)
                      << ", floor=" << ExternalAccessFloorName(floor)
                      << ", effective=" << (effective_restricted ? "restricted" : "full");
    }
    try {
        db_manager->applyExternalAccessPolicy();
    } catch (const std::exception& e) {
        // e.what() already starts with "external access policy:"; a statement in it may
        // carry a signed URL.
        CROW_LOG_ERROR << "duckdb-hardening: " << flapi::RedactUrlsInText(e.what());
        db_manager->shutdown();
        return 1;
    }

    startup_read_memo.reset();

    // Create unified API server with MCP support (always enabled in unified configuration)
    setApiServer(std::make_shared<APIServer>(
        config_manager,
        db_manager,
        config_service_enabled,
        config_service_token
    ));

    // A SIGTERM during config load or DB init - which can take seconds - has
    // already been acted on by the supervisor, against a server that did not
    // exist yet. Do not then bring one up and start serving.
    if (should_exit.load(std::memory_order_relaxed)) {
        CROW_LOG_INFO << "shutdown requested during startup; not starting the server";
        if (auto server = getApiServer()) {
            server->stop();
        }
        return 0;   // supervisor_guard winds the supervisor down
    }

    // Initialize telemetry (this is a long-running server: install_kind="server",
    // one $session_id per uptime) and emit server_started. A single opt-out —
    // CLI flag, env, or YAML, already resolved into no_telemetry — disables
    // everything via setEnabled(false).
    {
        auto& telemetry = flapi::GlobalTelemetry();
        telemetry.setEnabled(!no_telemetry);
        telemetry.setSampling(config_manager->getTelemetrySampleRate());

        const char* edition_env = std::getenv("FLAPI_EDITION");
        const std::string edition =
            (edition_env != nullptr && *edition_env != '\0') ? edition_env : "oss";
        telemetry.configureProduct(FLAPI_VERSION, edition);
        telemetry.associateDeployment();
        if (const char* lic = std::getenv("FLAPI_LICENSE_ID");
            lic != nullptr && *lic != '\0') {
            telemetry.associateAccount(lic);
        }
        telemetry.serverStarted(
            static_cast<int>(config_manager->getEndpoints()->size()),
            deriveAuthKind(*config_manager));
    }

    // Start unified server
    std::thread unified_server_thread([config_manager, server = api_server]() {
        // Caught here. run() surfaces a startup failure as an exception -
        // EADDRINUSE, an unresolvable bind address, a failed validate() - and
        // an exception escaping a std::thread's function calls
        // std::terminate, so the process died with SIGABRT without draining
        // the handler pool or running stop() for ANY of them.
        try {
            server->run(config_manager->getHttpPort());
        } catch (const std::exception& e) {
            CROW_LOG_ERROR << "the server could not start: " << e.what();
            // A supervisor cannot distinguish "served, then shut down
            // cleanly" from "never started" when both exit 0 - and this
            // path used to fall through to main's `return 0`, so an
            // EADDRINUSE on the configured port was reported as success.
            // systemd would not restart it; a Kubernetes container would
            // go Completed rather than CrashLoopBackOff, with the reason
            // visible only to whoever read the logs.
            server_start_failed.store(true, std::memory_order_relaxed);
            should_exit.store(true, std::memory_order_relaxed);
            server->stop();
        }
    });

    // Not "started": the bind has not happened yet (it fails later, on the
    // server thread, with EADDRINUSE). APIServer::run logs "listening on" once
    // it has succeeded.
    CROW_LOG_DEBUG << "flAPI server thread launched for port " << config_manager->getHttpPort();

    std::thread warmup_thread;
    if (auto cache_manager = db_manager->getCacheManager()) {
        warmup_thread = cache_manager->warmUpCachesAsync(config_manager);
    }

    // Once-a-day feedback nudge, at the point the server is actually up. Needs
    // both streams to be terminals, so a container or systemd start -- how this
    // runs in production -- prints nothing. The log line above remains the
    // operator-facing signal.
    datazoo::ShowBannerStandalone(kBanner);
    CROW_LOG_INFO << datazoo::FeedbackLine(kBanner);
    
    // Print config service token prominently if enabled
    if (config_service_enabled) {
        std::cout << "\n";
        std::cout << "============================================================\n";
        std::cout << "    CONFIG SERVICE ENABLED\n";
        std::cout << "============================================================\n";
        if (config_service_token_generated) {
            // No token was supplied, so this is the only place the operator can learn it.
            std::cout << "    Token: " << config_service_token << "\n";
            std::cout << "============================================================\n";
            std::cout << "\n";
            std::cout << "Use this token to authenticate configuration API requests:\n";
            std::cout << "  Authorization: Bearer " << config_service_token << "\n";
            std::cout << "or\n";
            std::cout << "  X-Config-Token: " << config_service_token << "\n";
        } else {
            // A supplied token is never echoed: stdout ends up in collected logs.
            std::cout << "    Token: (supplied via --config-service-token or FLAPI_CONFIG_SERVICE_TOKEN)\n";
            std::cout << "============================================================\n";
        }
        std::cout << "\n";
    }

    // Wait for server to finish
    unified_server_thread.join();

    // Drain and join the handler pool HERE, not in ~APIServer. The destructor
    // runs during static destruction, by which point QueryExecutor's
    // function-local statics are gone - and a worker still inside a query
    // reaches them and segfaults. stop() is idempotent, so this costs nothing
    // on the signalled path where the supervisor already ran it.
    if (auto server = getApiServer()) {
        server->stop();
    }


    if (warmup_thread.joinable()) {
        warmup_thread.join();
    }

    // Detach DuckLake and checkpoint HERE, while the process is demonstrably
    // alive - never in ~DatabaseManager, which runs inside exit() where
    // executing SQL is undefined (#147). After the pool drain and the warmup
    // join on purpose: warmup writes to the catalog being detached.
    db_manager->shutdown();

    // Drain buffered telemetry on clean exit; the signal path already flushed, but requests that
    // finished while draining were aggregated after it.
    if (!should_exit || flapi::GlobalTelemetry().hasPendingAggregates()) {
        flapi::GlobalTelemetry().flush();
    }

    // The server never came up: report it. The shutdown above still ran in
    // full - the handler pool is drained and the warmup thread joined - so
    // this only changes the status, not the teardown.
    if (server_start_failed.load(std::memory_order_relaxed)) {
        return 1;
    }

    return 0;
}
