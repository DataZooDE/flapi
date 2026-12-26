# Design Decisions

This document explains the rationale behind key architectural and design decisions in flAPI.

## 1. One injected DatabaseManager, no singleton

**Decision:** A `DatabaseManager` is created by whoever runs flAPI - `main()` for the
`flapi` server, `flapi::Embedder` for a host program - and handed to everything that needs
it (`APIServer`, `ConfigService` and its handlers, `AuthMiddleware`, the MCP handlers, the
cache refresh command). There is no `getInstance()`.

**Rationale:**
- DuckDB is an in-process engine: one instance per server, with its extensions, secrets and
  attached catalogs, shared by every request
- A host program (see `src/include/embedder.hpp`) owns its DuckDB instance and must be
  able to hand it to flAPI; a singleton that opens its own database cannot take it
- Dependencies are visible in constructors, and a test builds exactly what it needs

**Implementation:**
```cpp
auto db_manager = std::make_shared<DatabaseManager>();
db_manager->initializeDBManagerFromConfig(config_manager);              // flapi opens the database
db_manager->initializeDBManagerFromHostDatabase(config_manager, host);  // or uses the host's
APIServer server(config_manager, db_manager);
```

**Tradeoffs:**
- (+) flAPI can run inside another program, on that program's database
- (+) No hidden global state between components
- (-) Some state is still process-wide: logging, tracing, telemetry, cloud credentials, the
  file providers the configuration is read through (and the database they use for remote
  reads, `SetVfsDatabase`). One flAPI server per process; `flapi::Embedder` enforces it
  (a second live one throws), and a new one can be built once the first is destroyed.
- (-) `CacheManager` holds its `DatabaseManager` by `shared_ptr`: only `reset()` breaks that
  cycle, so a host that outlives flAPI tears it down with `reset()`, not `shutdown()`.

**Source files:** `src/include/database_manager.hpp`, `src/database_manager.cpp`, `src/embedder.cpp`

---

## 2. Facade Pattern for ConfigManager

**Decision:** ConfigManager acts as a facade that delegates to specialized classes.

**Rationale:**
- Configuration is complex: YAML parsing, validation, serialization, endpoint storage
- Single class would violate Single Responsibility Principle
- Facade provides unified API while internal classes handle specific concerns

**Implementation:**
```cpp
// src/include/config_manager.hpp:560-564
std::unique_ptr<ConfigLoader> config_loader;
std::unique_ptr<EndpointRepository> endpoint_repository;
std::unique_ptr<ConfigValidator> config_validator;
std::unique_ptr<ConfigSerializer> config_serializer;
```

**Delegated responsibilities:**
| Class | Responsibility |
|-------|----------------|
| `ConfigLoader` | YAML file loading, recursive directory scanning |
| `EndpointRepository` | Endpoint storage, lookup by path/slug |
| `ConfigValidator` | Configuration validation rules |
| `ConfigSerializer` | JSON/YAML serialization |
| `EndpointConfigParser` | Parsing endpoint YAML into structs |

**Tradeoffs:**
- (+) Clean separation of concerns
- (+) Each delegated class is testable in isolation
- (+) Easy to extend without modifying facade
- (-) More files to navigate
- (-) Indirection can obscure control flow

**Source files:** `src/config_manager.cpp`, `src/config_loader.cpp`, `src/endpoint_repository.cpp`, `src/config_validator.cpp`, `src/config_serializer.cpp`

---

## 3. Unified REST/MCP Configuration

**Decision:** REST endpoints and MCP tools share the same configuration format.

**Rationale:**
- Many APIs need both REST and MCP access
- Duplicating configurations would cause drift
- Same endpoint can serve both protocols with different interfaces

**Implementation:**
```yaml
# sqls/customers.yaml - serves both REST and MCP
url-path: /customers
method: GET
request:
  - field-name: id
    field-in: query
template-source: customers.sql

mcp-tool:
  name: get_customers
  description: Retrieve customer data
```

**EndpointConfig type detection:**
```cpp
// src/include/config_manager.hpp:223-229
Type getType() const {
    if (!urlPath.empty()) return Type::REST;
    if (mcp_tool.has_value()) return Type::MCP_Tool;
    if (mcp_resource.has_value()) return Type::MCP_Resource;
    if (mcp_prompt.has_value()) return Type::MCP_Prompt;
    return Type::Unknown;
}
```

**Tradeoffs:**
- (+) Single source of truth for endpoint definition
- (+) Automatic MCP tool generation from REST endpoints
- (+) Consistent parameter handling across protocols
- (-) MCP-specific features require optional fields
- (-) Configuration complexity increases

**Source files:** `src/include/config_manager.hpp` (EndpointConfig struct)

---

## 4. Mustache for SQL Templates

**Decision:** Use Mustache templating for SQL generation.

**Rationale:**
- Mustache is logic-less, preventing complex templates
- Clear distinction between double `{{ }}` and triple `{{{ }}}` braces
- Conditional sections for optional parameters
- Familiar to many developers

**Implementation:**
- Triple braces `{{{ }}}` - raw output, no escaping of any kind (used inside quoted string literals; the validator is the defence)
- Double braces `{{ }}` - HTML-escaped output; outside a section and on a field with a typed validator it is replaced by `?` and bound as a prepared-statement parameter
- Sections `{{#param}}...{{/param}}` - Conditional rendering

**Example:**
```sql
SELECT * FROM customers
WHERE 1=1
{{#params.id}}
  AND customer_id = {{{ params.id }}}
{{/params.id}}
```

**Tradeoffs:**
- (+) Simple, declarative templates
- (+) Prepared-statement binding for typed `{{ params.x }}` and plain-value `{{{ params.x }}}` sites outside sections (note: neither brace form performs SQL quote escaping; validators and binding provide the defence)
- (+) Familiar syntax
- (-) Limited logic capabilities
- (-) No loops or complex conditionals
- (-) Mustache escaping rules can be confusing

**Source files:** `src/sql_template_processor.cpp`

---

## 5. Cache tables: native by default, DuckLake on request

**Decision:** A cache is a table that a populate template writes and a serving
template reads. By default it is an ordinary table in flAPI's own DuckDB database
(`cache.backend: native`). `cache.backend: ducklake` puts the same tables into a
DuckLake catalog.

**Rationale:**
- A table, not a per-request memo: every query shape (filters, pages, aggregates,
  MCP tools) reads one refreshed copy, and the source sees one query per schedule
- Native, because one instance needs nothing more. Before `#323` a `cache:` block
  without a DuckLake catalog answered `503`, and `--validate-config` passed
- DuckLake where its cost buys something: several instances on one cache (a DuckDB
  file belongs to one process), data in a bucket, time travel and history
- One engine for both. The templates name the table through `{{cache.catalog}}`,
  so a project switches backends without touching them. The code asks for the
  backend only where snapshots matter

**Why a file, and why there:** the main database without `db_path` was always in
memory, so every restart would have paid for every populate query again.
`flapi_cache.db` appears in the directory flAPI is started from, and only when an
endpoint has a native cache; `db_path: ':memory:'` opts out. The file, not a second
attached database, because a template and its connections already work in the main one.

**Why an audit log on native too:** without snapshots it is the only record of when a
table was refreshed (the watermark, the schedule after a restart) and of which tables
are flAPI's (`drop-table` must not take a user's). So pruning never removes a table's
last successful refresh.

**Cache modes:**
| Mode | Description | Use Case |
|------|-------------|----------|
| Full Refresh | Replace entire table | Small, frequently changing data |
| Incremental Append | Add new rows only | Append-only logs, events |
| Incremental Merge | Insert/update/delete | Complex change tracking |

**Implementation:**
```yaml
cache:
  enabled: true
  table: customers_cache
  schedule: "6h"
  primary-key: [id]
  cursor:
    column: updated_at
    type: timestamp
```

**Tradeoffs:**
- (+) A cache needs one block in one endpoint file
- (+) Flexible refresh strategies
- (-) Native: one process, no history. A database file that `init` SQL writes to
  keeps those tables, so `CREATE TABLE` needs `IF NOT EXISTS`
- (-) DuckLake: an extension, a catalog and a data path to look after, and snapshots
  that need retention
- (-) Learning curve for cache templates

**Source files:** `src/cache_manager.cpp`, `src/heartbeat_worker.cpp`, `src/server_startup.cpp` (`ChooseNativeCacheDatabase`)

---

## 6. Middleware Chain Pattern

**Decision:** Use Crow's middleware chain for cross-cutting concerns.

**Rationale:**
- Authentication, rate limiting, CORS are orthogonal to business logic
- Middleware pattern allows clean composition
- Each middleware can short-circuit the chain
- `before_handle` runs in declaration order and `after_handle` in reverse, and
  **`after_handle` still runs on a short-circuit** — Crow unwinds through every
  outer middleware. This is load-bearing twice over: it is how CORS headers reach
  a 401 response, and how the audit line and server span are still emitted for a
  request rejected before the handler.

**Implementation:**

`FlapiApp` is defined once in `src/include/flapi_app.hpp` (with compile-time `static_assert` checks on middleware positions) and never spelled out again elsewhere. Spelling a second Crow app template instantiation anywhere else produces a distinct, valid C++ type with a default-constructed, unconfigured middleware tuple — which presents as "MCP spans are missing" or missing auth/CORS. `scripts/check_crow_app_alias.sh` fails CI on any bare instantiation outside `flapi_app.hpp`.

**Middleware order (`FlapiApp`):**
1. `RequestContextMiddleware` — request identity, SERVER span, audit line. Leftmost
   so that requests rejected later (401, 403, 429) are still observed.
2. `FlapiCorsMiddleware` — flAPI's origin allowlist and `cors.reject-disallowed-origins` policy.
   Declared *before* `crow::CORSHandler` because `after_handle` runs in reverse order, giving
   `FlapiCorsMiddleware` the last word to overwrite or strip Crow's default wildcard headers.
3. `crow::CORSHandler` — Crow's built-in CORS baseline handling.
4. `AuthMiddleware` — JWT/Basic/OIDC authentication and role enforcement (with a pre-auth per-IP
   rate-limit backstop so unauthenticated floods cannot exhaust auth/PBKDF2 workers). Runs before
   `RateLimitMiddleware` so `user` / `user-or-ip` rate-limit buckets key on verified principals
   rather than forged or rotated `Authorization` headers.
5. `RateLimitMiddleware` — request rate limiting (per-IP, verified-principal `user`, or `user-or-ip`).

**Tradeoffs:**
- (+) Separation of concerns
- (+) Reusable across endpoints
- (+) Easy to add/remove middleware
- (-) Order matters and can cause bugs
- (-) Debugging middleware interactions is harder
- (-) The unwind-on-short-circuit contract is easy to get backwards. Getting it
  backwards once produced a duplicate audit line on every 401, past a test that
  asserted "at least one" line and was therefore blind to it.

**Source files:** `src/include/flapi_app.hpp`, `src/request_context_middleware.cpp`,
`src/cors_middleware.cpp`, `src/auth_middleware.cpp`, `src/rate_limit_middleware.cpp`

---

## 7. JSON-RPC for MCP Transport

**Decision:** Use JSON-RPC 2.0 for MCP protocol transport.

**Rationale:**
- MCP specification requires JSON-RPC 2.0
- Simple request/response pattern
- Well-defined error handling
- Language-agnostic

**Implementation:**
```cpp
// src/mcp_route_handlers.cpp - method dispatch
MCPResponse dispatchMCPRequest(const MCPRequest& request) {
    if (request.method == "initialize") return handleInitializeRequest(request);
    if (request.method == "tools/list") return handleToolsListRequest(request);
    if (request.method == "tools/call") return handleToolsCallRequest(request);
    // ...
}
```

**Tradeoffs:**
- (+) Protocol compliance
- (+) Structured error responses
- (+) Session management support
- (-) More verbose than REST
- (-) Requires JSON-RPC parsing layer

**Source files:** `src/mcp_route_handlers.cpp`, `src/mcp_types.hpp`

---

## 8. Defense-in-Depth Security

**Decision:** Multiple layers of input protection.

**Rationale:**
- SQL injection is a critical risk
- No single protection is foolproof
- Validators and escaping complement each other

**Security layers:**
1. **Validators** - Whitelist validation (type, range, pattern)
2. **Prepared-statement parameter binding** - Typed `{{ params.x }}` and plain-value `{{{ params.x }}}` sites outside sections bind via `duckdb_bind_*` (neither brace form performs SQL quote escaping; inside sections and identifier slots, validators and quoting discipline are the defence)
3. **Input constraints** - Length limits, allowed characters, body size limit (`max-request-body-bytes`)
4. **Authorisation** - `auth.roles` is enforced (`403`); a top-level `auth:` block protects every
   endpoint that does not declare its own (§12); deny-by-default `allowed-roles` on MCP tools and dashboards
5. **Opaque server errors** - a `500` carries only a `request_id`; the SQL, paths and database error
   go to the server log under that id, never to the caller

**Implementation:**
```yaml
request:
  - field-name: customer_name
    validators:
      - type: string
        max-length: 200
        regex: "^[a-zA-Z0-9 ]+$"
```

**Tradeoffs:**
- (+) Multiple barriers to exploitation
- (+) Clear validation rules in configuration
- (+) Fails fast with descriptive errors
- (-) Can be overly restrictive
- (-) Validator configuration overhead

**Source files:** `src/request_validator.cpp`, `src/include/config_manager.hpp` (ValidatorConfig)

---

## 9. Self-Packaging via Appended ZIP

**Decision:** Bundle the config tree (`flapi.yaml` + endpoint YAMLs +
SQL templates + small data files) into the flapi executable itself,
producing a single self-contained artifact deployable via `scp`.
Four sub-decisions form the design:

### 9a. ZIP appended after the executable

**Why ZIP, not tar/7z/custom container:**

- The ZIP End-of-Central-Directory (EOCD) record is _designed_ to be
  found by a reverse scan from EOF -- that is precisely why ZIPs
  appended to SFX headers, AppImage payloads, etc. remain valid.
- ELF and PE loaders ignore trailing bytes after their own structures;
  the appended ZIP is invisible at execution time. (Mach-O is the
  awkward case -- see 9d.)
- `libarchive` reads and writes ZIPs from memory buffers without
  touching disk, and is already vcpkg-available.

**Why-not the alternatives:**

- **tar:** no EOCD-equivalent self-locator; we'd have to invent one.
- **7z:** modern C++ surface is nicer (`bit7z`), but the format
  doesn't tolerate arbitrary leading bytes as gracefully and lacks
  ZIP's reverse-scan property.
- **Custom container:** every byte of complexity is one we'd need to
  defend against drift. ZIP is documented, ubiquitous, debuggable
  with `unzip -l`.

**The spike caught one ZIP-specific gotcha:** libarchive's default
output rounds up to a 10240-byte tar-block boundary, padding with
zeros. That pushes the EOCD record off file-EOF and a naive reverse
scan misses it. Fix in `archive_io.cpp`:
```cpp
archive_write_set_bytes_in_last_block(a, 1);
```

### 9b. Reuse the existing `IFileProvider` abstraction

flapi already routes every file read through `IFileProvider`
(`src/include/vfs_adapter.hpp`), with two implementations: local disk
and DuckDB's VFS (for `s3://`, `gs://`, etc). Adding a third --
`EmbeddedArchiveFileProvider` -- serves config files straight from
the decompressed in-memory archive. The `FileProviderFactory` picks
it whenever a bundle is detected at startup.

**Why-not extract-to-tmpdir:**

- Race conditions on parallel `pack` invocations on the same host.
- File-permission surprises (umask, immutable tmpfs).
- Disk pressure on small container images.
- No way for SQL templates to reference files inside an extracted
  tree _by their bundle-relative path_, which we want for
  reproducible config.

The result: `ConfigLoader`, `SqlTemplateProcessor`, endpoint
handlers, and everything else read through `IFileProvider` exactly
as before. The factory's dispatch is the only seam.

### 9c. `embed://` DuckDB FileSystem for SQL-side reads

SQL templates often contain `read_csv('data/foo.csv')` or
`read_parquet('s3://...')`. These bypass `IFileProvider` entirely
and hit DuckDB's `VirtualFileSystem`. Registering a custom
`duckdb::FileSystem` for the `embed://` scheme makes
`read_csv('embed://data/foo.csv')` resolve to the same in-memory
ArchiveEntries map.

**Why a separate filesystem (vs. forcing every read through
IFileProvider):**

- DuckDB's CSV/Parquet readers stream data with seek-based access.
  Going through `IFileProvider::ReadFile` would materialise the
  whole file as a `std::string` first -- defeating streaming.
- The DuckDB `embed://` filesystem subclasses `duckdb::FileSystem`
  and serves bytes from the shared `ArchiveEntries` pointer
  directly, so DuckDB streams as if from a real file.

**Spike-caught requirement:** `Glob()` and `SeekPosition()` _must_
be overridden, not just `OpenFile` / `Read` / `Seek`. `read_csv()`
expands paths via `Glob` before opening; the base `FileSystem`
throws "not implemented" rather than no-oping.

### 9d. Reserved-segment + re-codesign on macOS

Mach-O is the awkward case: appending bytes after `__LINKEDIT`
invalidates the codesign signature, breaking notarisation.

**Decision:** allocate a placeholder `__FLAPI/__bundle` section at
link time (16 MiB default, configurable via
`FLAPI_RESERVED_BUNDLE_MIB`). `flapi pack` overwrites the section
in place rather than appending, then invokes `codesign --force
--sign $CODESIGN_IDENTITY` (defaulting to `-` for ad-hoc) so the
signature covers the new bytes.

**Why-not:** the trailing-append-and-resign approach used by the
spike works for ad-hoc use but produces a binary that fails
notarisation. The reserved-segment approach is the
industry-standard fix used by AppImage, PyInstaller, Wails.

**Tradeoffs:**
- (+) Single artifact deploys via `scp`; container images shrink
  (`COPY sqls/` step removed).
- (+) Reproducible builds (`SOURCE_DATE_EPOCH` + sorted entries) --
  CI asserts `sha256(pack(x)) == sha256(pack(x))`.
- (+) Existing operators see _zero_ change -- if no bundle is
  appended, all code paths fall back to filesystem mode.
- (-) Bundled binaries are immutable; live edits require a rebuild.
- (-) Reserved-segment size is a hard cap at link time (default
  16 MiB; rebuild with a larger value if needed).
- (-) Universal/fat Mach-O binaries are out of scope (parser handles
  thin 64-bit only); release artifacts are per-architecture thin.

**Source files:** `src/archive_io.cpp`, `src/bundle_locator.cpp`,
`src/selfpath.cpp`, `src/embedded_archive_file_provider.cpp`,
`src/duckdb_embed_fs.cpp`, `src/macho_bundle.cpp`, `src/pack.cpp`

**Tests:** 35+ Catch2 unit tests across the listed source files;
8 pytest integration tests (`test/integration/test_self_packaging.py`);
4 macOS-specific tests (skipped on non-Darwin); CI smoke jobs on all
four supported platforms (#49 / `.github/workflows/build.yaml`).

---

## 10. OpenTelemetry Observability

**Decision:** Emit W3C-correlated OpenTelemetry traces for every request, sharing
one request identity with the audit log and the application log, off by default.

**Rationale:**
- flAPI advertises MCP revision `2026-07-28`, which via SEP-414 reserves
  `traceparent`/`tracestate`/`baggage` in `params._meta`. flAPI parsed `_meta` and
  *discarded* the trace context conforming clients already sent. That is a
  conformance defect, not a feature request.
- As an ordinary HTTP service flAPI was invisible: no server spans, no RED
  metrics, no way to answer "which request was slow".
- Four uncorrelated mechanisms (PostHog telemetry, audit JSONL, Crow logs, Arrow
  metrics) and three separate clocks timed overlapping work with no shared id.

**Tradeoffs:**
- (+) One span tree, joinable to audit and logs by a shared id
- (+) flAPI stops being a trace terminator for the services it calls
- (-) +4.9 MiB binary, and protobuf/abseil in the link
- (-) A second consent model to explain alongside product telemetry

**Source files:** `src/flapi_tracing.cpp`, `src/trace_scope.cpp`,
`src/request_context_middleware.cpp`, `src/trace_context.cpp`,
`src/trace_capture_policy.cpp`, `src/redaction.cpp`

**Tests:** `test/cpp/test_trace_*.cpp`, `test/integration/test_tracing_*.py`

---

### 10a. Use the OpenTelemetry C++ SDK, not a hand-rolled OTLP client

**Decision:** Depend on `opentelemetry-cpp` rather than writing OTLP over the
already-linked libcurl.

**Rationale:**
- The wire format is the easy part. `BatchSpanProcessor`, retry and backoff,
  samplers, W3C propagators and the Recordable model are what a hand-rolled
  pipeline gets wrong, quietly, under load.
- A custom `SpanExporter` layered on the SDK would *not* have removed abseil: the
  vcpkg port depends on it unconditionally. Only dropping the SDK removes it, and
  that trade was not worth the correctness risk.

**Tradeoffs:**
- (+) Sampling, batching and retry are somebody else's tested code
- (-) protobuf + abseil enter a link that also contains static DuckDB
- (-) abseil's exported `cxx_std_20` requirement drove decision 10c

---

### 10b. Pin opentelemetry-cpp 1.24.0 through a vcpkg overlay port

**Decision:** Carry `ports/opentelemetry-cpp/` in-repo rather than bumping the
vcpkg baseline.

**Rationale:**
- The pinned baseline offers 1.17.0, which **does not compile**: 136 of its
  headers use fixed-width integer types without including `<cstdint>`. Verified
  failing on GCC 13 in the CI image, not only on a newer local toolchain.
- 1.24.0 also provides the `otlp-file` feature, which is what makes the
  air-gapped topology a shipped feature rather than a flAPI-specific exporter we
  would have had to write and maintain.
- An overlay port changes one dependency. Moving the baseline changes all of them,
  in a release that was not asking for it.

**Implementation:**
```json
// vcpkg-configuration.json
{ "overlay-ports": ["./ports"] }
```

**Tradeoffs:**
- (+) One dependency moves; the rest of the baseline is untouched
- (+) `otlp-file` without a bespoke exporter
- (-) An in-repo port to maintain, with a pinned SHA512 and a patch

---

### 10c. C++20 project-wide, with DuckDB pinned to C++17

**Decision:** Build flAPI at C++20 and DuckDB's subdirectory at C++17, saving and
restoring `CMAKE_CXX_STANDARD` around it.

**Rationale:**
- abseil sets `ABSL_PROPAGATE_CXX_STD`, exporting
  `INTERFACE_COMPILE_FEATURES "cxx_std_20"`. That raised **only** `flapi-lib`,
  while tests and `main` stayed at C++17 — and consuming C++20-built abseil from
  C++17 is an ABI split. It presented as a **segfault** in `auth_middleware_test`
  reading `endpoint->auth.type`, not as a compile error. One standard everywhere
  was the fix; `scripts/check_cxx_standard_uniform.sh` guards it.
- But C++20 removed `std::uncaught_exception()`, which DuckDB calls at
  `src/common/exception.cpp:55` behind `#if __cplusplus >= 201703L`. MSVC reports
  `__cplusplus` as `199711L` without `/Zc:__cplusplus`, so the guard passes and
  the call does not compile. Windows CI broke on exactly this.

**Implementation:**
```cmake
# CMakeLists.txt - DuckDB is built at C++17, NOT flAPI's C++20
set(FLAPI_CXX_STANDARD ${CMAKE_CXX_STANDARD})
set(CMAKE_CXX_STANDARD 17)
add_subdirectory(duckdb EXCLUDE_FROM_ALL)
set(CMAKE_CXX_STANDARD ${FLAPI_CXX_STANDARD})
```

**Why-not the alternatives:**
- *Pass `/Zc:__cplusplus` to DuckDB on MSVC* — keeps one standard everywhere,
  which is genuinely tidier. Rejected for now only because it changes DuckDB's
  own compilation on one platform; worth revisiting.
- *Stay at C++17 and suppress abseil's propagation* — puts back the exact ABI
  split that segfaulted.

**Tradeoffs:**
- (+) Windows builds; abseil's requirement is satisfied uniformly for flAPI
- (-) Two standards in one binary. flAPI does reach DuckDB's **C++** API — it
  includes `duckdb.hpp` and subclasses `duckdb::FileSystem` for `embed://` — so
  this boundary carries real vtables, not just C calls. It is believed safe
  because standard-library layouts are stable across `-std` levels and DuckDB's
  headers contain no `__cplusplus`-gated members, but it is a boundary that has
  already produced one segfault in this epic. The `embed://` tests that cross it
  run on all platforms deliberately.

---

### 10d. No OpenTelemetry type in any header

**Decision:** `SpanScope` is an opaque, pointer-sized handle; `opentelemetry-cpp`
links `PRIVATE`.

**Rationale:**
- `otlp-http` drags in protobuf and abseil. Letting those into a header that
  `config_manager.hpp` includes recompiles ~80 translation units plus the test
  binary, and grows the `-Wl,--no-undefined` link surface.
- `PRIVATE` is the sole exception to that CMake block's `PUBLIC` convention, and
  is what makes the quarantine real rather than a convention.

**Implementation:**
```cpp
// src/include/trace_scope.hpp
class SpanScope {
    struct Impl; Impl* impl_ = nullptr;   // sizeof == sizeof(void*)
};
```

**Tradeoffs:**
- (+) One TU rebuilds when the OTel version changes, not eighty
- (+) `FLAPI_WITH_TRACING=OFF` becomes a real build, not a wish
- (-) An extra indirection, and a hand-written twin to keep in step
- (-) `setAttr` needs an explicit `const char*` overload; without it every string
  literal binds to the `bool` overload and exports as `true`

---

### 10e. Copy-on-write endpoint table

**Decision:** Hold endpoints as `shared_ptr<const vector<EndpointConfig>>`, swapped
atomically on reload; readers pin a snapshot through `EndpointRef`.

**Rationale:**
- This fixed a **real use-after-free**. `getEndpointForPathAndMethod` returned a
  raw pointer into a `std::vector` that `refreshConfig` and the config-service
  routes cleared and re-`push_back`-ed with no lock against in-flight requests.
- Tracing would have widened that window from inside one handler to across
  `before_handle → handler → after_handle`, so it had to be fixed first, not
  alongside.
- It is also the precondition that makes `RequestContext`'s `string_view` fields
  safe.

**Tradeoffs:**
- (+) Readers never observe a mutating table; reload needs no reader lock
- (+) A reload costs one vector copy, on a path that is not hot
- (-) `EndpointRef` is `[[nodiscard]]` and **must be bound to a named variable**.
  Used as a temporary, the snapshot releases at the end of the full expression
  and the pointer dangles — the very bug it exists to prevent.

---

### 10f. The `tracing:` block is boot-only

**Decision:** Tracing configuration is read once at startup and never re-read.

**Rationale:**
- The provider owns a processor thread and an exporter; swapping them under live
  traffic is a source of races for no real operator benefit.
- `getAuditLogger()` already ignored reloads, so boot-only matches the neighbouring
  behaviour instead of inventing a second rule.
- `ConfigManager::refreshConfig()` throws `Not implemented` today in any case.

**Tradeoffs:**
- (+) No lifecycle races on the provider, policy or middleware snapshots
- (-) Changing an exporter endpoint needs a restart, and the docs must say so
  plainly or operators will assume otherwise

---

## 11. The Cache Serves Long-Lived Servers; Serverless Reads Data in Place

**Context:** A team moving flAPI from App Runner to Cloud Run (scale-to-zero)
reported 6–17 minute cold starts, multi-GiB containers and 20-minute deploys.
The common cause was that every instance, and every CI run, filled the
per-instance cache from BigQuery at boot, for data rebuilt once a day.

**Decision:** Keep the cache as it is, but make every boot-time cost optional:

- `cache.warmup: always | if-empty | never` (plus `--cache-warmup`,
  `FLAPI_CACHE_WARMUP`, and the same key in an endpoint file). The default stays
  `always`. A skipped cache whose table is missing is *unbuilt*: its endpoint
  answers `503 cache_not_built`, and `/health` answers `200 degraded`. A
  probe or smoke test can pass while a monitor still sees the problem.
- `cache.ducklake.read-only: true` for replicas of a catalog another process
  writes. It implies `never`, no scheduled maintenance, and `409` on cache
  mutations.
- `flapi cache refresh` turns the writer into a job (a Cloud Run Job or an
  Airflow task) instead of an always-on server.
- `flapi pack --with-extensions` puts the same extensions into the self-packaging
  bundle (§ 9). They are extracted once, content-addressed, at startup, so the
  single-binary deployment needs no network either.
- Extensions are resolved when the image is built, not when it boots:
  `duckdb.default-extensions` (configurable), `flapi extensions install`,
  `FLAPI_EXTENSION_DIRECTORY`, `FLAPI_EXTENSIONS_OFFLINE`, and a `-runtime`
  image.

For batch data the recommended pattern is no cache at all. The template
reads versioned Parquet in place ([guides/serverless.md](../guides/serverless.md)).

**Tradeoffs:**
- (+) Startup no longer depends on source size or network egress
- (+) Writer and readers are separated without a second binary
- (-) `unbuilt` returns 200 on `/health`. A deployment whose caches are never
  built looks healthy to a probe, so the guide tells operators to alert on
  `degraded`.
- (-) `if-empty` serves a table built by an earlier config. A changed
  populate template is not detected; force a refresh after changing it.

**Source files:** `src/cache_manager.cpp`, `src/config_manager.cpp`,
`src/extension_installer.cpp`, `src/cache_refresh_command.cpp`,
`src/heartbeat_worker.cpp`, `src/database_manager.cpp`

**Tests:** `test/cpp/cache_warmup_mode_test.cpp`,
`test/cpp/extension_installer_test.cpp`, `test/cpp/ducklake_reader_test.cpp`,
`test/integration/test_serverless_startup.py`

---

## 12. Configured Means Enforced: Inheriting Auth, Scheduling by Default

**Context:** Several keys were documented, parsed and then read by nothing: a top-level `auth:` block
protected no endpoint, `auth.roles` was never checked, `cache.scheduler` defaulted to off so a
`cache.schedule` silently never ran, `scheduler.scan-interval` and `cache.ducklake.retention` were ignored.
A config that *reads* as protected and scheduled must *be* protected and scheduled.

**Decision:**
- The top-level `auth:` block is the default for every REST endpoint without its own block. An
  endpoint block **replaces** it rather than merging, so what an endpoint file says is the whole
  truth for that endpoint; `auth: {enabled: false}` is the explicit opt-out. Startup logs how many
  endpoints inherit and how many opt out.
- `auth.roles` is checked after authentication; failing it is `403`, never `401`, because retrying
  with the same credentials cannot help.
- The cache scheduler is on by default; `cache.scheduler.enabled: false` turns it off with a
  warning. `scan-interval` defaults to the shortest schedule so a `10s` schedule is not silently a
  minute. There is no refresh at boot beyond warm-up: the first scheduled refresh is one schedule
  after the last real one.
- `cache.ducklake.retention` is the default for caches without their own, again replaced, not merged.
- Keys that still do nothing (`field-type`, `server-name`, connection `log-queries`, …) warn at load.

**Tradeoffs:**
- (+) No silent gap between the config and the running server
- (-) Upgrading changes behaviour: endpoints under an enabled global block start answering `401`,
  and schedules that never ran start running. Both are listed as upgrade notes in the changelog.
- (-) Replace-not-merge means an endpoint that wants one extra role restates the whole block.

**Source files:** `src/config_manager.cpp` (`applyGlobalAuthDefault`, `parseCacheConfig`),
`src/auth_middleware.cpp` (`hasRequiredRole`), `src/heartbeat_worker.cpp` (`CacheScanInterval`,
`logSchedulerSetup`), `src/cache_manager.cpp` (`effectiveRetention`)

---

## 13. Default Extensions Ship Next to the Binary (#245)

**Decision:** release archives and Docker images carry the signed default DuckDB extensions in
`extensions/<version>/<platform>/` beside the executable; flapi adds that directory to DuckDB's `extension_directories` **after** the user
directory (`['~/.duckdb/extensions', '<bin>/extensions']`) when nothing else is configured.

**Alternatives considered** (issue #245): linking the extensions into the binary (out-of-tree builds of
httpfs/postgres/... on four platforms, ABI-coupled, every fix needs a flapi release), and packing them by
default (only helps packed binaries). Shipping files keeps the official signatures and costs CI one
`flapi extensions install` per platform.

**Why that order:** DuckDB installs into the first directory and loads from the first that has the file.
With the user directory first, the shipped directory is never written (it may be read-only, e.g. inside a
system package or an image), extensions outside the default set install as before, and a deliberately installed
copy (`FORCE INSTALL`) overrides a shipped one without a flapi release. Seeding a writable cache from the
shipped files was rejected: it duplicates ~200 MB per host for no gain. An explicit directory
(`duckdb.extension_directory`, `FLAPI_EXTENSION_DIRECTORY`) or a bundle's replaces the shipped one rather
than adding to it, so what an operator configured is exactly what is used and nothing loads twice.

**Not in the wheels:** the `flapi-io` wheels (flapi + flapii) would be ~155 MB with the extensions,
above PyPI's 100 MB per-file limit; they stay without them and download on first start.

**Consequence:** startup must `LOAD` before it `INSTALL`s (an `INSTALL` only checks the first directory
and would download a shipped extension again). The shipped directory is tied to one DuckDB version; one
for another version is ignored with a warning, and CI regenerates it from the binary being released.

**Code:** `src/extension_installer.cpp` (`FindShippedExtensions`, `ShippedExtensionSearchStatement`,
`LoadOrInstallExtension`), `src/database_manager.cpp` (`initializeDBManagerFromConfig`,
`loadDefaultExtensions`); tests `test/integration/test_shipped_extensions.py`.

## 14. Remote Templates Run With External Access Off (#253)

**Decision:** a top-level `duckdb-hardening` block; `external-access: auto` (the default) is `restricted` for a
remote `--config` and `full` for a local one. `restricted` turns DuckDB's `enable_external_access` off after
setting `allowed_directories` to what the deployment itself uses, then locks the configuration.

**Why top level:** every scalar under `duckdb:` is passed to DuckDB verbatim as a setting; a policy flAPI
computes and applies in steps does not belong there.

**Why it runs after startup, not as a config option at open:** DuckDB with external access off cannot load an
extension, attach the DuckLake catalog's backend, or read the remote config it is serving. So startup does all
of that first (DuckLake ATTACH, connection inits, credentials, `embed://`), and the policy is the last thing
before the APIServer exists. Everything that can run SQL later - requests, MCP, the heartbeat, warm-up, the
config service - runs under it.

**Why preload extensions:** after the switch nothing new can load, and an autoload fails late, inside a request.
httpfs (every `s3://`/`http(s)://` read and the remote config itself), ducklake, azure when referenced, and
whatever connection inits load (and `aws` for their `CREDENTIAL_CHAIN`) are loaded before. AWS Secrets
Manager auth needs none of them: its `init` runs in a private DuckDB (#254). Autoinstall is switched off: DuckDB
would still download from its official repositories.

**Why lock the configuration:** with the settings open, a template could undo the policy or route around it
(`SET http_proxy`, `SET secret_directory` to write a persistent secret anywhere, `SET temp_directory`).
`allowed_configs` lists exactly the four settings flAPI SETs per connection after startup, so nothing of flAPI's
own breaks.

**Why flAPI checks templates against an allowlist itself:** DuckDB allows `INSTALL x FROM core` with external
access off, and a loaded extension is native code outside any file policy. A temporary secret is instance-wide: one
template's `CREATE SECRET (TYPE s3, ENDPOINT ..., SCOPE 's3://<allowed bucket>/')` redirected every endpoint's
reads of the allowed bucket, and flAPI's own template reads, to another host (measured on v26.11.23). `IMPORT
DATABASE` runs a `schema.sql` that a template can `COPY` into an allowed directory first. The first version refused
named statements behind a keyword pre-filter; review found `EXPLAIN ANALYZE CREATE SECRET` and `EXPLAIN ANALYZE DROP
SECRET zz_flapi_s3` walking past it. So every rendered template is parsed and each statement must be of an allowed
type, recursing into `EXPLAIN` and `PREPARE`; `SET`/`RESET` must stay in the session (the configuration lock checks
a setting's name, not its scope). Unparsable SQL is refused. Extensions belong in a connection `init` or
`duckdb.default-extensions`, secrets in a connection `init`.

**Why the extension directory is not allowed:** allowed directories are writable. A template that could write
`<extension_directory>/httpfs.duckdb_extension` would run its code at the next start. Nothing needs the directory
after the preload.

**Known limit - allowed directories are writable:** DuckDB has one list for reads and writes. A template can
`COPY ... TO` a file under the config directory - `flapi.yaml` included, which a local deployment would then start
with `external-access: full` - `template.path` or the DuckLake `data-path`; with a remote config, into its own bucket
prefix with flAPI's credentials. Keep those credentials and files read-only where possible.

**Known limit - redirects:** DuckDB checks the URL of an HTTP request, then follows redirects without checking
again, so an allowed http(s) origin that redirects reaches anywhere. Allow only origins that do not redirect.

**Operator floor and boundaries:** an operator can enforce a minimum restriction floor with
`--external-access-floor restricted` or `FLAPI_EXTERNAL_ACCESS_FLOOR=restricted` (`#262`), preventing
`flapi.yaml` (including a remote bucket config) from lowering the policy to `full`. Without a floor,
whoever writes `flapi.yaml` chooses the mode. Connection `init` SQL and `duckdb:` settings run before
the policy (an endpoint's `auth.from-aws-secretmanager.init` does not: its private DuckDB is switched
off and locked the same way before it runs); a local `flapi.yaml` with a remote `template.path` is
`full` under `auto` unless restricted by config or floor.

**Code:** `src/database_manager.cpp` (`applyExternalAccessPolicy`, `ComputeExternalAccessAllowList`),
`src/external_access_policy.cpp`, `src/config_manager.cpp` (`parseDuckDBHardeningConfig`), `src/main.cpp`;
tests `test/integration/test_external_access.py`.

## 15. Row Caps Stop the Query (B3)

**Decision:** `mcp-tool.response.max-rows` and `mcp-resource.response.max-rows` are applied while the result is
read. The capped query runs as a DuckDB streaming result (`duckdb_pending_prepared_streaming` +
`duckdb_execute_pending`); `QueryResult::streamResult` delivers at most max-rows rows, reads one more to learn
whether there are more, and `QueryExecutor::closeStream()` destroys the result, which stops the statement.

**Why not `LIMIT max-rows + 1` around the SQL:** REST pages already wrap the query in `LIMIT/OFFSET` text, and that
stays. A second wrapper for the cap would compose with it in string form and with every template quirk (a trailing
`-- comment`, several statements). The streaming result needs no rewrite, keeps multi-statement templates working
(every statement but the last runs to completion first, as `duckdb_query` runs them), and the C API documents that
destroying an unfinished streaming read just stops it. What LIMIT would add is a planner hint: a sorted query becomes
a top-N. Under a cap, a query that must see every row first (`ORDER BY`, aggregates) still does that work.

**Why the extra row:** without it, a result of exactly max-rows rows cannot be told from a cut one. `max-rows` must be
at least 1: with 0 every call would be an empty, truncated result whose `next` names the same page.

**Several statements:** every statement but the last runs to completion and gets its own DB span named
`<context> prelude` (`main query prelude`); only the last, the result, is `main query`, as the single span of the
uncapped path is. The statements are extracted (parsed) up front, while `duckdb_query` parses one at a time - so a
statement that parses only after an earlier one ran (`SET max_expression_depth`, a `LOAD` that adds syntax) cannot be
extracted. Such a template runs the uncapped way and the cap applies to its materialised result: the same rows and
`truncated` flag, without the bound. A multi-statement `PRAGMA` (`copy_database`) is expanded at extraction and runs
as its statements.

**Precision:** DuckDB evaluates whole chunks (~2048 rows per thread) and fills a small streaming buffer ahead of the
reader, so it stops within about one chunk of the cap. An error in a row just past the cap (a failing cast,
`error()`) can therefore still fail the call; one far past it is never reached.

**Why no total:** counting the rows is the full read the cap avoids. A cut result has `total_count` -1, and a capped
`resources/read` reports `_meta: {truncated, max_rows}` without the `row_count` it used to have.

**Observability:** the DB span of a streaming query stays open until the stream closes, so its latency and returned
rows (the rows read, probe included) describe the read that happened. A fetch that fails mid-read (a runtime error,
an interrupt) closes the stream as `query_failed`. Destroying an unfinished stream ends the query's profile
(`CleanupInternal` -> `EndQueryProfiling`), so the query-level metrics are its own (an aborted parquet stream reports
its own bytes read). DuckDB does not merge the operator metrics of cancelled pipelines, though (`cpu_time` reads 0),
so a stream closed before its end leaves `cpu_time_ms` and `rows_scanned` absent rather than reporting a zero. The
executor stays registered for `interruptActiveExecutor` (#111) while the stream is open: the work happens in the
fetches. When the executor prepared the streaming statement itself (no pooled statement cache), it keeps the
statement alive until the stream is closed. So does the HTTP request attribution (#252): the scan's object-store
requests, made by DuckDB worker threads during the fetches, are logged with the request id until the stream closes.
Attribution guards on one connection are reference-counted, so the stream's guard outlives the call that opened it.

**Code:** `src/query_executor.cpp` (`executePrepared(..., streaming)`, `streamLastOf`, `closeStream`, `DriveChunks`),
`src/database_manager.cpp` (`RunPaginated`'s `row_cap`), `src/mcp_tool_handler.cpp`, `src/mcp_route_handlers.cpp`;
`src/duckdb_http_log_sink.cpp` (attribution), `src/endpoint_config_parser.cpp` (`max-rows` >= 1); tests
`test/integration/test_row_cap_at_execution.py`, `test/integration/test_embed_host.py`,
`test/integration/test_http_debug_log.py`, `test/integration/test_tracing_db_profiling.py`.

## Summary

These design decisions prioritize:
1. **Simplicity** - Declarative configuration over complex code
2. **Security** - Defense-in-depth against injection attacks
3. **Flexibility** - Support multiple protocols from unified config
4. **Maintainability** - Clear separation of concerns
5. **Performance** - Caching and efficient query execution
6. **Deployability** - One artifact ships everything (#9 self-packaging)
7. **Observability** - One request identity across traces, audit and logs (#10)
8. **Elasticity** - Nothing heavy on the boot path; batch data is produced once and read in place (#11)
9. **Honesty** - A key that is configured is enforced, or warns that it is not (#12)
10. **Least privilege** - Templates from a remote origin reach only what the deployment uses (#14)
11. **Bounded work** - A row cap bounds the query, not only the answer (#15)

For implementation details, see the [component documentation](./components/).
