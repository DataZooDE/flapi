#pragma once

#include <functional>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "cache_manager.hpp"
#include "endpoint_reload.hpp"
#include "flapi_app.hpp"
#include "job_engine.hpp"
#include "mcp_call_authorizer.hpp"
#include "rest_call_authorizer.hpp"

namespace duckdb {
class DuckDB;
}

namespace flapi {

/// Runs flAPI's REST and MCP server inside a host process, on a DuckDB
/// instance the host opened and owns.
///
///     duckdb::DuckDB db(nullptr);
///     auto flapi = std::make_unique<flapi::Embedder>(db, flapi::Embedder::Options{.config_file = "flapi.yaml"});
///     std::thread server([&] { flapi->serve(); });   // blocks until stop()
///     ...
///     flapi->stop();          // 1. stop serving
///     server.join();          // 2. let serve() return
///     flapi.reset();          // 3. destroy the Embedder
///                             // 4. only then destroy `db`
///
/// The DuckDB instance must outlive the Embedder. Destroying the Embedder while
/// serve() runs on another thread is allowed: the destructor stops the server
/// and waits for serve() to return. Destroying it while another thread is just
/// entering serve() is not.
///
/// flAPI shares the host's DatabaseInstance: the endpoints' SQL sees the host's
/// tables, secrets and extensions. flAPI never opens a database of its own, so
/// `duckdb.db_path` and the `duckdb` settings in flapi.yaml do not apply (a
/// warning names them); it never changes the instance's TimeZone or extension
/// directory, and does not CHECKPOINT it. Connection `init` SQL, default
/// extensions and DuckLake do apply, on the host's instance; what they ATTACH
/// is DETACHed again when the Embedder is destroyed or its construction fails.
/// Secrets and settings an `init` creates stay. duckdb-hardening's SET GLOBAL
/// steps (enable_external_access, allowed_directories, lock_configuration)
/// cannot be undone and run only with Options::harden_host_database; without
/// it a warning says so, and flAPI still checks template statements.
///
/// Constructing an Embedder turns flAPI's process-wide telemetry off: flAPI
/// sends nothing from a host process.
///
/// One Embedder at a time per process (a second throws std::logic_error):
/// logging, tracing, credentials, the file providers flAPI reads its
/// configuration through and its connection pool are process-wide. A new one
/// may be built, on the same instance too, once the previous one is destroyed.
class Embedder {
public:
    struct Options {
        /// Path to flapi.yaml.
        std::string config_file;
        /// > 0 overrides the configuration's http-port.
        int port = 0;
        /// Non-empty overrides the configuration's bind host.
        std::string host;
        /// Top-level endpoint-file keys the host reads from the same files;
        /// flAPI ignores them (ConfigManager::registerEndpointExtensionKey),
        /// registered before the configuration is loaded.
        std::vector<std::string> endpoint_extension_keys;
        /// Let duckdb-hardening lock the host's instance when it resolves to
        /// restricted. Off: flAPI leaves the instance's settings to the host.
        bool harden_host_database = false;
        /// Registers the host's own routes on flAPI's app, before flAPI's catch-all
        /// endpoint route, so they take precedence over configured endpoints. Host
        /// routes pass through flAPI's request context, CORS and rate limit
        /// middlewares, but NOT its authentication: AuthMiddleware only guards
        /// configured endpoints, even with a top-level `auth:` block. A host route
        /// that needs protecting must check credentials itself. A callback that
        /// throws fails the construction (which then rolls back).
        std::function<void(FlapiApp&)> register_routes;
        /// Asked about every MCP request except the ones that only list or
        /// negotiate (see McpCall for both sets), on every MCP path
        /// (`mcp.path` and /mcp/jsonrpc): after flAPI's MCP authentication
        /// (when `mcp.auth` is on), before flAPI runs the method or applies its
        /// per-tool role checks (which host_authorizes_mcp_calls turns off). It
        /// learns the caller, the arguments and the endpoint the call resolves
        /// to. A refusal ends the call with the
        /// host's JSON-RPC error (see McpCallAuthorizer). REST endpoints are not
        /// covered: a host that must decide every query should set mcp_only.
        /// Empty: flAPI decides alone.
        McpCallAuthorizer authorize_mcp_call;
        /// Notified once per MCP call that authorize_mcp_call allowed (and for
        /// non-listing/non-negotiation methods when authorize_mcp_call is
        /// unset), after the response is built, carrying the McpCall, outcome
        /// (Ok or Error), any error text, the row count and the elapsed
        /// duration in milliseconds (>= 0). Does not fire when
        /// authorize_mcp_call refused or threw, or on HTTP 401 auth failure.
        /// For `async` tool calls that return a task handle, fires once when
        /// the submission response is built (rows = 0); for `async-after-ms`
        /// that finishes inline, reports the inline result; subsequent
        /// `tasks/get` and `tasks/cancel` calls each fire if allowed.
        /// Exceptions are caught and logged and never break the response.
        McpCallFinished mcp_call_finished;
        /// Notified when MCP authentication rejects a request with HTTP 401
        /// (on `initialize` or any authenticated MCP method), carrying the
        /// HTTP request, failure reason and best-effort issuer (`iss` claim
        /// from an unverified JWT if present, else the configured OIDC issuer
        /// URL, else empty). Exceptions are caught and logged and never break
        /// the 401 response.
        McpAuthFailed mcp_auth_failed;
        /// Make authorize_mcp_call the only authorization of MCP calls: flAPI
        /// then skips its own per-endpoint role checks on MCP - an mcp-tool's,
        /// mcp-resource's or mcp-prompt's `allowed-roles`, including the refusal
        /// of an endpoint without `allowed-roles` while `mcp.auth` is on - for
        /// tools/call (synchronous and as a task), resources/read and
        /// prompts/get. What the host allows runs; what it refuses ends with its
        /// error. A host that admits callers by its own rules (issuer#subject,
        /// say) needs no roles in the endpoint files then.
        /// Authentication is unchanged: `mcp.auth` still validates the
        /// credentials and refuses a caller without them before the host is
        /// asked, and the principal it found still reaches authorize_mcp_call
        /// (McpCall::principal) and the templates' auth context.
        /// REST endpoints (`url-path`), where the configuration has them, keep
        /// flAPI's own checks (their `auth` block and roles): the host is not
        /// asked about them. Use mcp_only to rule them out.
        /// true without authorize_mcp_call: the construction throws
        /// std::invalid_argument, so a host never ends up with no authorization.
        /// false (the default): flAPI's role checks run after the host allowed
        /// a call, as before.
        bool host_authorizes_mcp_calls = false;
        /// Asked, per caller, which items an MCP listing shows: every tool of
        /// tools/list, resource of resources/list and resources/templates/list
        /// and prompt of prompts/list, on every MCP path, after flAPI's MCP
        /// authentication. It learns the caller (the principal authorize_mcp_call
        /// sees), the kind, the name a call would use and the endpoint (see
        /// McpListItem). true lists the item; false, or an exception (logged),
        /// leaves it out. Pagination pages over what it lets through, so a
        /// cursor never reveals a hidden item. It does not authorize calls: a
        /// caller naming a hidden item still meets authorize_mcp_call and
        /// flAPI's own checks, so a host hides what it also refuses.
        /// Empty: listings show everything, as before.
        McpListFilter mcp_list_filter;
        /// Refuse a configuration with a REST endpoint (`url-path`): every query
        /// is then reached over MCP only, where authorize_mcp_call is asked. The
        /// construction throws naming the first one and its file.
        bool mcp_only = false;
        /// Keep MCP tasks (the 2026-07-28 Tasks extension) in a
        /// `flapi_mcp_tasks` table on the host's instance, so they survive a
        /// restart. Off: tasks live in memory only and flAPI creates no table.
        bool persist_mcp_tasks = true;
        /// Lets the host run each MCP task (an `async` tool's call as a task)
        /// inside its own code on the worker thread, and explain a cancel that
        /// cannot stop the work at once (see McpTaskHooks and
        /// McpTaskHooksFactory). Asked once per task, on the request thread
        /// that submits it, after authorize_mcp_call allowed the call. Empty:
        /// tasks run as before.
        McpTaskHooksFactory mcp_task_hooks;
        /// Turn AWS, GCS and Azure credentials found in the environment into
        /// DuckDB secrets (`zz_flapi_s3`, ...) on the host's instance, as the
        /// `flapi` server does. Off: flAPI neither reads those variables nor
        /// creates secrets; the host owns the instance's secrets.
        bool load_cloud_credentials = true;
        /// Asked when an MCP tool call fails with anything but a bad argument
        /// (tools/call, synchronous or as a task), with the tool's name and the
        /// failure as flAPI logs it (its secrets scrubbed). A non-empty answer
        /// is what the caller sees instead of flAPI's generic line ("Tool
        /// execution failed on the server ... request_id ..."); the host
        /// answers only for failures it means to explain - its own coded
        /// errors, say - and must not hand back the detail as it came (it
        /// may quote the statement). Empty answer, or no callback: the
        /// generic line, as before. A callback that throws counts as empty.
        std::function<std::string(const std::string& tool, const std::string& error)> public_tool_error;
        /// Serve flAPI's own service routes: /, /health, /health/live, /config,
        /// /doc, /doc.yaml, /doc/assets/..., /mcp/health and the config service.
        /// Off: only MCP, configured endpoints and the host's routes answer;
        /// the rest is 404. A host that serves its own health route turns it off.
        bool service_routes = true;
        /// Largest request body, in bytes, on every route (MCP, endpoints and
        /// the host's own). A larger one - a declared Content-Length or a
        /// chunked body that grows past it - is answered 413 while it is read:
        /// no middleware, no route and no authorize_mcp_call sees it, and it is
        /// never buffered whole. 0: no limit. Unset: the configuration's
        /// `max-request-body-bytes` (16 MiB when absent).
        std::optional<std::size_t> max_request_body_bytes;
        /// Browser origins allowed to call flAPI. Set: replaces the
        /// configuration's `cors.allow-origins`, and a request whose Origin
        /// header is not on the list - a preflight included - is refused with
        /// 403 before any route, authentication or authorize_mcp_call runs
        /// (`cors.reject-disallowed-origins`). An empty list refuses every
        /// Origin: deny by default. Requests without an Origin header (CLI and
        /// native MCP clients) are unaffected. Unset: the configuration
        /// decides; without a `cors:` block that is the historic `*`.
        std::optional<std::vector<std::string>> cors_allow_origins;
        /// Lists host-provided MCP App (`ui://...`) resources advertised in
        /// `resources/list` (each item is passed through `mcp_list_filter` with
        /// `McpListItem::Kind::Resource` and `endpoint == nullptr`).
        McpUiAppsProvider mcp_ui_apps;
        /// Serves a host-provided MCP App (`ui://...`) resource on
        /// `resources/read`, called strictly AFTER `authorize_mcp_call` passes.
        McpUiResourceProvider mcp_ui_resource_provider;
        /// Maps a configured MCP tool endpoint to an optional `ui://...`
        /// resource URI attached as `_meta.ui.resourceUri` on `tools/list` and
        /// `tools/call` when the client declared MCP Apps support. Takes
        /// precedence over `mcp-tool.ui-resource` in endpoint YAML.
        McpToolUiUriResolver mcp_tool_ui_uri;
        /// Asked about every matched REST request (and APIServer::warmEndpoint
        /// with is_heartbeat = true), after authentication and DatabaseHealth
        /// checks, before RequestHandler executes the query. Empty: flAPI
        /// decides alone.
        RestCallAuthorizer authorize_rest_call;
        /// Notified once per REST call (or heartbeat) that authorize_rest_call
        /// allowed (or when authorize_rest_call is unset), after handling
        /// completes, on the same worker thread. Does not fire when
        /// authorize_rest_call refused or threw, or on auth failure.
        RestCallFinished rest_call_finished;
        /// Make authorize_rest_call the only authorization of REST calls:
        /// skips flAPI's per-endpoint `auth.roles` 403 check while keeping
        /// authentication (401 on missing/bad credentials).
        /// true without authorize_rest_call throws std::invalid_argument.
        bool host_authorizes_rest_calls = false;
        /// Around-style hook gating every CacheManager::refreshCache execution
        /// (warm-up, scheduled heartbeat, manual refresh, refresh-on-write).
        /// MUST NOT lock `host_catalog_write_mutex` (run() acquires it).
        CacheRefreshHook cache_refresh_hook;
        /// Optional alias of a DuckLake catalog the host already attached on
        /// `db`. When non-empty, ConfigManager allows `cache.backend: ducklake`
        /// without `metadata-path`/`data-path` (defaulting `ducklake.alias` to
        /// this value), and DatabaseManager reuses the existing DuckLake
        /// catalog without re-attaching or detaching it on teardown. Fails fast
        /// if the alias is missing or is not a DuckLake catalog.
        std::string host_ducklake_alias;
        /// Optional mutex shared with the host's own DuckLake catalog writer.
        /// When non-null, replaces CacheManager's internal catalog write mutex
        /// before APIServer starts HeartbeatWorker so flAPI's cache refreshes,
        /// compaction, GC, audit init, and table drops serialize against host
        /// writes. `cache_refresh_hook` MUST NOT lock this mutex itself.
        std::shared_ptr<std::mutex> host_catalog_write_mutex;
        /// Scopes ONLY flAPI-authored internal bookkeeping/maintenance SQL on
        /// the host DuckDB instance (executeDuckLakeQuery, CountGeneration,
        /// startup/teardown probes). NEVER wraps endpoint templates or
        /// executePopulateScript().
        InternalSqlScopeHook internal_sql_scope_hook;
        /// Durable job engine configuration, SQL store, optional sql_transform
        /// executor, pre-attempt guard, host-registered runners, and initial job definitions.
        JobEngine::Options job_engine_options;
        JobEngine::SqlExec job_store_sql_exec;
        SqlTransformExecutor sql_transform_executor;
        PreAttemptGuard job_pre_attempt_guard;
        std::map<std::string, std::shared_ptr<IJobRunner>> job_runners;
        std::vector<JobConfig> initial_jobs;
    };

    /// Loads the configuration and prepares flAPI on `db`: connection inits,
    /// DuckLake, credentials, the HTTP routes. Nothing listens yet.
    /// Throws std::runtime_error naming what failed, having taken back what it
    /// attached to `db`; std::invalid_argument for an empty extension key;
    /// std::logic_error while another Embedder exists.
    Embedder(duckdb::DuckDB& db, Options options);

    /// Stops serving, waits for serve() to return, and releases flAPI's hold on
    /// the instance: DETACHes what flAPI attached. The host's database stays open.
    ~Embedder();

    Embedder(const Embedder&) = delete;
    Embedder& operator=(const Embedder&) = delete;

    /// Serves HTTP until stop(). Once per Embedder: a second call throws
    /// std::logic_error. Returns at once when stop() came first. Throws
    /// std::runtime_error when the server cannot start (the port is in use, the
    /// host does not resolve).
    void serve();

    /// Stops serving: in-flight requests finish, then serve() returns.
    /// Thread-safe and idempotent; may be called before serve().
    void stop();

    /// Switches flAPI to the endpoint files under template.path as they are
    /// now, without a restart. The host calls it after it changed that
    /// directory (installed or removed a tool pack, say), ideally atomically:
    /// flAPI reads each file once, but a file half-written while it reads is
    /// read half-written.
    ///
    /// Guarantees:
    /// - The new set is checked whole before anything changes: every file must
    ///   load and validate (a missing template is an error), no two endpoints
    ///   may share an MCP tool, resource or prompt name or a REST route (across
    ///   files), and with Options::mcp_only none may have a url-path. On any
    ///   problem the endpoints served before are served still, and the result
    ///   lists every problem with its file (`ok` false, outcome Invalid). It
    ///   does not throw for a bad set.
    /// - On success (outcome Published) the new set replaces the old one in
    ///   one step: requests already running finish on the set they started
    ///   with (an MCP request and its authorize_mcp_call see one set, and
    ///   McpCall::endpoint stays valid for the call - also when the authorizer
    ///   itself reloads), and every request after the switch sees only the new
    ///   set.
    /// - MCP sessions stay open; tools/list, resources/list and prompts/list
    ///   answer from the new set, and an older pagination cursor is refused.
    ///   Over plain HTTP, flAPI pushes notifications/tools/list_changed (and
    ///   resources/prompts list_changed) over GET SSE and advertises
    ///   listChanged: true (false when TLS is enabled, where SSE GET returns 405).
    /// - Thread-safe; reloads are serialised. May be called before serve(),
    ///   while it runs, after stop() and from authorize_mcp_call.
    ///
    /// The host must:
    /// - Install a new pack version side by side (new directory or file
    ///   names), never overwrite an installed pack's files in place, and keep a
    ///   removed pack's files until the requests on the old set ended: SQL
    ///   templates are read from disk when a request runs, so an old-set
    ///   request would run the new SQL behind the old validators.
    /// - Write endpoints it wants to keep to files under template.path:
    ///   endpoints created or changed through the config service only in
    ///   memory are dropped or reverted by a reload. If such a write lands
    ///   while the new set is built, the reload is refused (nothing changes,
    ///   outcome Conflict); retrying then reverts that write.
    /// - Use mcp_only when every query must pass authorize_mcp_call: it does
    ///   not cover a pack's REST routes.
    ///
    /// Not reloaded: flapi.yaml itself (connections, auth, mcp settings), and
    /// state flAPI derives from the endpoints once at startup - CORS's "some
    /// endpoint authenticates" switch and the startup security audit. Endpoint
    /// `auth.from-aws-secretmanager` blocks are synced on reload so new secrets
    /// are fetched off the request path without a restart.
    EndpointsReloadResult reloadEndpoints();

    /// Returns the OpenAPI YAML document even when `service_routes = false`,
    /// so the host can serve it under its own authorization policy.
    /// When `describe_sql` is false (default), skips DESCRIBE execution on
    /// endpoint SQL templates so no unauthorized table binds occur.
    std::string generateOpenAPIDoc(bool describe_sql = false) const;

    std::vector<CacheTableStatus> listCacheTablesStatus() const;
    CacheRefreshTriggerResult triggerCacheRefresh(const std::string& schema,
                                                  const std::string& table,
                                                  bool full = false);
    CacheManager::CompactionResult triggerCompaction(const std::string& schema = "",
                                                     const std::string& table = "");
    CacheManager::GarbageCollectionResult triggerGc(const std::string& schema,
                                                    const std::string& table);
    std::shared_ptr<JobEngine> jobEngine() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace flapi
