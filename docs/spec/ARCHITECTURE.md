# flAPI Architecture

This document provides a high-level overview of the flAPI system architecture.

## System Overview

flAPI is a SQL-to-API framework that generates REST APIs and MCP tools from SQL templates and YAML configurations. The system consists of several key components that work together to process requests.

```mermaid
graph TB
    subgraph "Client Layer"
        HTTP[HTTP Client]
        MCP[MCP Client]
        CLI[flapii CLI]
    end

    subgraph "Transport Layer"
        APIServer[APIServer<br/>Crow HTTP Framework]
        MCPServer[MCP Server<br/>JSON-RPC over HTTP]
    end

    subgraph "Middleware Layer"
        ReqCtx[RequestContextMiddleware<br/>identity · span · audit]
        CORS[FlapiCorsMiddleware + crow::CORSHandler]
        Auth[Auth Middleware<br/>+ pre-auth IP backstop]
        RateLimit[Rate Limit Middleware<br/>verified principal / IP]
    end

    subgraph "Observability"
        Tracing[FlapiTracing / SpanScope]
        Capture[CapturePolicy / redaction]
        AuditLog[AuditLogger]
        LogHandler[FlapiLogHandler]
    end

    subgraph "Request Processing"
        RequestHandler[Request Handler]
        MCPRouteHandlers[MCP Route Handlers<br/>JSON-RPC · SSE · Tasks]
        DashboardHandler[Dashboard App Handler<br/>MCP Apps ui:// · SVG fallback]
        Validator[Request Validator]
    end

    subgraph "Core Services"
        ConfigManager[ConfigManager<br/>Facade]
        DatabaseManager[DatabaseManager]
        CacheManager[CacheManager]
    end

    subgraph "Execution Layer"
        QueryExecutor[Query Executor]
        SQLTemplateProcessor[SQL Template Processor<br/>Mustache]
        MCPToolHandler[MCP Tool Handler]
    end

    subgraph "Data Layer"
        DuckDB[(DuckDB Engine)]
        Extensions[DuckDB Extensions<br/>postgres, httpfs, etc.]
        CacheTables[(Cache tables<br/>native or DuckLake)]
    end

    HTTP --> APIServer
    MCP --> MCPServer
    CLI --> APIServer

    APIServer --> ReqCtx --> CORS --> Auth --> RateLimit
    ReqCtx --> Tracing
    ReqCtx --> Capture
    ReqCtx --> AuditLog
    ReqCtx --> LogHandler
    MCPServer --> MCPRouteHandlers
    MCPRouteHandlers --> DashboardHandler

    RateLimit --> RequestHandler
    MCPRouteHandlers --> MCPToolHandler
    DashboardHandler --> DatabaseManager

    RequestHandler --> Validator
    RequestHandler --> ConfigManager
    RequestHandler --> QueryExecutor

    MCPToolHandler --> ConfigManager
    MCPToolHandler --> QueryExecutor

    ConfigManager --> DatabaseManager
    QueryExecutor --> SQLTemplateProcessor
    QueryExecutor --> DatabaseManager
    QueryExecutor --> CacheManager

    DatabaseManager --> DuckDB
    DuckDB --> Extensions
    CacheManager --> CacheTables
```

## Layered Architecture

flAPI follows a layered architecture pattern with clear separation of concerns:

### Layer 1: User/Config Layer
External inputs that define API behavior:
- **YAML Configurations** (`flapi.yaml`, `sqls/*.yaml`) - Endpoint definitions
- **SQL Templates** (`sqls/*.sql`) - Mustache-based query templates
- **HTTP/MCP Requests** - Client requests from external systems

### Layer 2: Transport Layer
HTTP server infrastructure:
- **APIServer** - Crow HTTP framework for REST endpoints
- **MCPServer** - JSON-RPC transport for MCP protocol
- **Middleware Chain** - CORS, rate limiting, authentication

### Layer 3: Request Processing
Business logic for handling requests:
- **RequestHandler** - REST request processing
- **MCPRouteHandlers** - MCP method dispatch
- **RequestValidator** - Parameter validation

### Layer 4: Core Services
Shared services and state management:
- **ConfigManager** - Configuration facade (see [components/config-system.md](./components/config-system.md))
- **DatabaseManager** - DuckDB access, one per server, injected (see [components/query-execution.md](./components/query-execution.md))
- **CacheManager** - Endpoint caches, native or DuckLake (see [components/caching.md](./components/caching.md))

### Layer 5: Execution Layer
Query preparation and execution:
- **QueryExecutor** - Renders templates and executes queries
- **SQLTemplateProcessor** - Mustache template expansion
- **MCPToolHandler** - Converts endpoints to MCP tools

### Layer 6: Data Layer
Storage and external data access:
- **DuckDB** - In-process OLAP database engine
- **Extensions** - Data source connectors (postgres, httpfs, json, etc.)
- **DuckLake** - Optional store for the caches: snapshots, and several instances on one catalog

## Key Components

| Component | File | Purpose |
|-----------|------|---------|
| **APIServer** | `src/api_server.cpp` | HTTP server, route registration, middleware setup |
| **ConfigManager** | `src/config_manager.cpp` | Facade for configuration loading and access |
| **ConfigLoader** | `src/config_loader.cpp` | YAML parsing and endpoint discovery |
| **ConfigValidator** | `src/config_validator.cpp` | Configuration validation rules |
| **ConfigSerializer** | `src/config_serializer.cpp` | JSON/YAML serialization of configs |
| **EndpointRepository** | `src/endpoint_repository.cpp` | Endpoint storage and lookup, behind a copy-on-write snapshot |
| **DatabaseManager** | `src/database_manager.cpp` | DuckDB connection management, query execution |
| **QueryExecutor** | `src/query_executor.cpp` | Template rendering and SQL execution |
| **SQLTemplateProcessor** | `src/sql_template_processor.cpp` | Mustache template processing |
| **RequestHandler** | `src/request_handler.cpp` | HTTP request processing |
| **RequestValidator** | `src/request_validator.cpp` | Parameter validation |
| **CacheManager** | `src/cache_manager.cpp` | Cache operations, native and DuckLake |
| **HeartbeatWorker** | `src/heartbeat_worker.cpp` | Background endpoint warm-up (every `heartbeat.worker-interval`, default 60 s) and cache refresh scheduler (on by default; checks every `cache.scheduler.scan-interval`, default `min(worker-interval, shortest cache.schedule)`) plus DuckLake compaction on `cache.ducklake.compaction.schedule`; calls `APIServer::warmEndpoint()` / `CacheManager::refreshCache()` directly, never the HTTP router |
| **MCPRouteHandlers** | `src/mcp_route_handlers.cpp` | MCP JSON-RPC, SSE `listChanged` stream, Tasks, and MCP `2026-07-28` handlers |
| **MCPToolHandler** | `src/mcp_tool_handler.cpp` | MCP tool execution and response shaping |
| **MCPSessionManager** | `src/mcp_session_manager.cpp` | Legacy MCP session state and SSE subscriber tracking |
| **MCPTaskManager** | `src/mcp_task_manager.cpp` | Background worker pool and DuckDB-backed persistence for `async` MCP Tasks |
| **DashboardLoader / Executor / AppHandler / Fallback** | `src/dashboard_*.cpp` | Dashboards as MCP Apps (`ui://`), DuckDB planner/linter contract, panel execution, and sanitized SVG/HTML fallback |
| **AuthMiddleware** | `src/auth_middleware.cpp` | JWT/Basic/OIDC authentication (runs before `RateLimitMiddleware` with pre-auth IP backstop) |
| **RateLimitMiddleware** | `src/rate_limit_middleware.cpp` | Verified-principal (`user` / `user-or-ip`) and per-IP rate limiting |
| **FlapiApp** | `src/include/flapi_app.hpp` | The single middleware-stack alias (`RequestContextMiddleware -> FlapiCorsMiddleware -> crow::CORSHandler -> AuthMiddleware -> RateLimitMiddleware`, compile-time `static_assert` and CI-guarded) |

### Observability

One request identity shared by traces, the audit log and application logs. See
[components/observability.md](./components/observability.md).

| Component | File | Purpose |
|-----------|------|---------|
| **RequestContext** | `src/request_context.cpp` | Per-request identity, one clock, thread-local scope |
| **RequestContextMiddleware** | `src/request_context_middleware.cpp` | Leftmost middleware: id, SERVER span, audit line |
| **FlapiTracing** | `src/flapi_tracing.cpp` (+ `_off.cpp`) | Provider lifecycle, exporters, counters |
| **SpanScope** | `src/trace_scope.cpp` (+ `_off.cpp`) | Opaque, pointer-sized RAII span handle |
| **TraceContext** | `src/trace_context.cpp` | W3C `traceparent` parsing, SEP-414 precedence |
| **CapturePolicy** | `src/trace_capture_policy.cpp` | Capture tiers, redact-then-clamp |
| **Redaction** | `src/redaction.cpp` | Credential-key stems, shared with the audit log |
| **TracingConfig** | `src/tracing_config.cpp` | The boot-only `tracing:` block |
| **FlapiLogHandler** | `src/flapi_log_handler.cpp` | Stamps ids onto every log line |
| **AuditLogger** | `src/audit_logger.cpp` | Audit JSONL records |
| **Semantic conventions** | `src/include/trace_semconv.hpp` | Attribute keys, one pinned revision |

`opentelemetry-cpp` links **PRIVATE**, and no header under `src/include/`
includes an OpenTelemetry header. `FLAPI_WITH_TRACING=OFF` swaps in no-op twins;
request ids, log correlation and audit coverage survive it.

### Self-Packaging (optional)

These components are loaded only when the running binary contains an
appended (or, on macOS, in-section) ZIP bundle. They let the same
artifact serve the API _and_ produce new bundled artifacts via
`flapi pack`.

| Component | File | Purpose |
|-----------|------|---------|
| **archive_io** | `src/archive_io.cpp` | RAII wrapper around libarchive; reads/writes ZIPs in memory, with `bytes_in_last_block=1` and `SOURCE_DATE_EPOCH` mtime stamping for reproducible builds. |
| **selfpath** | `src/selfpath.cpp` | Cross-platform self-binary path (`/proc/self/exe`, `_NSGetExecutablePath`, `GetModuleFileNameW`). |
| **bundle_locator** | `src/bundle_locator.cpp` | Reverse-scans for the ZIP EOCD record (Linux/Windows); on macOS prefers the reserved `__FLAPI/__bundle` Mach-O section. Tolerates trailing zero padding. |
| **macho_bundle** | `src/macho_bundle.cpp` | 64-bit Mach-O header + LC_SEGMENT_64 parser; writes the archive into the reserved section in place and re-invokes `codesign`. |
| **EmbeddedArchiveFileProvider** | `src/embedded_archive_file_provider.cpp` | `IFileProvider` implementation backed by a `std::shared_ptr<const ArchiveEntries>`. Sibling of `LocalFileProvider` / `DuckDBVFSProvider`. |
| **EmbeddedFileSystem** | `src/duckdb_embed_fs.cpp` | `duckdb::FileSystem` for the `embed://` scheme. Lets SQL templates do `read_csv('embed://data/x.csv')`. Same `ArchiveEntries` instance as `EmbeddedArchiveFileProvider`. |
| **pack** | `src/pack.cpp` | `flapi pack` / `info` / `unpack` subcommand logic. Enforces a default secret deny list (`*.env`, `secrets/*`, `*.pem`, `*.key`). |

## Data Flow

### REST Request Flow

```
1. HTTP Request arrives at APIServer (Crow)
2. RequestContextMiddleware mints the request id, starts the clock and the
   SERVER span, and makes the context ambient
3. Rest of the chain executes: `FlapiCorsMiddleware` → `crow::CORSHandler` → `AuthMiddleware` (with pre-auth IP backstop) → `RateLimitMiddleware` (`after_handle` unwinds in reverse so `FlapiCorsMiddleware` has the last word on CORS headers)
4. ConfigManager resolves the endpoint, returning a pinned EndpointRef
5. RequestHandler extracts parameters from query/path/body/header
6. RequestValidator applies validation rules
7. SQLTemplateProcessor expands Mustache template with params
8. DatabaseManager/QueryExecutor executes query on DuckDB
9. Results serialized to JSON and returned
10. The chain unwinds through RequestContextMiddleware, which writes the audit
    line, closes the span and sets X-Request-Id / X-Trace-Id — this happens on
    short-circuited requests (401, 429) too
```

### MCP Request Flow

```
1. JSON-RPC request arrives at MCP endpoint, through the same middleware chain
   as REST — trace context from params._meta is resolved before the handler runs
2. MCPRouteHandlers parses request and extracts method (whitelisted before it can
   become a span name)
3. Request dispatched to appropriate handler (tools/list, tools/call, etc.)
4. MCPToolHandler maps MCP tool call to endpoint configuration
5. Same execution path as REST: template → DuckDB → response
6. Results wrapped in MCP response format, as ONE span and ONE audit line for the
   whole call rather than one per protocol layer
```

For detailed request flows with sequence diagrams, see [REQUEST_LIFECYCLE.md](./REQUEST_LIFECYCLE.md).

### Self-Packaging Bootstrap

When `flapi` starts, _before_ loading the config:

```
1. main() calls detectAndRegisterEmbeddedBundle()
   ├─ bundle_locator::LocateBundleInSelf()
   │    macOS: probe __FLAPI/__bundle Mach-O section first
   │    fallback: reverse-scan EOCD signature from EOF
   ├─ if bundle found: read slice → archive_io::ReadArchive()
   └─ store entries in FileProviderFactory (process-wide shared_ptr)

2. main() proceeds to initializeConfig()
   ConfigLoader.loadYamlFile("flapi.yaml")
   ├─ FileProviderFactory::CreateProvider("flapi.yaml")
   │    bundle present + non-remote path → EmbeddedArchiveFileProvider
   │    no bundle              + non-remote → LocalFileProvider
   │    any remote scheme                    → DuckDBVFSProvider
   └─ provider.ReadFile() returns bytes (from bundle or disk)

3. After DatabaseManager is up, main() calls
   RegisterEmbeddedFileSystem() which adds the embed:// VFS to
   DuckDB so SQL templates can `read_csv('embed://data/foo.csv')`.
```

If no bundle is present (Linux/Windows shipped without `pack`, or
the trailing 1 KiB has been truncated), all bundle-aware components
silently return nullopt and the binary serves from the local
filesystem -- existing behaviour, zero churn.

## Protocol Support

flAPI supports two protocols from a unified configuration:

### REST API
- Standard HTTP methods: GET, POST, PUT, DELETE, PATCH
- Parameter sources: query string, path, body, headers
- JSON responses
- OpenAPI documentation generation

### MCP (Model Context Protocol)
- Dual-era JSON-RPC 2.0 over HTTP at `/mcp` (configurable via `mcp.path`) and alias `/mcp/jsonrpc`: stateless MCP `2026-07-28` (`server/discover`, `x-mcp-header`, Tasks) and legacy `initialize` sessions (`2024-11-05` … `2025-11-25`)
- Tools, Resources (including URI templates), Prompts, and Dashboards as MCP Apps (`ui://flapi/dashboards/<id>`, `flapi://dashboards/<id>`, view/render tools, and `/ui-assets/<version>/...`)
- Plain-HTTP SSE notification stream (`GET /mcp` / `GET /mcp/jsonrpc` with `Accept: text/event-stream`) pushing `notifications/*/list_changed` on endpoint or dashboard changes
- Background MCP Tasks (`async: true` tools) and OAuth Protected Resource metadata (`/.well-known/oauth-protected-resource`)
- AI/LLM integration with deny-by-default RBAC, dry-run previews, and description hygiene scanning

See [components/mcp-protocol.md](./components/mcp-protocol.md) and [components/dashboards-contract.md](./components/dashboards-contract.md) for MCP and Dashboard implementation details.

## Extension Points

flAPI can be extended through:

1. **DuckDB Extensions** - Add data source connectors (50+ available)
2. **Custom Validators** - Add validation types beyond built-in
3. **Authentication Providers** - OIDC, custom token validation
4. **Cache Strategies** - Custom refresh logic via templates
5. **Embedding** - A C++ program runs flAPI on its own DuckDB instance with
   `flapi::Embedder` (`src/include/embedder.hpp`); `examples/embed_host` is a working host
   (the host may also decide every MCP request but listing and negotiation, knowing the caller,
   arguments and endpoint: `Options::authorize_mcp_call`, alone in place of flAPI's
   `allowed-roles` checks with `Options::host_authorizes_mcp_calls`; show each caller only the
   tools, resources and prompts it may use with `Options::mcp_list_filter`; run each MCP task inside its own code on the
   worker thread, and explain a cancel that cannot stop the work, with `Options::mcp_task_hooks`; audit finished MCP
   calls and HTTP 401 authentication failures with `Options::mcp_call_finished` and `Options::mcp_auth_failed`; and keep flAPI's tasks, cloud secrets and
   service routes out of its instance and listener). `Embedder::reloadEndpoints()` switches the
   running server to the endpoint files as they are now (a host installing a tool pack): validated
   whole, then one swap of the copy-on-write endpoint table, each request finishing on the table it
   started with. Contract: `src/include/embedder.hpp`; mechanics:
   [components/config-system.md](./components/config-system.md).

## Related Documentation

- [DESIGN_DECISIONS.md](./DESIGN_DECISIONS.md) - Why these patterns were chosen
- [REQUEST_LIFECYCLE.md](./REQUEST_LIFECYCLE.md) - Detailed request flow
- [components/](./components/) - Component-level documentation
