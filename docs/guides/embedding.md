# Embedding flAPI in a C++ Host (`flapi::Embedder`)

**Goal:** run flAPI's REST and MCP server inside your own C++ process, on a
`duckdb::DuckDB` instance your host opened and owns.

Instead of running flAPI as a separate daemon and copying data between
processes, link against `flapi-lib` and construct `flapi::Embedder`. Your
endpoints query the host's tables, secrets, and extensions directly, while your
host can register custom Crow routes, govern MCP authorization and listings,
wrap async MCP tasks, and receive audit callbacks.

A complete working host lives in
[`examples/embed_host/`](../../examples/embed_host/main.cpp).

---

## 1. CMake Integration (`flapi-lib`)

Link your host executable against `flapi-lib` (the same static library target
that the `flapi` binary links against):

```cmake
# examples/embed_host/CMakeLists.txt
add_executable(embed_host main.cpp ${DUCKDB_STATIC_EXTENSION_AUTOREGISTER})
target_link_libraries(embed_host PRIVATE flapi-lib)
```

Include `"duckdb.hpp"` and `"embedder.hpp"` (which pulls in
`"endpoint_reload.hpp"`, `"flapi_app.hpp"`, and `"mcp_call_authorizer.hpp"`).

---

## 2. Lifecycle: `serve()`, `stop()`, and Ownership

The host owns the `duckdb::DuckDB` instance and **must keep it alive until
after the `flapi::Embedder` is destroyed**:

```cpp
#include <memory>
#include <thread>
#include "duckdb.hpp"
#include "embedder.hpp"

duckdb::DuckDB db(nullptr);
// Create tables, secrets, or extensions on `db` here...

flapi::Embedder::Options opts;
opts.config_file = "flapi.yaml";
opts.port = 8080;

auto flapi = std::make_unique<flapi::Embedder>(db, std::move(opts));
std::thread server([&] { flapi->serve(); });  // blocks until stop()

// ... run host logic ...

flapi->stop();   // 1. stop accepting requests; let in-flight requests finish
server.join();   // 2. wait for serve() to return
flapi.reset();   // 3. destroy the Embedder (DETACHes what flAPI attached)
                 // 4. only now may `db` be destroyed
```

Key lifecycle rules (from [`src/include/embedder.hpp`](../../src/include/embedder.hpp)):

- **Construction** loads `flapi.yaml`, runs connection `init` SQL, sets up
  DuckLake/credentials, and registers HTTP routes, but does **not** bind the
  listening socket yet. If construction fails (bad config, throwing
  `register_routes`, etc.), it rolls back everything it attached to `db` and
  throws `std::runtime_error` (or `std::invalid_argument` / `std::logic_error`).
- **`serve()`** listens until `stop()` is called. It may be called **once** per
  `Embedder` (a second call throws `std::logic_error`). Calling `stop()` before
  `serve()` makes `serve()` return immediately.
- **`stop()`** is thread-safe and idempotent.
- **Destruction (`~Embedder`)** while `serve()` is running on another thread is
  allowed: the destructor calls `stop()` and waits for `serve()` to return
  (destroying while another thread is just *entering* `serve()` is not). On
  destruction, flAPI `DETACH`es every database its connection `init`s or
  DuckLake attached, leaving the host's database open and untouched.
- **One `Embedder` per process at a time.** Constructing a second live
  `Embedder` throws `std::logic_error` because logging, tracing, credentials,
  file providers, and the connection pool are process-wide. Once the first is
  destroyed, a new one may be constructed (on the same `DuckDB` instance too).
- **Host instance boundaries:** flAPI never opens its own DuckDB file, ignores
  `duckdb.db_path` and `duckdb:` settings in `flapi.yaml` (logging a warning),
  does not modify `TimeZone` or `extension_directory`, and does not
  `CHECKPOINT` the host database. **Endpoint caches go into the host's
  database** (schema `cache` unless an endpoint names another, and an audit log
  in schema `audit`) and stay there when the `Embedder` is gone; set
  `cache.backend: ducklake` to keep them out of it. A refresh replaces a whole
  table, so if the host's database is a file, run `CHECKPOINT` in the host now
  and then: that is what lets DuckDB reuse the replaced copies. Process-wide telemetry is turned off
  automatically when an `Embedder` is constructed.

---

## 3. `flapi::Embedder::Options`

| Option | Type | Default | Purpose |
|---|---|---|---|
| `config_file` | `std::string` | `""` | Path to `flapi.yaml` |
| `port` | `int` | `0` | When `> 0`, overrides `http-port` from `flapi.yaml` |
| `host` | `std::string` | `""` | When non-empty, overrides the bind host from `flapi.yaml` |
| `endpoint_extension_keys` | `std::vector<std::string>` | `{}` | Top-level endpoint YAML keys reserved for the host (flAPI ignores them instead of warning; empty key throws `std::invalid_argument`) |
| `harden_host_database` | `bool` | `false` | Allows `duckdb-hardening` (`restricted`) to apply irreversible `SET GLOBAL` / `lock_configuration` steps on the host's `DuckDB` instance. When `false`, flAPI leaves instance settings to the host (logging a warning) while still enforcing restricted template statement checks |
| `register_routes` | `std::function<void(FlapiApp&)>` | empty | Registers custom Crow routes before flAPI's catch-all endpoint route. Host routes pass through RequestContext, CORS, and RateLimit middlewares, **not** `AuthMiddleware` — guard sensitive host routes yourself |
| `mcp_only` | `bool` | `false` | Rejects any configuration (at startup or reload) that defines a REST `url-path`, guaranteeing every query enters through MCP where `authorize_mcp_call` runs |
| `persist_mcp_tasks` | `bool` | `true` | Stores 2026-07-28 MCP async tasks in a `flapi_mcp_tasks` table on the host's instance. Set `false` to keep tasks in memory only and create no table |
| `load_cloud_credentials` | `bool` | `true` | Turns `AWS_*`, `AZURE_*`, etc. environment variables into DuckDB secrets (`zz_flapi_s3`, ...) on the host instance. Set `false` when the host manages its own secrets |
| `service_routes` | `bool` | `true` | Serves `/`, `/health`, `/health/live`, `/config`, `/doc`, `/doc.yaml`, `/doc/assets/...`, `/mcp/health`, and the config service. Set `false` to return `404` on all of them (only MCP, configured endpoints, and host routes answer) |
| `public_tool_error` | `std::function<std::string(const std::string& tool, const std::string& error)>` | empty | Maps non-validation MCP tool failures (with scrubbed error text) to a caller-visible message instead of flAPI's generic error line. Returning `""` or throwing falls back to the generic message |
| `max_request_body_bytes` | `std::optional<std::size_t>` | `std::nullopt` | Maximum request body size across all routes (MCP, endpoints, and host routes); oversized requests fail streaming with `413` before middlewares run. `0` disables the limit; unset defers to `max-request-body-bytes` in `flapi.yaml` (16 MiB default) |
| `cors_allow_origins` | `std::optional<std::vector<std::string>>` | `std::nullopt` | Replaces `cors.allow-origins` and rejects disallowed `Origin` headers (including preflights) with `403` before auth/routing. An empty vector denies all browser origins; requests without `Origin` are unaffected |

---

## 4. MCP Authorization & Listing Filters

When `mcp.auth` is enabled, flAPI authenticates the caller first and passes the
resolved `flapi::McpPrincipal` (`authenticated`, `subject`, `email`, `roles`,
`auth_type`) into the host callbacks. All callbacks run concurrently on request
threads and **must be thread-safe**.

### Authorizing calls (`authorize_mcp_call` and `host_authorizes_mcp_calls`)

`Options::authorize_mcp_call` (`flapi::McpCallAuthorizer`) is invoked on every
MCP path (`mcp.path` and `/mcp/jsonrpc`) for every non-listing,
non-negotiation method (`tools/call`, `resources/read`, `prompts/get`,
`completion/complete`, `logging/setLevel`, `tasks/get`, `tasks/cancel`, and any
future execution method). It receives a `const flapi::McpCall&` with `method`,
`name`, `http_request`, `principal`, optional `arguments`, and optional
`endpoint` (valid for the duration of the call).

- Return `std::nullopt` to allow the call.
- Return a `flapi::McpCallRefusal` (`code` default `-32000`, `message`,
  optional JSON `data_json`) to reject the call with a JSON-RPC error.
- Throwing an exception refuses the call with `-32603` (the exception message
  is logged, not sent).

By default (`host_authorizes_mcp_calls = false`), flAPI's per-endpoint
`allowed-roles` checks still run after `authorize_mcp_call` returns
`std::nullopt`. Set `host_authorizes_mcp_calls = true` to make
`authorize_mcp_call` the sole MCP authorization policy (skipping endpoint
`allowed-roles` checks while keeping `mcp.auth` credential validation).
Setting `host_authorizes_mcp_calls = true` without `authorize_mcp_call` throws
`std::invalid_argument`. Pair with `mcp_only = true` if every query must pass
through `authorize_mcp_call` (REST endpoints keep flAPI's own `auth:` checks).

```cpp
opts.mcp_only = true;
opts.host_authorizes_mcp_calls = true;
opts.authorize_mcp_call = [](const flapi::McpCall& call)
    -> std::optional<flapi::McpCallRefusal> {
    if (!call.principal.authenticated) {
        return flapi::McpCallRefusal{-32000, "Authentication required", R"({"code":"unauth"})"};
    }
    if (call.method == "tools/call" && call.name == "restricted_tool") {
        return flapi::McpCallRefusal{-32000, "Tool blocked by host policy", ""};
    }
    return std::nullopt;
};
```

### Filtering listings (`mcp_list_filter`)

`Options::mcp_list_filter` (`flapi::McpListFilter`) shapes `tools/list`,
`resources/list`, `resources/templates/list`, and `prompts/list` per caller. It
receives a `const flapi::McpListItem&` (`kind`: `Tool`/`Resource`/`Prompt`,
`method`, `name`, `http_request`, `principal`, `endpoint`) and returns `true`
to include the item or `false` to hide it (exceptions fail closed and hide the
item). Pagination runs over the filtered items so cursors never leak hidden
entries. Listing filters do **not** replace `authorize_mcp_call` — always
enforce access in `authorize_mcp_call` as well.

---

## 5. Async MCP Task Hooks (`mcp_task_hooks`)

For `async: true` (or `async-after-ms`) tools submitted as 2026-07-28 MCP
tasks, `Options::mcp_task_hooks` (`flapi::McpTaskHooksFactory`) lets the host
wrap execution on the worker thread and customize cancellation messages:

```cpp
opts.mcp_task_hooks = [](const std::string& tool_name,
                         const std::string& principal) -> flapi::McpTaskHooks {
    // Runs on the request thread after authorize_mcp_call allows the call;
    // capture any request-scoped context here.
    flapi::McpTaskHooks hooks;
    hooks.around = [tool_name, principal](const std::string& task_id,
                                          const std::function<std::string()>& run) {
        // Set up host thread-locals / tracing / cancellation token, then run:
        return run();
    };
    hooks.on_cancel = [](const std::string& task_id) -> std::string {
        // Optional statusMessage returned on tasks/cancel and subsequent tasks/get
        return "Cancellation requested; waiting for external operation to stop";
    };
    return hooks;
};
```

- `mcp_task_hooks` runs on the submitting request thread before queueing; if it
  throws, no task is created and the caller gets `-32603`.
- `around` runs on the task's worker thread and must invoke `run()` at most
  once on that thread, returning its result envelope (or throwing to fail the
  task).
- `on_cancel` runs on the cancelling thread before flAPI interrupts the query
  and must be thread-safe against `around`.

---

## 6. Audit Callbacks (`mcp_call_finished` & `mcp_auth_failed`)

Hosts that maintain their own audit pipeline can hook MCP call completion and
authentication failures directly:

- **`Options::mcp_call_finished`** (`flapi::McpCallFinished`): called once per
  allowed non-listing/non-negotiation MCP call after the response is built with
  `(call, outcome, error_text, rows, duration_ms)`, where `outcome` is
  `flapi::McpCallOutcome::Ok` or `Error`. Does not fire when
  `authorize_mcp_call` refused/threw or on HTTP `401`. For async task
  submissions it fires once when the handle is returned (`rows = 0`), and
  subsequent `tasks/get` / `tasks/cancel` calls fire individually.
- **`Options::mcp_auth_failed`** (`flapi::McpAuthFailed`): called whenever MCP
  authentication rejects a request with HTTP `401`, with
  `(http_request, reason, issuer_if_known)` (e.g., `"missing_token"`,
  `"token_expired"`, `"unknown_issuer"`, `"invalid_token"`,
  `"invalid_credentials"`).

Both callbacks run concurrently on request threads and must be thread-safe. Any
exception they throw is caught and logged without affecting the client
response.

---

## 7. Atomic Endpoint Reloads (`reloadEndpoints()`)

Call `flapi->reloadEndpoints()` after adding, updating, or removing endpoint
files under `template.path` (for example, when installing a tool pack) without
restarting the server:

```cpp
flapi::EndpointsReloadResult res = flapi->reloadEndpoints();
// res.ok == true  -> res.outcome == Outcome::Published (res.added, res.removed, res.endpoint_count)
// res.ok == false -> Outcome::Invalid (res.errors lists every file/message)
//                 or Outcome::Conflict (concurrent config-service write; retry may succeed)
```

- **All-or-nothing validation:** every file is validated before anything
  switches (including duplicate REST/MCP names, missing templates, and
  `mcp_only` checks). On failure, the previously published set keeps serving
  unchanged.
- **Snapshot isolation & SSE push:** in-flight requests finish on the endpoint
  set they started with; new requests immediately see the published set. MCP
  sessions stay open, stale pagination cursors are rejected, and over plain
  HTTP flAPI pushes `notifications/{tools,resources,prompts}/list_changed` to
  connected SSE clients.
- **Pack versioning rule:** install new versions side-by-side (new directory or
  file names) rather than overwriting SQL templates in place, and keep removed
  files until in-flight requests on the old set finish.
- **Scope:** `reloadEndpoints()` reloads endpoint files under `template.path`
  (and syncs endpoint `auth.from-aws-secretmanager` blocks). Top-level
  `flapi.yaml` settings (`connections`, `auth`, `mcp`) are not reloaded.
- **Thread safety:** reloads are serialized and safe to call before `serve()`,
  while serving, after `stop()`, or even from inside `authorize_mcp_call`.

---

## Next

- [`examples/embed_host/main.cpp`](../../examples/embed_host/main.cpp) — full
  reference host exercising routes, `authorize_mcp_call`, `mcp_call_finished`,
  `mcp_auth_failed`, `reloadEndpoints()`, and lifecycle checks
- [MCP tools](./mcp-tools.md) — writing tools, resources, prompts, and tasks
- [MCP Apps & Dashboards](./mcp-apps.md) — serving interactive `ui://`
  dashboards
- [Observability](./observability.md) — logging, tracing, and audit logs
- [CONFIG_REFERENCE § 2.4.1](../CONFIG_REFERENCE.md#241-duckdb-hardening-duckdb-hardening) —
  how `duckdb-hardening` interacts with `harden_host_database`
