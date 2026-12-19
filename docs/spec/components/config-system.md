# Configuration System

This document describes the configuration management architecture in flAPI.

## Overview

The configuration system is responsible for:
- Loading and parsing YAML configuration files
- Discovering endpoints in the `sqls/` directory
- Validating configuration against schema rules
- Providing runtime access to configuration values
- Serializing configurations for API responses

## Architecture

```mermaid
graph TB
    subgraph "ConfigManager Facade"
        CM[ConfigManager]
    end

    subgraph "Delegated Classes"
        CL[ConfigLoader]
        ER[EndpointRepository]
        CV[ConfigValidator]
        CS[ConfigSerializer]
        ECP[EndpointConfigParser]
    end

    subgraph "External"
        YAML[(YAML Files)]
        API[Config Service API]
    end

    YAML --> CL
    CL --> CM
    CM --> ER
    CM --> CV
    CM --> CS
    CM --> ECP
    CM --> API
```

## ConfigManager Facade

`ConfigManager` (src/config_manager.cpp) acts as the primary interface for all configuration operations. It delegates to specialized classes:

```cpp
class ConfigManager {
    // Delegated classes (Facade pattern)
    std::unique_ptr<ConfigLoader> config_loader;
    std::unique_ptr<EndpointRepository> endpoint_repository;
    std::unique_ptr<ConfigValidator> config_validator;
    std::unique_ptr<ConfigSerializer> config_serializer;

public:
    // Unified API
    void loadConfig();
    EndpointRef getEndpointForPath(const std::string& path) const;
    ValidationResult validateEndpointConfig(const EndpointConfig& config) const;
    crow::json::wvalue serializeEndpointConfig(const EndpointConfig& config) const;
};
```

### Copy-on-write endpoint table

Endpoint lookups do **not** return a raw pointer into a live `std::vector`. They
return an `EndpointRef`: a pinned `shared_ptr` to an immutable snapshot, plus a
pointer into it.

```cpp
// A reload clones, mutates and publishes a new snapshot. Readers holding the
// previous one keep seeing a consistent table until they release it.
std::shared_ptr<const std::vector<EndpointConfig>> endpoints_snapshot;
```

This fixed a real use-after-free: the vector was cleared and re-`push_back`-ed at
runtime by `refreshConfig` and the config-service routes, with no lock against
in-flight requests, while handlers held raw pointers into it.

> **`EndpointRef` is `[[nodiscard]]` and must be bound to a named variable.**
> Used as a temporary, the snapshot releases at the end of the full expression
> and the pointer dangles — reintroducing exactly the bug it exists to prevent.
>
> ```cpp
> const auto endpoint = cfg->getEndpointForPathAndMethod(path, method);  // good
> auto* p = cfg->getEndpointForPathAndMethod(path, method).get();        // dangles
> ```

It is also the precondition that makes `RequestContext`'s `string_view` fields
safe to hold for the life of a request. See
[observability.md](./observability.md).

> **A range-for over `*cm->getEndpoints()` owns nothing.** Under C++20 the
> `shared_ptr` temporary is destroyed before the loop body runs; a concurrent swap
> then frees the table being walked. Bind the snapshot to a variable first.
> `scripts/check_pinned_endpoint_tables.sh` (CI) refuses the pattern.

**Whole-set reload (endpoints & dashboards).** `ConfigManager::reloadEndpoints(check)` re-reads every
endpoint and dashboard file under `template.path` (and sibling `dashboards/`) into new tables aside, validates them whole
(parser, `validateEndpointConfig` with a missing template as an error, dashboard lint/plan contract,
`DuplicateEndpointProblemIn` across the new set, `mcp.path`, the caller's
`check`) and either returns every problem with its file, the served tables
untouched, or publishes both `endpoints_snapshot` and `dashboards_snapshot` atomically with compare-and-swap (CAS) against the snapshots the reload
started from (serialised by `reload_mutex`). If another writer published meanwhile, the reload is refused
(`Outcome::Conflict`; a bad set is `Outcome::Invalid`) instead of overwriting
that write - a retry then reverts it. Every parse uses its own copy of the
loader's `ExtendedYamlParser` (`endpointYamlParser()`): the parser keeps
per-parse `{{env.X}}` state, so a reload and a config-service reload or
validation must not share one. After a successful swap, the MCP list cache rebuilds from
`liveEndpointsSnapshot()` / `liveDashboardsSnapshot()` (never a thread's pin), connected plain-HTTP
SSE clients receive `notifications/*/list_changed`, and `AuthMiddleware::onEndpointsChanged()` syncs
AWS Secrets Manager configs and evicts removed entries. `flapi::Embedder::reloadEndpoints()` calls it.

**Pinning a thread's view.** `ConfigManager::EndpointTablePin` makes
`getEndpoints()`, `endpointsSnapshot()` and the `getEndpointFor*` lookups on one
ConfigManager answer from one snapshot on the current thread for the pin's
lifetime, so raw `const EndpointConfig*` taken under it stay valid. A write this
thread makes moves its pin to the new table (read your own writes); the table it
moved away from is retained until the outermost pin on the thread ends, so
pointers taken before the write stay valid. Pins are for
readers: writers and their pre-checks (`DuplicateEndpointProblem`,
`LogRouteOverlaps`) and caches shared across requests read
`liveEndpointsSnapshot()`, because a write lands on the live table.
`MCPRouteHandlers::handleMessage` pins for each message and the MCP Tasks path
pins the authorized table inside the task. When the host's `authorize_mcp_call`
reloads, `handleMessage` pins the table it authorized again, so the call runs on
the endpoint the host was shown. The learned `outputSchema` cache belongs to the
table the tool list was built from; a call on any other table does not fill it.


## Delegated Classes

### ConfigLoader (src/config_loader.cpp)

Responsible for loading YAML files from disk:

- Loads main `flapi.yaml` configuration
- Recursively scans `sqls/` directory for endpoint configs
- Resolves relative paths to absolute paths
- Handles environment variable substitution (`{{env.VAR_NAME}}`, checked against `template.environment-whitelist`)

**Key methods:**
```cpp
void loadConfig();
void loadEndpointConfigsRecursively(const std::filesystem::path& dir);
void loadEndpointConfig(const std::string& config_file);
```

### EndpointRepository (src/endpoint_repository.cpp)

Manages the collection of loaded endpoints:

- Stores endpoints in a vector
- Provides lookup by URL path, slug, or MCP name
- Handles endpoint add/remove/replace operations

**Key methods:**
```cpp
const EndpointConfig* getEndpointForPath(const std::string& path) const;
const EndpointConfig* getEndpointForPathAndMethod(const std::string& path, const std::string& method) const;
void addEndpoint(const EndpointConfig& endpoint);
bool removeEndpointByPath(const std::string& path);
```

**Request resolution (`ConfigManager::findEndpoint`).** Of the endpoints whose route
and method (canonical, upper-case) match the request, the most specific answers:
segment by segment from the left, a literal segment beats a `:param`
(`RouteTranslator::compareSpecificity`). It never depends on table order. Rate
limiting, auth and the request handler all call `getEndpointForPathAndMethod`, so they
always agree on the endpoint. At admission (load, reload-file, create, update)
`DuplicateEndpointProblem` refuses same-shape routes and overlapping routes
(`RouteTranslator::routesOverlap`) whose effective auth differs in any way (scheme,
roles or identity source; either direction) unless the more specific one sets
`allow-shadowing`; `LogRouteOverlaps` logs the allowed overlaps. `url-path` and `method`
are validated and canonicalised by every parser (`RouteTranslator::urlPathProblem`,
`ConfigManager::HttpMethodProblem` / `CanonicalHttpMethod`). Endpoint files load in
sorted path order; a reload keeps the endpoint's position.

### ConfigValidator (src/config_validator.cpp)

Validates configuration against rules:

- Required field validation
- Type validation
- Reference validation (connections, templates)
- Custom validator rules

**Key methods:**
```cpp
ValidationResult validateEndpointConfig(const EndpointConfig& config) const;
ValidationResult validateEndpointConfigFromYaml(const std::string& yaml_content) const;
```

**Validation Result:**
```cpp
struct ValidationResult {
    bool valid;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
};
```

### ConfigSerializer (src/config_serializer.cpp)

Handles serialization to/from different formats:

- JSON serialization for API responses
- YAML serialization for file export
- Supports both hyphen-case and camelCase styles

**Key methods:**
```cpp
crow::json::wvalue serializeEndpointConfig(const EndpointConfig& config, EndpointJsonStyle style) const;
EndpointConfig deserializeEndpointConfig(const crow::json::rvalue& json) const;
std::string serializeEndpointConfigToYaml(const EndpointConfig& config) const;
```

### EndpointConfigParser (src/endpoint_config_parser.cpp)

Parses endpoint YAML into `EndpointConfig` structs:

- Parses request field definitions
- Parses validator configurations
- Parses cache, auth, and rate limit settings
- Handles MCP-specific fields

**Key methods:**
```cpp
void parseEndpointConfig(const std::filesystem::path& config_file);
void parseEndpointRequestFields(const YAML::Node& endpoint_config, EndpointConfig& endpoint);
void parseEndpointValidators(const YAML::Node& req, RequestFieldConfig& field);
```

## Configuration Loading Flow

```mermaid
sequenceDiagram
    participant Main
    participant CM as ConfigManager
    participant CL as ConfigLoader
    participant ECP as EndpointConfigParser
    participant ER as EndpointRepository

    Main->>CM: loadConfig()
    CM->>CL: loadConfig()
    CL->>CL: parseMainConfig()
    CL->>CL: parseConnections()
    CL->>CL: parseDuckDBConfig()
    CL->>CL: loadEndpointConfigsRecursively()

    loop For each YAML in sqls/
        CL->>ECP: parseEndpointConfig(file)
        ECP->>ECP: Parse YAML fields
        ECP->>ECP: parseEndpointRequestFields()
        ECP->>ECP: parseEndpointValidators()
        ECP->>ER: addEndpoint(config)
    end
```

## Key Configuration Structures

### Main Configuration (flapi.yaml)

```yaml
project-name: my-project
http-port: 8080                 # top-level; there is no `server:` block
http:
  trusted-proxies: []           # CIDR/IP allowlist for X-Forwarded-For / X-Forwarded-Proto
dashboards:
  ui-assets-dir: ./ui-assets    # optional MCP Apps bundle dir
  public-origin: ""             # optional explicit public origin for ui:// CSP & asset URLs
cli: {}                         # optional flapii client metadata (accepted without warning)
connections:
  my-data:
    properties:
      path: ./data/file.parquet
duckdb:
  db_path: ./cache.db
  threads: 4
template:
  path: ./sqls
  environment-whitelist:
    - DB_.*
    - API_KEY
log-level: info          # read from YAML; CLI > env > YAML > default
log-format: json
audit:
  enabled: true
  sink: file
  path: /var/log/flapi/audit.jsonl
  redact: [password, tax_id]
tracing:                 # see below - parsed once, at startup
  enabled: false
```

#### The `tracing:` block

Parsed by `ConfigManager::parseTracingConfig()` into `TracingConfig`
(`src/include/tracing_config.hpp`). Every key is **boot-only**: the provider,
capture policy and middleware snapshots are all taken once at startup, so a
reload does not affect them.

Optional fields are held as `std::optional` on purpose. A YAML *default* must not
be indistinguishable from an operator's explicit setting, or the exporter would
silently overwrite an injected `OTEL_EXPORTER_OTLP_ENDPOINT` and Kubernetes
auto-instrumentation would break.

The full key list, defaults and semantics live in
[../../OBSERVABILITY.md § 2](../../OBSERVABILITY.md#2-turning-tracing-on).

Per-endpoint, `mcp-tool.tracing.capture` overrides the global tier in either
direction — except that a global `off` always wins.

### Endpoint Configuration (sqls/*.yaml)

```yaml
url-path: /customers
method: GET
request:
  - field-name: id
    field-in: query
    required: false
    validators:
      - type: int
        min: 1
template-source: customers.sql
connection: [my-data]
cache:
  enabled: true
  table: customers_cache
  schedule: "1h"
auth:
  enabled: true
  type: basic
  roles: [admin, user]     # caller needs one of them, else 403
  users: [...]
```

**Global auth inheritance.** `ConfigManager::applyGlobalAuthDefault` copies the top-level `auth:` block
(when `enabled: true`) into every REST endpoint that has no `auth:` block of its own (including YAML
`auth: null`) and marks it `auth.inherited`. It runs wherever an endpoint is parsed: initial load,
reload, and config-service creates/updates. An endpoint's own block replaces the global one;
`auth: {enabled: false}` opts out, while patching `auth: null` through Config Service clears the
endpoint's own auth block so it reverts to inheriting global auth.

**Load-time warnings for inert keys.** Keys that are parsed but read by nothing warn instead of being
silently accepted: `field-type` on a request field, `server-name`, `connections.<n>.log-queries`,
`log-parameters` and `allow`, unknown top-level keys, and a `storage:` block when `template.path` is
local (it only configures caching of remote templates). Validators accept `pattern` for `regex` and
`values` for `allowedValues`; the canonical key wins when both are set. `auth.type: jwt` is normalised
to `bearer`, `log-level: warn` to `warning`; an unknown `log-level` stops startup.

### EndpointConfig Struct

```cpp
struct EndpointConfig {
    std::string urlPath;
    std::string method;
    std::vector<RequestFieldConfig> request_fields;
    std::string templateSource;
    std::vector<std::string> connection;
    CacheConfig cache;
    AuthConfig auth;
    RateLimitConfig rate_limit;
    OperationConfig operation;

    // MCP-specific (optional)
    std::optional<MCPToolInfo> mcp_tool;
    std::optional<MCPResourceInfo> mcp_resource;
    std::optional<MCPPromptInfo> mcp_prompt;

    // Helper methods
    Type getType() const;
    std::string getName() const;
    std::string getSlug() const;
};
```

## Runtime Configuration Updates

The ConfigService API allows runtime configuration changes:

```
POST   /api/v1/_config/endpoints        - Create endpoint
PUT    /api/v1/_config/endpoints/:slug  - Update endpoint
DELETE /api/v1/_config/endpoints/:slug  - Delete endpoint
```

These operations go through the same loader as a YAML file on disk, so `mcp-tool`, validators,
`rate-limit` and the global-auth default all apply, and they **persist**:

1. **Create** parses the body with the real endpoint loader, writes `<template dir>/<name>.yaml` (the
   url-path segments joined with `_`, `endpoint_files::FileStemFor`), and
   answers `201 {"status":"created","endpoint","slug","url-path","file"}`. An existing endpoint is
   `409` (also when any YAML in the templates directory declares the same url-path and method), as is
   any write while serving a packed bundle; a body that does not parse is `400`. Loading two files that
   serve the same url-path and method is a startup error naming both (`DuplicateEndpointProblem`); a
   reload that would create such a pair fails with that reason.
2. **Update** accepts `Content-Type: application/json` (deep-merged onto the endpoint's YAML file via a
   text-preserving patcher that keeps comments, blank lines, and key order outside replaced values, falling
   back to full re-emission only for files with document markers or complex/quoted keys) or
   `Content-Type: application/yaml` (raw YAML write preserving comments and block formatting). Sending
   `auth: null` cleanly clears the endpoint's own `auth:` block so global auth inheritance resumes.
   Changing `url-path`, `method` or the name is `400` (delete and re-create instead); an endpoint built from
   `{{include}}` files is `409`. A partial JSON body (`{"template-source": "x.sql"}`) is a patch like any
   other: url-path comes from the target. A camelCase body is applied in memory only and the answer says
   `"persisted": false`; what it leaves out (url-path, template-source, method) is taken from the target.
3. **Delete** removes the endpoint, its YAML file, and its `.sql` template unless referenced by another
   loaded endpoint or by an unloaded YAML file under `template.path`.

Errors are JSON `{"error": "..."}`. A reload that fails to parse is `400` with a `reason`; `404` means
only that the endpoint is unknown. Every change rebuilds the MCP `tools/list`, `resources/list` and
`prompts/list` caches, pushes `notifications/*/list_changed` to connected plain-HTTP SSE subscribers,
and invokes `AuthMiddleware::onEndpointsChanged()` so AWS Secrets Manager auth entries stay in sync.

## Path Resolution

Paths are resolved relative to the base configuration directory:

```cpp
std::string makePathRelativeToBasePathIfNecessary(const std::string& value) const {
    std::filesystem::path path(value);
    if (path.is_relative()) {
        return (base_path / path).string();
    }
    return value;
}
```

## Environment Variable Substitution

Environment variables in configuration are substituted at load time:

```yaml
connections:
  db:
    properties:
      password: '{{env.DB_PASSWORD}}'  # Replaced with env value
```

Variables must be whitelisted, under `template:`. A variable that matches no pattern stops
startup with an error naming it (never a silent literal), and an empty or missing whitelist
allows none:
```yaml
template:
  environment-whitelist:
    - DB_.*
    - API_.*
```

## Source Files

| File | Purpose |
|------|---------|
| `src/config_manager.cpp` | Facade implementation |
| `src/config_loader.cpp` | YAML loading |
| `src/endpoint_config_parser.cpp` | Endpoint parsing |
| `src/endpoint_repository.cpp` | Endpoint storage |
| `src/config_validator.cpp` | Validation rules |
| `src/config_serializer.cpp` | Serialization |
| `src/include/config_manager.hpp` | Struct definitions, `EndpointRef`, snapshot |
| `src/tracing_config.cpp` | The boot-only `tracing:` block |

## Related Documentation

- [DESIGN_DECISIONS.md](../DESIGN_DECISIONS.md#2-facade-pattern-for-configmanager) - Why facade pattern
- [../../CONFIG_REFERENCE.md](../../CONFIG_REFERENCE.md) - Configuration options
- [DESIGN_DECISIONS.md](../DESIGN_DECISIONS.md#10e-copy-on-write-endpoint-table) - Why copy-on-write
- [observability.md](./observability.md) - What depends on the pinned snapshot

## Remote configuration and templates

`--config` and `template.path` may be `s3://`, `gs://`, `az://` or `http(s)://` URLs. Such paths are kept as
text (never joined to the config directory or `lexically_normal`ised) and read through
`DuckDBVFSProvider` (`src/vfs_adapter.cpp`). The provider keeps no DuckDB pointer: each call opens a connection
to `DatabaseManager`'s database when it is running, otherwise to a private in-memory bootstrap instance with
httpfs and the environment credentials, so the configuration can be read before the database it configures
exists. Endpoint YAMLs under a remote `template.path` are found by `ConfigManager::listRemoteEndpointFiles`:
a recursive glob for s3/gs/az, or `manifest.txt` for plain http(s) and as the fallback. See
[CONFIG_REFERENCE](../../CONFIG_REFERENCE.md#remote-template-paths).

The bootstrap instance runs before the config is parsed, so it cannot read `duckdb.extension_directory` from the
file it is fetching. It uses `FLAPI_EXTENSION_DIRECTORY` (or a bundle's embedded extensions) instead, and with
`FLAPI_EXTENSIONS_OFFLINE=1` (default for a bundle that carries extensions) it skips `INSTALL httpfs` and only
runs `LOAD httpfs`, logging a warning if it is missing. Air-gapped hosts that boot from a remote `--config`
must therefore pre-install httpfs into `FLAPI_EXTENSION_DIRECTORY`.
