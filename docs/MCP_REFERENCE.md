# flAPI - MCP Protocol Reference

**Protocol Versions:** 2026-07-28 (modern, stateless) and 2024-11-05 … 2025-11-25 (legacy) — flAPI is a **dual-era** server
**flAPI Version:** v26.12.20 (releases are numbered `vYY.MM.DD`)

This document provides a comprehensive reference for flAPI's MCP (Model Context Protocol) implementation, covering protocol details, configuration, and usage.

> **Dual-era at a glance.** flAPI serves the modern **MCP 2026-07-28** stateless
> path and the legacy `initialize` + session path from the same endpoint. A
> request is treated as *modern* when it carries
> `params._meta["io.modelcontextprotocol/protocolVersion"]`; otherwise it takes
> the legacy path, which is unchanged. See [§11](#11-mcp-2026-07-28-dual-era).

---

## Table of Contents

1. [Overview](#1-overview)
   - [What is MCP](#what-is-mcp)
   - [Architecture](#architecture)
   - [Protocol Versions](#protocol-versions)
2. [Getting Started](#2-getting-started)
   - [Enabling MCP](#enabling-mcp)
   - [First Connection](#first-connection)
   - [Health Check](#health-check)
3. [Protocol Reference](#3-protocol-reference)
   - [JSON-RPC Format](#31-json-rpc-format)
   - [Session Management](#32-session-management)
   - [Error Codes](#33-error-codes)
   - [Protocol Negotiation](#34-protocol-negotiation)
4. [MCP Methods](#4-mcp-methods)
   - [initialize](#41-initialize)
   - [ping](#42-ping)
   - [tools/list](#43-toolslist)
   - [tools/call](#44-toolscall)
   - [resources/list](#45-resourceslist)
   - [resources/read](#46-resourcesread)
   - [prompts/list](#47-promptslist)
   - [prompts/get](#48-promptsget)
   - [logging/setLevel](#49-loggingsetlevel)
   - [completion/complete](#410-completioncomplete)
5. [Tools](#5-tools)
   - [Tool Configuration](#51-tool-configuration)
   - [Input Schema](#52-input-schema)
   - [Execution Flow](#53-execution-flow)
   - [Write Operations](#54-write-operations)
6. [Resources](#6-resources)
   - [Resource Configuration](#61-resource-configuration)
   - [URI Format](#62-uri-format)
   - [Response Format](#63-response-format)
7. [Prompts](#7-prompts)
   - [Prompt Configuration](#71-prompt-configuration)
   - [Template Syntax](#72-template-syntax)
   - [Arguments](#73-arguments)
7A. [Dashboards (`dashboard:`, MCP Apps `ui://`, & View Tools)](#7a-dashboards-dashboard-mcp-apps-ui--view-tools)
8. [Authentication](#8-authentication)
   - [Basic Auth](#81-basic-auth)
   - [Bearer/JWT Auth](#82-bearerjwt-auth)
   - [OIDC Auth](#83-oidc-auth)
   - [Per-Method Auth](#84-per-method-auth)
9. [Content Types](#9-content-types)
   - [Text Content](#91-text-content)
   - [Image Content](#92-image-content)
   - [Audio Content](#93-audio-content)
   - [Resource Content](#94-resource-content)
   - [MIME Type Detection](#95-mime-type-detection)
10. [Testing & Examples](#10-testing--examples)
    - [cURL Examples](#101-curl-examples)
    - [Python Client](#102-python-client)
11. [MCP 2026-07-28 (dual-era)](#11-mcp-2026-07-28-dual-era)
- [Appendix A: Complete Configuration Example](#appendix-a-complete-configuration-example)
- [Appendix B: Error Reference](#appendix-b-error-reference)
- [Related Documentation](#related-documentation)

---

## 1. Overview

### What is MCP

MCP (Model Context Protocol) is a JSON-RPC 2.0 based protocol designed for AI model integration. It provides a standardized way for AI assistants and agents to interact with data sources, execute tools, and access resources.

flAPI implements MCP as a first-class protocol alongside REST, allowing the same YAML configurations to expose both REST endpoints and MCP tools/resources.

**Key Benefits:**

| Benefit | Description |
|---------|-------------|
| **Unified Configuration** | Same YAML defines both REST and MCP interfaces |
| **AI-Optimized** | Structured tool definitions with input schemas for LLM consumption |
| **Session-Based** | Persistent sessions with authentication context |
| **Type-Safe** | JSON Schema validation for tool inputs |

### Architecture

```
┌─────────────────────────────────────────────────────────────┐
│                     MCP Client                               │
│              (Claude, GPT, Custom Agent)                     │
└─────────────────────┬───────────────────────────────────────┘
                      │ JSON-RPC 2.0 / HTTP
                      ▼
┌─────────────────────────────────────────────────────────────┐
│                  flAPI Server                                │
├─────────────────────────────────────────────────────────────┤
│  POST /mcp/jsonrpc   ─────────►  MCPRouteHandlers           │
│                                        │                     │
│  ┌─────────────────────────────────────┴──────────────────┐ │
│  │                 MCP Session Manager                     │ │
│  │   - Session lifecycle                                   │ │
│  │   - Auth context tracking                               │ │
│  │   - Protocol version negotiation                        │ │
│  └─────────────────────────────────────────────────────────┘ │
│                            │                                 │
│  ┌─────────────────────────┼─────────────────────────────┐  │
│  │    Tools     │   Resources   │   Prompts              │  │
│  │    ─────     │   ─────────   │   ───────              │  │
│  │  mcp-tool:   │  mcp-resource:│  mcp-prompt:           │  │
│  │  configs     │  configs      │  configs               │  │
│  └──────────────┴───────────────┴────────────────────────┘  │
│                            │                                 │
│                     ┌──────┴──────┐                         │
│                     │   DuckDB    │                         │
│                     │   Engine    │                         │
│                     └─────────────┘                         │
└─────────────────────────────────────────────────────────────┘
```

### Protocol Versions

flAPI supports multiple MCP protocol versions for backward compatibility:

| Version | Release | Status | Notes |
|---------|---------|--------|-------|
| `2026-07-28` | Latest | Supported (modern era) | Stateless: `server/discover`, per-request metadata, no sessions; see [§ 11](#11-mcp-2026-07-28-dual-era) |
| `2025-11-25` | Q4 2025 | **Default for `initialize`** | Full feature support |
| `2025-06-18` | Q2 2025 | Supported | - |
| `2025-03-26` | Q1 2025 | Supported | - |
| `2024-11-05` | Q4 2024 | Supported | Initial MCP specification |

A legacy client negotiates the highest mutually supported version during `initialize`; a modern
client names `2026-07-28` per request and never calls `initialize`.

> **Implementation:** `src/mcp_server.cpp`, `src/mcp_route_handlers.cpp` | **Tests:** `test/cpp/mcp_server_test.cpp`, `test/integration/test_mcp_methods.py`

---

## 2. Getting Started

### Enabling MCP

MCP is enabled in `flapi.yaml` under the `mcp` section:

```yaml
# flapi.yaml
mcp:
  enabled: true                           # served on the HTTP port, with REST

  # Instructions for LLM clients (optional)
  instructions-file: ./mcp_instructions.md
  # Or inline:
  # instructions: |
  #   # flapi MCP Server
  #   Use tools for customer lookups.
```

| Property | Type | Default | Description |
|----------|------|---------|-------------|
| `enabled` | boolean | `true` | Enable/disable MCP server |
| `instructions-file` | string | - | Path to instructions markdown file |
| `instructions` | string | - | Inline instructions for LLM clients |

> MCP has no port or host of its own: it shares the HTTP server's port and host
> (`http-port`, `-p/--port`/`FLAPI_PORT`, `--host`/`FLAPI_HOST`). Over plain HTTP,
> `listChanged` is advertised as `true`: `tools/list`, `resources/list` and `prompts/list` are
> rebuilt on every endpoint or dashboard change (create, update, delete, reload; through REST,
> `Embedder::reloadEndpoints`, or the `flapi_*` tools), and connected SSE clients
> (`GET /mcp` / `GET /mcp/jsonrpc` with `Accept: text/event-stream`) receive
> `notifications/tools/list_changed` (or the resources/prompts equivalent). Under direct TLS
> (`enforce-https.enabled: true`), SSE streaming is disabled: `GET` returns `405` and
> `listChanged` is advertised as `false`.
> Pagination cursors issued before a change are rejected; start the listing
> again. The keys `mcp.port`, `mcp.host` and
> `mcp.allow-list-changed-notifications` are ignored (flAPI warns when any of
> them is set).

#### Configuration Tools Availability

The MCP server exposes two categories of tools:

1. **Declarative Tools** (Always available when MCP enabled)
   - Tools defined in YAML configuration files via `mcp-tool` sections
   - Endpoint-based tools from REST API definitions

2. **Configuration Management Tools** (Only when `--config-service` flag is used)
   - `flapi_*` tools for runtime management of endpoints, templates, caches
   - 20 tools in 5 categories: Discovery (5), Template (4), Endpoint (6), Cache (4), Metrics (1: `flapi_get_metrics`)
   - See [MCP Configuration Tools API Reference](./MCP_CONFIG_TOOLS_API.md)

> **Route shadowing:** `flapi_create_endpoint` never opts into `allow-shadowing`. It has no
> such argument, and one passed under any spelling is ignored, so creating an endpoint whose
> route overlaps one with different auth is always refused (`Overlapping routes with different
> auth`). Set `allow-shadowing: true` in the endpoint YAML or through the REST config API when
> the split is intended. See CONFIG_REFERENCE, *Route precedence*.

**To enable configuration tools:**
```bash
./flapi --config-service
# or with custom token
./flapi --config-service --config-service-token "your-token-of-16-plus-chars"
```

**Note:** Without the `--config-service` flag, only declarative tools are available in `tools/list` responses.

### First Connection

**MCP Endpoint:** `POST /mcp` (moved with `mcp.path`), and always `POST /mcp/jsonrpc` as well (the same endpoint; `GET` and `DELETE` behave the same on both)

To establish a session, send an `initialize` request:

```bash
curl -X POST http://localhost:8080/mcp/jsonrpc \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 1,
    "method": "initialize",
    "params": {
      "protocolVersion": "2025-11-25",
      "clientInfo": {
        "name": "my-client",
        "version": "1.0.0"
      }
    }
  }'
```

**Response:**

```json
{
  "jsonrpc": "2.0",
  "id": 1,
  "result": {
    "protocolVersion": "2025-11-25",
    "capabilities": {
      "tools": { "listChanged": true },          // false when enforce-https.enabled: true (GET SSE returns 405)
      "resources": { "subscribe": false, "listChanged": true },
      "prompts": { "listChanged": true },
      "logging": {}
    },
    "serverInfo": {
      "name": "flapi-mcp-server",
      "version": "26.10.31"
    },
    "instructions": "# flapi MCP Server\n..."
  }
}
```

`serverInfo.version` is the flAPI build version (what `flapi --version` prints); it used to be a fixed
`"0.3.0"`.

A legacy `initialize` response carries an `Mcp-Session-Id` header that a client may echo on later
requests. The session only keeps the legacy shim's bookkeeping: authentication and method authorization
are checked on every request whether the header is present or not, and the modern (2026-07-28) path is
stateless, never mints a session and ignores the header. Only `initialize` opens a session: any
other request without the header opens none and gets no header back.

### Health Check

Check MCP server status without JSON-RPC:

```bash
curl http://localhost:8080/mcp/health
```

**Response:**

```json
{
  "status": "healthy",
  "server": "flapi-mcp-server",
  "version": "26.11.25",
  "protocol_version": "2025-11-25",
  "mcp_available": true,
  "tools_available": true,
  "resources_available": true,
  "tools_count": 5,
  "resources_count": 2,
  "arrow_available": true,
  "arrow_active_streams": 0,
  "arrow_total_requests": 0
}
```

---

## 3. Protocol Reference

### 3.1 JSON-RPC Format

All MCP requests use JSON-RPC 2.0 over HTTP POST.

**Request Format:**

```json
{
  "jsonrpc": "2.0",
  "id": "<string|number>",
  "method": "<method_name>",
  "params": { ... }
}
```

| Field | Type | Required | Description |
|-------|------|----------|-------------|
| `jsonrpc` | string | Yes | Must be `"2.0"` |
| `id` | string/number | Yes | Request identifier (returned in response) |
| `method` | string | Yes | MCP method name |
| `params` | object | No | Method-specific parameters |

**Response Format (Success):**

```json
{
  "jsonrpc": "2.0",
  "id": "<matching_id>",
  "result": { ... }
}
```

**Response Format (Error):**

```json
{
  "jsonrpc": "2.0",
  "id": "<matching_id>",
  "error": {
    "code": -32600,
    "message": "Invalid Request"
  }
}
```

### 3.2 Session Management

MCP uses HTTP headers for session tracking:

| Header | Direction | Description |
|--------|-----------|-------------|
| `Mcp-Session-Id` | Response → Request | Session identifier |
| `Content-Type` | Both | Must be `application/json` |
| `Authorization` | Request | Authentication credentials (if required) |

**Session Lifecycle:**

1. **Creation**: a legacy `initialize` opens a session; no other method does
2. **Maintenance**: Session ID returned in `Mcp-Session-Id` header
3. **Usage**: Include session ID header in all subsequent requests
4. **Cleanup**: Send `DELETE /mcp/jsonrpc` with session ID to close
5. **Timeout**: a timer removes sessions idle for `mcp.sessions.idle-timeout-s` (default 1800 s)
6. **Cap**: at most `mcp.sessions.max-count` (default 1000); one more drops the least recently active.
   `GET /health` reports the count as `mcp.sessions`

**Close Session:**

```bash
curl -X DELETE http://localhost:8080/mcp \
  -H "Mcp-Session-Id: <session_id>"
```

When `mcp.auth.enabled: true`, `DELETE /mcp` (and `/mcp/jsonrpc`) requires valid authentication (`401` if unauthenticated) and enforces session ownership (`403` if the session belongs to another principal; `404` if the session does not exist).

**SSE Notification Stream (`GET /mcp` and `GET /mcp/jsonrpc`):**

Over plain HTTP, clients can open a Server-Sent Events stream to receive `notifications/tools/list_changed`, `notifications/resources/list_changed`, and `notifications/prompts/list_changed`:

- **`Accept` negotiation (RFC 9110):** The request must explicitly accept the exact media type `text/event-stream` with a positive quality value (`q > 0`). Missing `Accept`, wildcards such as `*/*`, non-exact types (`text/event-stream-extra`), or `text/event-stream;q=0` (including `q=0.0` / `q=0.000`) are rejected with `405 Method Not Allowed`.
- **TLS:** Under direct TLS (`enforce-https.enabled: true`), `GET` immediately returns `405` before auth or session side effects and `initialize` advertises `listChanged: false`.
- **Auth & session binding:** When `mcp.auth.enabled: true`, `GET` enforces MCP authentication (`401` on missing/invalid credentials). If `Mcp-Session-Id` is sent, flAPI verifies that the session exists (`404` otherwise) and belongs to the authenticated caller (`403` on ownership mismatch). Evicting or expiring a session closes its attached SSE stream cleanly, and `SIGTERM` drains open streams.

> **Implementation:** `src/mcp_session_manager.cpp` | **Tests:** `test/integration/test_mcp_sessions.py`, `test/integration/test_pre_auth_hardening.py`, `test/cpp/mcp_session_manager_test.cpp`

### 3.3 Error Codes

flAPI uses standard JSON-RPC error codes plus MCP-specific codes:

| Code | Name | Description |
|------|------|-------------|
| `-32700` | Parse Error | Invalid JSON |
| `-32600` | Invalid Request | Not a valid JSON-RPC request |
| `-32601` | Method Not Found | Unknown method name |
| `-32602` | Invalid Params | Invalid method parameters |
| `-32603` | Internal Error | Internal server error |
| `-32001` | Authentication Required | Method requires authentication |
| `-32000` | Session Error | Session-related errors |

### 3.4 Protocol Negotiation

During `initialize`, client and server negotiate the protocol version:

```
Client sends:    "protocolVersion": "2025-11-25"
Server supports: ["2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"]
Negotiated:      "2025-11-25" (highest mutually supported)
```

If the client requests an unknown version, the server uses its latest supported version and logs a warning.

---

## 4. MCP Methods

### 4.1 initialize

Establishes a new MCP session and negotiates capabilities.

**Request:**

```json
{
  "jsonrpc": "2.0",
  "id": 1,
  "method": "initialize",
  "params": {
    "protocolVersion": "2025-11-25",
    "clientInfo": {
      "name": "my-client",
      "version": "1.0.0"
    },
    "capabilities": {
      "sampling": {},
      "roots": {}
    }
  }
}
```

| Parameter | Type | Required | Description |
|-----------|------|----------|-------------|
| `protocolVersion` | string | Yes | Desired protocol version |
| `clientInfo.name` | string | No | Client name |
| `clientInfo.version` | string | No | Client version |
| `capabilities` | object | No | Client capabilities |

**Response:**

```json
{
  "jsonrpc": "2.0",
  "id": 1,
  "result": {
    "protocolVersion": "2025-11-25",
    "capabilities": {
      "tools": { "listChanged": true },          // false when enforce-https.enabled: true (GET SSE returns 405)
      "resources": { "subscribe": false, "listChanged": true },
      "prompts": { "listChanged": true },
      "logging": {}
    },
    "serverInfo": {
      "name": "flapi-mcp-server",
      "version": "26.10.31"
    },
    "instructions": "..."
  }
}
```

| Field | Type | Description |
|-------|------|-------------|
| `protocolVersion` | string | Negotiated protocol version |
| `capabilities.tools` | object | Tool capabilities |
| `capabilities.resources` | object | Resource capabilities |
| `capabilities.prompts` | object | Prompt capabilities |
| `capabilities.logging` | object | Logging capabilities |
| `serverInfo` | object | Server identification |
| `instructions` | string | Usage instructions for LLM clients |

> **Implementation:** `src/mcp_route_handlers.cpp` | **Tests:** `test/cpp/mcp_server_test.cpp`, `test/integration/test_mcp_methods.py`

---

### 4.2 ping

Health check for active sessions.

**Request:**

```json
{
  "jsonrpc": "2.0",
  "id": 2,
  "method": "ping",
  "params": {}
}
```

**Response:**

```json
{
  "jsonrpc": "2.0",
  "id": 2,
  "result": {}
}
```

Returns an empty object on success.

> **Implementation:** `src/mcp_route_handlers.cpp` | **Tests:** *None*

---

### 4.3 tools/list

Lists all available MCP tools.

**Request:**

```json
{
  "jsonrpc": "2.0",
  "id": 3,
  "method": "tools/list",
  "params": {}
}
```

**Response:**

```json
{
  "jsonrpc": "2.0",
  "id": 3,
  "result": {
    "tools": [
      {
        "name": "customer_lookup",
        "description": "Retrieve customer information by ID",
        "inputSchema": {
          "type": "object",
          "properties": {
            "id": {
              "type": "string",
              "description": "Customer ID"
            }
          },
          "required": ["id"]
        }
      }
    ]
  }
}
```

| Field | Type | Description |
|-------|------|-------------|
| `tools[].name` | string | Unique tool identifier |
| `tools[].description` | string | Human-readable description |
| `tools[].inputSchema` | object | JSON Schema for tool inputs |

> **Implementation:** `src/mcp_route_handlers.cpp` | **Tests:** `test/integration/test_mcp_methods.py`, `test/integration/test_mcp_integration.py`

---

### 4.4 tools/call

Executes an MCP tool with provided arguments.

**Request:**

```json
{
  "jsonrpc": "2.0",
  "id": 4,
  "method": "tools/call",
  "params": {
    "name": "customer_lookup",
    "arguments": {
      "id": "12345"
    }
  }
}
```

| Parameter | Type | Required | Description |
|-----------|------|----------|-------------|
| `name` | string | Yes | Tool name to execute |
| `arguments` | object | No | Tool input arguments |
| `arguments._dryRun` | boolean | No | Reserved flag. When `true`, flAPI renders the SQL (with `?` placeholders for typed params), validates inputs, and returns the rendered SQL, its `bindings` and the `parameters` as a JSON payload **without** executing the query (no `EXPLAIN`, no plan). Use for shadow-mode auditing and pre-production batch validation. See [§ 4.4.1 Dry-run mode](#441-dry-run-mode) |

**Response:**

```json
{
  "jsonrpc": "2.0",
  "id": 4,
  "result": {
    "content": [
      {
        "type": "text",
        "text": "[{\"id\":12345,\"name\":\"John Doe\",\"email\":\"john@example.com\"}]"
      }
    ]
  }
}
```

Tool results are returned as content blocks (see [Content Types](#9-content-types)).

**Authorization:** when `mcp.auth.enabled: true`, every tool MUST declare `mcp-tool.allowed-roles` in its YAML. Calls from a principal whose roles don't intersect the allowed list return HTTP 403 with:

```json
{"jsonrpc":"2.0","id":4,"error":{"code":-32000,"message":"Permission denied: Tool 'X' requires one of [analyst]; caller has [reader]."}}
```

Tools without `allowed-roles` are denied — this is the secure-by-default stance.

**Per-tool rate limit:** with an `mcp-tool.rate-limit` block (enabled unless `enabled: false`), a call over the budget gets a tool result with `isError: true` and `retry_after_seconds`, not a JSON-RPC error, so an agent can wait and retry. Rate limits are keyed on the authenticated principal (with an anonymous fallback bucket per tool).

**Response shaping:** the tool's `mcp-tool.response` block (see [CONFIG_REFERENCE § 2.6](./CONFIG_REFERENCE.md#26-mcp-configuration)) applies redaction, row-count caps, or summary-only sampling to the result before it enters the content block.

**`max-rows` stops the query.** The cap is applied while the result is read, not to a finished
result: flAPI takes `max-rows` + 1 rows from a streaming result (the extra row says whether rows
were cut) and closes it, which stops DuckDB. DuckDB works in chunks of about 2048 rows per thread,
so it stops within about one chunk of the cap, not at the exact row: an error in a row just past the
cap (a failing cast, `error()`) can still fail the call. A tool over a 10M-row source answers in
milliseconds with bounded memory. A capped tool's result says whether it was cut:

```json
{
  "content": [{"type": "text", "text": "[...100 rows...]",
               "_meta": {"truncated": true, "max_rows": 100}}],
  "structuredContent": {"rows": [...], "row_count": 100, "truncated": true}
}
```

`structuredContent.truncated` is present on every result of a tool with `max-rows` (`false` when the
rows fit; exactly `max-rows` rows is not truncated); `_meta` is on the text block only when rows were
cut, the same `_meta` a capped `resources/read` carries. A tool without `max-rows` has neither. With
`limit`/`offset` arguments the page is read the same way, and `truncated` is `true` only when
`max-rows` (not the page size) cut it. `sample: true` reads the whole result, uncapped, to count it; `structuredContent` carries `rows: []` with sibling `sampled: true`, `row_count`, and `columns`.

#### 4.4.1 Dry-run mode

Set `arguments._dryRun: true` to run the validate → render → plan pipeline without executing the query. Useful for:

- Pre-production audit: have every tool definition exercised by a smoke-test harness before promoting the endpoint.
- Operator debugging: see exactly what SQL would have been built for a given parameter set.

**Request:**
```json
{
  "jsonrpc":"2.0","id":4,"method":"tools/call",
  "params":{"name":"customer_lookup","arguments":{"id":42,"_dryRun":true}}
}
```

**Response payload** (inside `result.content[0].text`, JSON-encoded):
```json
{
  "dry_run": true,
  "tool_name": "customer_lookup",
  "rendered_sql": "SELECT ? AS customer_id, 'fake' AS name",
  "bindings": [{"position": 1, "name": "id", "type": "integer", "value": 42}],
  "parameters": {"id": 42}
}
```

`rendered_sql` is the statement the tool would RUN: a `{{ params.x }}` whose field has a typed
validator is a `?` and its value is listed in `bindings` (`value: null` when absent). `parameters` is
typed by the field's validators (an `int` field is `42`, not `"42"`). `structuredContent` holds the same
preview fields (`dry_run`, `tool_name`, `rendered_sql`, `bindings`, `parameters`) without `rows` or
`row_count`; a dry run never teaches the tool's `outputSchema`.

The dry-run path does NOT skip validators, role checks, or rate limits — it skips only the SQL execution step. A caller that lacks the role to invoke the tool gets the same `Permission denied` from a dry-run as from a real call.

> **Implementation:** `src/mcp_route_handlers.cpp`, `src/mcp_authorization_policy.cpp`, `src/mcp_dry_run.cpp`, `src/mcp_response_shaper.cpp`, `src/mcp_tool_rate_limiter.cpp` | **Tests:** `test/integration/test_mcp_methods.py`, `test_mcp_rbac.py`, `test_mcp_dry_run.py`, `test_mcp_response_shaping.py`, `test_mcp_per_tool_rate_limit.py`

---

### 4.5 resources/list

Lists all available MCP resources.

**Request:**

```json
{
  "jsonrpc": "2.0",
  "id": 5,
  "method": "resources/list",
  "params": {}
}
```

**Response:**

```json
{
  "jsonrpc": "2.0",
  "id": 5,
  "result": {
    "resources": [
      {
        "name": "customer_schema",
        "description": "Customer database schema definition",
        "mimeType": "application/json",
        "uri": "flapi://customer_schema"
      }
    ]
  }
}
```

| Field | Type | Description |
|-------|------|-------------|
| `resources[].name` | string | Resource identifier |
| `resources[].description` | string | Human-readable description |
| `resources[].mimeType` | string | Content MIME type |
| `resources[].uri` | string | Resource URI |

A resource with a `uri-template` has no concrete URI to read, so it is listed only by
`resources/templates/list`, not here.

> **Implementation:** `src/mcp_route_handlers.cpp` | **Tests:** `test/integration/test_mcp_integration.py`, `test/integration/test_cluster_e2_config_mcp.py`

---

### 4.6 resources/read

Reads the content of an MCP resource.

**Request:**

```json
{
  "jsonrpc": "2.0",
  "id": 6,
  "method": "resources/read",
  "params": {
    "uri": "flapi://customer_schema"
  }
}
```

| Parameter | Type | Required | Description |
|-----------|------|----------|-------------|
| `uri` | string | Yes | Resource URI to read |

**Response:**

```json
{
  "jsonrpc": "2.0",
  "id": 6,
  "result": {
    "contents": [
      {
        "uri": "flapi://customer_schema",
        "mimeType": "application/json",
        "text": "{\"fields\":[{\"name\":\"id\",\"type\":\"INTEGER\"}]}"
      }
    ]
  }
}
```

**Parameters are validated as on `tools/call`.** The values a `uri-template` binds
(`flapi://customers/{id}`) get the field's `default:`, then its validators (regex, enum, int, ...) and
the unknown-parameter check, before the template renders. A value that fails answers `-32602 "Invalid
parameters for resource '<name>': <field>: <reason>"`. Before, the bound values reached the template
unvalidated - a `{{{ params.id }}}` was open to injection on this surface only. Declare every
`{var}` as a `request:` field.

**The result is shaped.** `mcp-resource.response` takes `max-rows` and `redact-columns` like
`mcp-tool.response`; without it the same file's `mcp-tool.response` applies, and `max-rows` defaults
to **1000**. The cap applies while the result is read: the query stops within about one chunk
(~2048 rows) of the cap. A capped read says so on the content item: `"_meta": {"truncated": true, "max_rows": 1000}`.
There is no `row_count` total any more: counting the rows would be the full read the cap avoids. An
empty result is `"text": "[]"` (it was a `-32603` internal error).

> **Implementation:** `src/mcp_route_handlers.cpp`, `src/mcp_content_types.cpp` | **Tests:** `test/integration/test_mcp_integration.py`, `test/integration/test_cluster_e2_config_mcp.py`

---

### 4.7 prompts/list

Lists all available MCP prompts.

**Request:**

```json
{
  "jsonrpc": "2.0",
  "id": 7,
  "method": "prompts/list",
  "params": {}
}
```

**Response:**

```json
{
  "jsonrpc": "2.0",
  "id": 7,
  "result": {
    "prompts": [
      {
        "name": "analyze_customer",
        "description": "Generate customer analysis prompt",
        "arguments": [
          {
            "name": "customer_id",
            "type": "string",
            "description": "Parameter customer_id"
          }
        ]
      }
    ]
  }
}
```

> **Implementation:** `src/mcp_route_handlers.cpp` | **Tests:** *None*

---

### 4.8 prompts/get

Retrieves a prompt with template arguments substituted.

**Request:**

```json
{
  "jsonrpc": "2.0",
  "id": 8,
  "method": "prompts/get",
  "params": {
    "name": "analyze_customer",
    "arguments": {
      "customer_id": "12345"
    }
  }
}
```

| Parameter | Type | Required | Description |
|-----------|------|----------|-------------|
| `name` | string | Yes | Prompt name |
| `arguments` | object | No | Template arguments |

**Response:**

```json
{
  "jsonrpc": "2.0",
  "id": 8,
  "result": {
    "description": "Generate customer analysis prompt",
    "messages": [
      {
        "role": "user",
        "content": {
          "type": "text",
          "text": "Analyze customer 12345 and provide insights."
        }
      }
    ]
  }
}
```

> **Implementation:** `src/mcp_route_handlers.cpp` | **Tests:** *None*

---

### 4.9 logging/setLevel

Sets the server log level for the current session.

**Request:**

```json
{
  "jsonrpc": "2.0",
  "id": 9,
  "method": "logging/setLevel",
  "params": {
    "level": "debug"
  }
}
```

| Parameter | Type | Required | Description |
|-----------|------|----------|-------------|
| `level` | string | Yes | Log level to set |

**Valid Log Levels:**

| MCP Level | Maps To | Description |
|-----------|---------|-------------|
| `debug` | DEBUG | Detailed debugging information |
| `info` | INFO | General operational information |
| `notice` | INFO | Normal but significant events |
| `warning` | WARNING | Warning conditions |
| `error` | ERROR | Error conditions |
| `critical` | ERROR | Critical conditions |
| `alert` | ERROR | Action must be taken immediately |
| `emergency` | ERROR | System is unusable |

**Response:**

```json
{
  "jsonrpc": "2.0",
  "id": 9,
  "result": {}
}
```

> **Implementation:** `src/mcp_route_handlers.cpp` | **Tests:** `test/integration/test_mcp_methods.py`

---

### 4.10 completion/complete

Provides argument completion suggestions for tools and prompts.

**Request:**

```json
{
  "jsonrpc": "2.0",
  "id": 10,
  "method": "completion/complete",
  "params": {
    "ref": "customer_lookup",
    "argument": "status",
    "value": "act"
  }
}
```

| Parameter | Type | Required | Description |
|-----------|------|----------|-------------|
| `ref` | string | Yes | Tool or prompt name |
| `argument` | string | Yes | Argument name to complete |
| `value` | string | No | Partial value prefix for filtering |

**Response:**

```json
{
  "jsonrpc": "2.0",
  "id": 10,
  "result": {
    "completion": {
      "values": ["active", "inactive"],
      "total": 2,
      "hasMore": false
    }
  }
}
```

Completions are generated from `enum` validators defined on the argument; `values` returns up to 50 prefix-matching entries, `total` counts all prefix-matching entries, and `hasMore` is `true` when more than 50 match.

> **Implementation:** `src/mcp_route_handlers.cpp` | **Tests:** `test/integration/test_mcp_methods.py`

---

## 5. Tools

### 5.1 Tool Configuration

MCP tools are defined in endpoint YAML files using the `mcp-tool` section:

```yaml
# sqls/customer-lookup.yaml

mcp-tool:
  name: customer_lookup
  description: Retrieve customer information by ID, segment, or other criteria
  result-mime-type: application/json

request:
  - field-name: id
    field-in: query
    description: Customer ID
    required: false
    validators:
      - type: int
        min: 1
        preventSqlInjection: true

  - field-name: status
    field-in: query
    description: Customer status filter
    required: false
    validators:
      - type: enum
        allowedValues: ["active", "inactive", "pending"]

template-source: customer-lookup.sql
connection:
  - customer-database
```

**MCP Tool Properties:**

| Property | Type | Required | Description |
|----------|------|----------|-------------|
| `name` | string | Yes | Unique tool identifier |
| `description` | string | Yes | Human-readable description for LLM |
| `result-mime-type` | string | No | Expected result MIME type (default: `application/json`) |

### 5.2 Input Schema

The `inputSchema` for tools is automatically generated from `request` fields:

| Request Field | JSON Schema Property |
|--------------|---------------------|
| `field-name` | Property name |
| `description` | Property `description` |
| `required: true` | Added to `required` array |
| `validators[].type` | Informs `type` (`int` → `integer`, `boolean`, ...; string by default) and bounds (`min` → `minimum`) |
| `default` | Property `default`, typed like the property (`"10"` on an `int` field becomes `10`) |

**Example Conversion:**

```yaml
# YAML Request Definition (do not declare `limit` or `offset` on paginated GET endpoints;
# those query parameters are reserved for flAPI's pagination wrapper)
request:
  - field-name: customer_id
    description: Customer identifier
    required: true
    validators:
      - type: int
        min: 1
  - field-name: days
    description: Lookback window in days
    default: "30"
    validators:
      - type: int
        min: 1
```

```json
// Generated Input Schema
{
  "type": "object",
  "properties": {
    "customer_id": {
      "type": "integer",
      "minimum": 1,
      "description": "Customer identifier"
    },
    "days": {
      "type": "integer",
      "minimum": 1,
      "default": 30,
      "description": "Lookback window in days"
    }
  },
  "required": ["customer_id"]
}
```

### 5.3 Execution Flow

When a tool is called:

```
tools/call Request
      │
      ▼
┌─────────────────┐
│ Extract name &  │
│ arguments       │
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│ Find endpoint   │
│ configuration   │
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│ Validate inputs │
│ against schema  │
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│ Render SQL      │
│ template        │
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│ Execute on      │
│ DuckDB          │
└────────┬────────┘
         │
         ▼
┌─────────────────┐
│ Format as       │
│ ContentResponse │
└────────┴────────┘
```

### 5.4 Write Operations

MCP tools support write operations (INSERT, UPDATE, DELETE) using the same configuration as REST endpoints:

```yaml
mcp-tool:
  name: create_customer
  description: Create a new customer record

request:
  - field-name: name
    field-in: body
    required: true
    validators:
      - type: string
        min-length: 1
        max-length: 100

  - field-name: email
    field-in: body
    required: true
    validators:
      - type: email

template-source: create-customer.sql
connection:
  - customer-database
```

```sql
-- create-customer.sql
INSERT INTO customers (name, email)
VALUES ('{{{ params.name }}}', '{{{ params.email }}}')
RETURNING id, name, email
```

If the tool's endpoint has a cache with `invalidate-on-write: true`, the cache is refreshed before the
tool result is returned; with `refresh-on-write: true` it is refreshed in the background after it
(coalesced per endpoint). With both, only the synchronous refresh runs. These are the same rules as
for REST writes.

> **Implementation:** `src/mcp_route_handlers.cpp`, `src/endpoint_config_parser.cpp` | **Tests:** `test/cpp/mcp_tool_handler_test.cpp`, `test/integration/test_mcp_methods.py`

---

## 6. Resources

### 6.1 Resource Configuration

MCP resources provide static or semi-static data to AI clients:

```yaml
# sqls/customer-schema.yaml

mcp-resource:
  name: customer_schema
  description: Customer database schema definition and field descriptions
  mime-type: application/json

template-source: customer-schema.sql
connection:
  - customer-database

# Optional rate limiting
rate-limit:
  enabled: true
  max: 10
  interval: 60
```

**MCP Resource Properties:**

| Property | Type | Required | Description |
|----------|------|----------|-------------|
| `name` | string | Yes | Unique resource identifier |
| `description` | string | Yes | Human-readable description |
| `mime-type` | string | Yes | Content MIME type |

### 6.2 URI Format

Resources are identified by URIs following this scheme:

```
flapi://<resource_name>
```

**Examples:**

| Resource Name | URI |
|--------------|-----|
| `customer_schema` | `flapi://customer_schema` |
| `product_catalog` | `flapi://product_catalog` |
| `system_config` | `flapi://system_config` |

### 6.3 Response Format

Resource content is returned in the `contents` array:

```json
{
  "contents": [
    {
      "uri": "flapi://customer_schema",
      "mimeType": "application/json",
      "text": "{\"fields\":[...]}"
    }
  ]
}
```

| Field | Type | Description |
|-------|------|-------------|
| `uri` | string | Resource URI |
| `mimeType` | string | Content MIME type |
| `text` | string | Resource content (text-based) |
| `blob` | string | Base64-encoded binary content |

> **Implementation:** `src/mcp_route_handlers.cpp` | **Tests:** `test/integration/test_mcp_integration.py`

---

## 7. Prompts

### 7.1 Prompt Configuration

MCP prompts provide pre-defined prompt templates for AI interactions:

```yaml
# sqls/analyze-customer.yaml

mcp-prompt:
  name: analyze_customer
  description: Generate customer analysis prompt
  template: |
    Analyze customer {{customer_id}} and provide insights on:
    - Purchase history
    - Engagement patterns
    - Churn risk assessment

    Format the response as a structured report.
  arguments:
    - customer_id
```

**MCP Prompt Properties:**

| Property | Type | Required | Description |
|----------|------|----------|-------------|
| `name` | string | Yes | Unique prompt identifier |
| `description` | string | Yes | Human-readable description |
| `template` | string | Yes | Prompt template with placeholders |
| `arguments` | array | No | List of argument names |

### 7.2 Template Syntax

Prompts use Mustache-style placeholders:

```
{{argument_name}}
```

**Example Template:**

```yaml
template: |
  Generate a sales report for {{region}} covering {{time_period}}.

  Include:
  - Total revenue
  - Top 5 products
  - Customer acquisition trends

  {{#include_projections}}
  Also include Q4 projections based on current trends.
  {{/include_projections}}
```

### 7.3 Arguments

Arguments are passed in the `prompts/get` request and substituted into the template:

```json
{
  "method": "prompts/get",
  "params": {
    "name": "sales_report",
    "arguments": {
      "region": "North America",
      "time_period": "Q3 2024",
      "include_projections": true
    }
  }
}
```

> **Implementation:** `src/mcp_route_handlers.cpp` | **Tests:** *None*

---

## 7A. Dashboards (`dashboard:`, MCP Apps `ui://`, & View Tools)

Dashboard YAML files discovered under `template.path` or `<base_path>/dashboards/` are planned and linted at startup, `--validate-config`, and reload via the DuckDB dashboard planner contract ([dashboards-contract.md](./spec/components/dashboards-contract.md) · [guides/mcp-apps.md](./guides/mcp-apps.md)).

- **Deny-by-default Dashboard RBAC:** When `mcp.auth.enabled: true`, every dashboard MUST declare `dashboard.allowed-roles` (or `["*"]` to admit any authenticated user); a dashboard without `allowed-roles` fails closed (`Permission denied`) on tool calls and resource reads. Both `tools/list` (dashboard tool descriptions) and `resources/list` (`flapi://dashboards/<id>` and `ui://flapi/dashboards/<id>`) filter dashboards to only those the authenticated caller's roles permit.
- **Describing resources (`flapi://dashboards/<id>`)**: Listed in `resources/list` and served via `resources/read` (`application/json`) containing `{id, tabs, panels (name, title, subtitle, roles), vars, view_schema, model_context_schema}` without SQL or row data. Respects `dashboard.allowed-roles`.
- **Interactive MCP App resources (`ui://flapi/dashboards/<id>`)**: Advertised in `resources/list` (`mimeType: "text/html;profile=mcp-app"`) when the client negotiates `capabilities.extensions["io.modelcontextprotocol/ui"]` (with `mimeTypes` containing `"text/html;profile=mcp-app"`). `resources/read` enforces RBAC, returns the HTML shell booting from `<origin>/ui-assets/<version>/...` (configured via `dashboards.ui-assets-dir` or `<base_path>/ui-assets/`, using `dashboards.public-origin` when set or deriving `<origin>` from validated `Host`/scheme honoring `http.trusted-proxies`), enforces `manifest.json` version match at startup/`--validate-config`, returns strict self-origin `_meta.ui.csp` and hardened `postMessage` bridge origin checks, and falls back automatically to `render_dashboard_view` + plain HTML controls/tables when `WebAssembly.compile` is blocked.
- **`dashboard_panel` tool**: Listed in `tools/list` whenever at least one dashboard is loaded. Accepts `{dashboard, panel, view?: {tab?, vars?, selection?}, page?: {limit?, offset?}}` and returns `structuredContent = {columns, rows, roles, title, subtitle, row_count, truncated}` preserving exact SQL column order.
- **`open_dashboard` & `set_dashboard_view` tools**: Stateless view validation/normalization tools enforcing `dashboard.allowed-roles` and returning normalized `structuredContent` (`{dashboard, view, title?, tabs?}`) plus `_meta.ui.resourceUri` when the session negotiated MCP Apps.
- **`render_dashboard_view` tool**: Server-rendered SVG fallback tool (`{dashboard, view?}`) for Wasm-blocked hosts. Enforces `dashboard.allowed-roles` and restricted external-access policy on `setup_sql`, calls `anofox_render_dashboard_svg(?, ?, ?)` after typed `SET VARIABLE`, sanitizes active SVG markup (`DashboardFallback::sanitizeSvg`), executes active-tab table panels via `DashboardExecutor::execute`, and returns `{dashboard, view, tab, svg, table_panels}` in `structuredContent`.

> **Implementation:** `src/dashboard_loader.cpp`, `src/dashboard_executor.cpp`, `src/dashboard_fallback.cpp`, `src/dashboard_view.cpp`, `src/dashboard_app_handler.cpp`, `src/mcp_route_handlers.cpp` | **Tests:** `test/cpp/dashboard_loader_test.cpp`, `test/cpp/dashboard_app_test.cpp`, `test/cpp/dashboard_fallback_test.cpp`, `test/integration/test_dashboards_config.py`, `test/integration/test_dashboards_panel_tool.py`, `test/integration/test_dashboards_mcp_app.py`, `test/integration/test_dashboards_view_sync.py`, `test/integration/test_dashboards_fallback.py`, `test/integration/test_dashboards_conformance.py`

---

## 8. Authentication

### 8.1 Basic Auth

Configure Basic authentication for MCP:

```yaml
# flapi.yaml
mcp:
  enabled: true
  auth:
    enabled: true
    type: basic
    users:
      - username: admin
        password: "{{env.ADMIN_PASSWORD}}"  # $pbkdf2-sha256$... recommended; 32-char lowercase hex for legacy MD5 (not $apr1$)
        roles: [admin, read, write]
      - username: reader
        password: plaintext123    # Plain text (not recommended)
        roles: [read]
```

**Request Header:**

```
Authorization: Basic YWRtaW46cGFzc3dvcmQ=
```

### 8.2 Bearer/JWT Auth

Configure JWT authentication:

```yaml
# flapi.yaml
mcp:
  enabled: true
  auth:
    enabled: true
    type: bearer
    jwt-secret: "{{env.JWT_SECRET}}"
    jwt-issuer: "my-auth-server"   # default: "flapi"; set "" to disable issuer verification
    allowed-audiences:             # optional: required `aud` values when non-empty
      - "my-mcp-api"
    require-exp: true              # optional (default: false): reject tokens missing `exp`
```

**Request Header:**

```
Authorization: Bearer eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9...
```

**Expected JWT Claims:**

| Claim | Description |
|-------|-------------|
| `sub` | Username/subject |
| `roles` | Array of role strings |
| `iss` | Issuer (must match `jwt-issuer`, which defaults to `"flapi"` unless set to `""`) |
| `aud` | Audience (verified against `allowed-audiences` when configured) |
| `exp` | Expiration timestamp (verified when present; required when `require-exp: true`) |

### 8.3 OIDC Auth

Configure OpenID Connect authentication:

```yaml
# flapi.yaml
mcp:
  enabled: true
  auth:
    enabled: true
    type: oidc
    oidc:
      provider-type: auth0  # or: okta, google, microsoft (aliases: azure, azure-ad, entra), keycloak, generic (github deprecated)
      issuer-url: "https://your-tenant.auth0.com/"
      client-id: "your-client-id"
      client-secret: "{{env.OIDC_CLIENT_SECRET}}"
      allowed-audiences:
        - "your-api-audience"
      username-claim: email
      roles-claim: "https://your-app/roles"
      jwks-cooldown-seconds: 30
```

**Provider Presets:**

| Provider | `provider-type` | Auto-configured |
|----------|----------------|-----------------|
| Auth0 | `auth0` | JWKS URL (`https://{domain}.auth0.com/`), claims mapping |
| Okta | `okta` | JWKS URL, claims mapping |
| Google | `google` | JWKS URL, claims mapping |
| Microsoft Entra ID (Azure AD) | `microsoft` (aliases `azure`, `azure-ad`, `entra`) | JWKS URL (`https://login.microsoftonline.com/{tenant}/v2.0`), claims mapping |
| Keycloak | `keycloak` | JWKS URL (`https://{domain}/realms/{realm}`), `preferred_username` / `realm_access.roles` |
| GitHub | `github` (**deprecated**, warns at load) | Opaque OAuth tokens are not OIDC JWTs; use a JWT/OIDC provider instead |
| Generic | `generic` | Manual configuration |

**OIDC Validation Rules:**
- **Algorithms:** Explicitly restricted to `RS256`, `RS384`, `RS512`, `ES256`, and `ES384` (canonical base64url signatures; `none` and `HS*` rejected).
- **Temporal checks:** When `verify-expiration: true` (default), flAPI enforces `exp`, `nbf`, and future `iat` within `clock-skew-seconds` (default `300`).
- **Identity claims:** Tokens with an empty `sub` claim are rejected. If `username-claim` is configured but missing or empty in a token, flAPI falls back to `sub`.
- **JWKS refresh cooldown:** `jwks-cooldown-seconds` (default `30`) throttles repeated JWKS refetches on unresolved unknown `kid` misses.

### 8.4 Per-Method Auth

Override authentication requirements per method:

```yaml
# flapi.yaml
mcp:
  enabled: true
  auth:
    enabled: true
    type: bearer
    jwt-secret: "{{env.JWT_SECRET}}"
    methods:
      initialize:
        required: false    # Allow unauthenticated initialize
      tools/list:
        required: false    # Allow listing tools without auth
      tools/call:
        required: true     # Require auth for tool execution
      resources/read:
        required: true     # Require auth for resource access
```

> **Implementation:** `src/mcp_auth_handler.cpp`, `src/oidc_auth_handler.cpp` | **Tests:** `test/integration/test_oidc_authentication.py`

---

## 9. Content Types

### 9.1 Text Content

Default content type for tool results:

```json
{
  "type": "text",
  "text": "Result data here",
  "mimeType": "application/json"
}
```

| Field | Type | Required | Description |
|-------|------|----------|-------------|
| `type` | string | Yes | Always `"text"` |
| `text` | string | Yes | Text content |
| `mimeType` | string | No | MIME type hint |

### 9.2 Image Content

For binary image data (base64 encoded):

```json
{
  "type": "image",
  "data": "iVBORw0KGgoAAAANSUhEUgAA...",
  "mimeType": "image/png"
}
```

| Field | Type | Required | Description |
|-------|------|----------|-------------|
| `type` | string | Yes | Always `"image"` |
| `data` | string | Yes | Base64-encoded image data |
| `mimeType` | string | Yes | Image MIME type |

### 9.3 Audio Content

For binary audio data:

```json
{
  "type": "audio",
  "data": "UklGRiQAAABXQVZFZm10...",
  "mimeType": "audio/wav"
}
```

### 9.4 Resource Content

References to MCP resources:

```json
{
  "type": "resource",
  "resource": {
    "uri": "flapi://customer_schema",
    "mimeType": "application/json",
    "text": "{...}"
  }
}
```

### 9.5 MIME Type Detection

flAPI automatically detects MIME types from file extensions:

| Extension | MIME Type |
|-----------|-----------|
| `.png` | `image/png` |
| `.jpg`, `.jpeg` | `image/jpeg` |
| `.gif` | `image/gif` |
| `.svg` | `image/svg+xml` |
| `.wav` | `audio/wav` |
| `.mp3` | `audio/mpeg` |
| `.json` | `application/json` |
| `.csv` | `text/csv` |
| `.txt` | `text/plain` |
| `.pdf` | `application/pdf` |
| `.xml` | `application/xml` |
| (unknown) | `application/octet-stream` |

> **Implementation:** `src/mcp_content_types.cpp` | **Tests:** *Image/audio/binary not tested*

---

## 10. Testing & Examples

### 10.1 cURL Examples

**Initialize Session:**

```bash
# Initialize and capture session ID
SESSION_ID=$(curl -s -D - -X POST http://localhost:8080/mcp/jsonrpc \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 1,
    "method": "initialize",
    "params": {"protocolVersion": "2025-11-25"}
  }' | grep -i "Mcp-Session-Id" | cut -d: -f2 | tr -d ' \r')

echo "Session: $SESSION_ID"
```

**List Tools:**

```bash
curl -X POST http://localhost:8080/mcp/jsonrpc \
  -H "Content-Type: application/json" \
  -H "Mcp-Session-Id: $SESSION_ID" \
  -d '{
    "jsonrpc": "2.0",
    "id": 2,
    "method": "tools/list",
    "params": {}
  }'
```

**Call Tool:**

```bash
curl -X POST http://localhost:8080/mcp/jsonrpc \
  -H "Content-Type: application/json" \
  -H "Mcp-Session-Id: $SESSION_ID" \
  -d '{
    "jsonrpc": "2.0",
    "id": 3,
    "method": "tools/call",
    "params": {
      "name": "customer_lookup",
      "arguments": {"id": "12345"}
    }
  }'
```

**With Authentication:**

```bash
# Basic Auth
curl -X POST http://localhost:8080/mcp/jsonrpc \
  -H "Content-Type: application/json" \
  -H "Authorization: Basic $(echo -n 'admin:password' | base64)" \
  -d '{
    "jsonrpc": "2.0",
    "id": 1,
    "method": "initialize",
    "params": {"protocolVersion": "2025-11-25"}
  }'

# Bearer Token
curl -X POST http://localhost:8080/mcp/jsonrpc \
  -H "Content-Type: application/json" \
  -H "Authorization: Bearer $JWT_TOKEN" \
  -d '{
    "jsonrpc": "2.0",
    "id": 1,
    "method": "tools/call",
    "params": {"name": "customer_lookup", "arguments": {"id": "123"}}
  }'
```

### 10.2 Python Client

**Simple Client:**

```python
import requests
import json

class FlapiMCPClient:
    def __init__(self, base_url: str = "http://localhost:8080"):
        self.base_url = base_url
        self.session_id = None
        self.request_id = 0

    def _call(self, method: str, params: dict = None) -> dict:
        self.request_id += 1
        headers = {"Content-Type": "application/json"}
        if self.session_id:
            headers["Mcp-Session-Id"] = self.session_id

        response = requests.post(
            f"{self.base_url}/mcp/jsonrpc",
            headers=headers,
            json={
                "jsonrpc": "2.0",
                "id": self.request_id,
                "method": method,
                "params": params or {}
            }
        )

        # Capture session ID from response
        if "Mcp-Session-Id" in response.headers:
            self.session_id = response.headers["Mcp-Session-Id"]

        result = response.json()
        if "error" in result:
            raise Exception(f"MCP Error: {result['error']}")
        return result.get("result", {})

    def initialize(self, protocol_version: str = "2025-11-25") -> dict:
        return self._call("initialize", {"protocolVersion": protocol_version})

    def list_tools(self) -> list:
        result = self._call("tools/list")
        return result.get("tools", [])

    def call_tool(self, name: str, arguments: dict = None) -> dict:
        return self._call("tools/call", {"name": name, "arguments": arguments or {}})

    def list_resources(self) -> list:
        result = self._call("resources/list")
        return result.get("resources", [])

    def read_resource(self, uri: str) -> dict:
        return self._call("resources/read", {"uri": uri})

    def ping(self) -> dict:
        return self._call("ping")

# Usage
client = FlapiMCPClient()
client.initialize()

# List available tools
tools = client.list_tools()
print(f"Available tools: {[t['name'] for t in tools]}")

# Call a tool
result = client.call_tool("customer_lookup", {"id": "12345"})
print(f"Result: {result}")
```

**With Authentication:**

```python
class AuthenticatedMCPClient(FlapiMCPClient):
    def __init__(self, base_url: str, username: str = None,
                 password: str = None, token: str = None):
        super().__init__(base_url)
        self.auth_header = None

        if username and password:
            import base64
            credentials = base64.b64encode(f"{username}:{password}".encode()).decode()
            self.auth_header = f"Basic {credentials}"
        elif token:
            self.auth_header = f"Bearer {token}"

    def _call(self, method: str, params: dict = None) -> dict:
        self.request_id += 1
        headers = {"Content-Type": "application/json"}
        if self.session_id:
            headers["Mcp-Session-Id"] = self.session_id
        if self.auth_header:
            headers["Authorization"] = self.auth_header

        # ... rest of implementation
```

---

## 11. MCP 2026-07-28 (dual-era)

flAPI serves the **MCP 2026-07-28** revision alongside the legacy protocol from
the same `/mcp/jsonrpc` endpoint. There is no separate port or path, and legacy
clients are unaffected.

### 11.1 Era selection

A request is **modern** when its `params._meta` contains
`io.modelcontextprotocol/protocolVersion`. Modern requests are stateless and
follow the rules below; every other request is **legacy** and behaves exactly
as documented in §§3–10.

Modern preamble (`params._meta`):

| Key | Required | Notes |
|---|---|---|
| `io.modelcontextprotocol/protocolVersion` | yes | must be one flAPI supports, else `-32022` + `data.supported`, HTTP 400 |
| `io.modelcontextprotocol/clientCapabilities` | yes | missing → `-32602`, HTTP 400; `extensions` object declares e.g. the tasks extension |
| `io.modelcontextprotocol/clientInfo` | no | informational |
| `io.modelcontextprotocol/logLevel` | no | per-request log level |

### 11.2 server/discover

The modern replacement for `initialize`. Publicly reachable (no auth) so a
client can discover how to authenticate. Returns `supportedVersions`,
`capabilities` (including `extensions.io.modelcontextprotocol/tasks`),
`instructions`, and `_meta.serverInfo`, with `ttlMs: 3600000` / `cacheScope: public`.

### 11.3 Result envelope

Every modern result carries `resultType` (`"complete"`, or `"task"` for an async
`tools/call`) and `_meta.io.modelcontextprotocol/serverInfo`. Cacheable results
(`server/discover`, the `*_list` methods, `resources/read`) also carry `ttlMs`
and `cacheScope` (`public` for discovery, `private` for lists).

### 11.4 Mirrored headers

Modern Streamable-HTTP POSTs MUST mirror the request into headers so an edge
proxy can route without parsing the body:

- `MCP-Protocol-Version` — equals the `_meta` protocol version
- `Mcp-Method` — equals the JSON-RPC method
- `Mcp-Name` — `params.name` (tools/call, prompts/get) or `params.uri` (resources/read)

Values may be base64-sentinel encoded (`=?base64?<b64>?=`) for non-ASCII, and
integers compare numerically. A missing required header or a mismatch is
`-32020` HeaderMismatch, HTTP 400. Legacy requests are exempt.

### 11.5 Statelessness and removed methods

On the modern path flAPI never mints or echoes `Mcp-Session-Id` and ignores any
inbound one. `ping` and `logging/setLevel` are removed (`-32601`); `GET`
`/mcp/jsonrpc` returns `405` unless `Accept: text/event-stream` is sent (which
opens the server-to-client SSE notification stream). The legacy path keeps
sessions, `ping`, `logging/setLevel` and `initialize`.

### 11.6 OAuth discovery (RFC 9728)

When `mcp.auth.type: oidc` is configured, flAPI serves
`GET /.well-known/oauth-protected-resource` advertising the authorization server
(the OIDC issuer). Authentication failures return HTTP `401` with
`WWW-Authenticate: Bearer[ resource_metadata="…"]` (or `Basic realm="flAPI"` when
`mcp.auth.type: basic`); authorization (role) denials
return HTTP `403` with `error="insufficient_scope"`.

```yaml
mcp:
  auth:
    type: oidc
    canonical-resource-uri: https://api.example.com/mcp/jsonrpc  # optional; else derived from Host
    scopes-supported: [mcp.read, mcp.write]                      # optional
    oidc:
      issuer-url: https://accounts.example.com
```

### 11.7 Tasks extension (long-running tools)

A tool can run as a durable task so multi-minute queries do not block the
request connection. A task is used only when the request is modern **and** the
client declared `io.modelcontextprotocol/tasks` in `clientCapabilities.extensions`
**and** the tool opts in; otherwise the call is synchronous (legacy clients
never see a task).

```yaml
mcp-tool:
  name: sap_revenue_by_region
  description: Revenue by region
  async: true              # return a taskId immediately
  # async-after-ms: 5000   # or: run synchronously, degrade to a task after 5s
```

Flow: `tools/call` returns `resultType: "task"` with `{ task: { taskId, status,
pollIntervalMs, ttlMs } }`. The client polls `tasks/get` (`{taskId}`) until
`status` is `completed` (the tool result is under `result`), `failed` (`error`),
or `cancelled`. `tasks/cancel` (`{taskId}`) requests cancellation. A `taskId` is
scoped to its creating principal — `tasks/get`/`tasks/cancel` re-check ownership.
A task result stops being returned once it is past `ttlMs`.

> **Cancellation.** `tasks/cancel` answers `{"status":"cancelling"}`. A task that has
> not started is cancelled at once; a running one has its DuckDB query interrupted
> (`QueryExecutor::interrupt`, via the hook in `src/mcp_task_manager.cpp`) and ends
> `cancelled`. A remote source (Postgres, BigQuery) may finish its own side of the work.
> A tool whose SQL fails ends `completed` with an `isError` result, not `failed`.
> `server/discover` and the `tasks/*` methods are modern-only; a legacy request sees `-32601`.

```yaml
mcp:
  tasks:
    workers: 2              # concurrent background workers
    queue-depth: 32         # max queued tasks before backpressure
    default-ttl-ms: 3600000 # terminal-task retention
    poll-interval-ms: 1000  # suggested client poll interval
```

> **Durability:** tasks are persisted to a `flapi_mcp_tasks` table in the
> configured DuckDB and recovered on startup, so they survive a restart when
> `duckdb.db_path` is a **file** (with an in-memory database the table is
> recreated empty each start). A task left `working` by a crash is recovered as
> `failed` (its query did not survive the process).

### 11.8 x-mcp-header (parameter mirroring)

A request field can be annotated so the client mirrors it into an
`Mcp-Param-<name>` header for edge routing/rate-limiting:

```yaml
request:
  - field-name: tenant
    field-in: query
    mcp-header: Tenant     # emitted as "x-mcp-header": "Tenant" in the tool schema
```

Header names must be valid tokens, unique per endpoint (case-insensitive), and
must never mirror a secret (the config load fails otherwise) — header values are
visible to every intermediary.

### 11.9 Other conformance notes

- **Pagination:** `mcp.page-size` (default 0 = off) enables opaque `cursor` /
  `nextCursor` on the list methods; a cursor minted before a config reload is
  rejected with `-32602`.
- **Notifications:** a JSON-RPC request with no `id` gets HTTP 202 and no body.
- **`listChanged`** is advertised as `true` over plain HTTP: clients holding an SSE stream (`GET /mcp` or `GET /mcp/jsonrpc` with `Accept: text/event-stream`, `q > 0`) receive `notifications/tools/list_changed`, `notifications/resources/list_changed`, and `notifications/prompts/list_changed` when endpoints or dashboards are created, updated, deleted, or reloaded. Under direct TLS (`enforce-https.enabled: true`), SSE streaming is disabled (`GET` returns `405` and `listChanged` is `false`).
- **`completion/complete`** results are wrapped under a `completion` key.
- **Resource templates:** `mcp-resource.uri-template` (e.g. `flapi://customers/{id}`)
  exposes a resource in `resources/templates/list` (and not in `resources/list`) and
  binds path variables on `resources/read`, validated by the matching `request:` fields.
- **Names are unique per kind:** two files declaring the same MCP tool, resource or
  prompt name fail the load (and a reload / `reload-file`), naming both files. A tool
  and a resource may share a name.

---

## Appendix A: Complete Configuration Example

```yaml
# flapi.yaml - Complete MCP Configuration

project-name: customer-api
project-description: Customer data API with MCP support

# Template configuration
template:
  path: ./sqls
  environment-whitelist:
    - '^DB_.*'
    - '^JWT_SECRET$'

# Database connections
connections:
  customer-db:
    properties:
      path: ./data/customers.parquet

# DuckDB configuration
duckdb:
  access_mode: READ_WRITE
  threads: 4
  max_memory: 2GB

# MCP configuration
mcp:
  enabled: true

  # Instructions for LLM clients
  instructions: |
    # Customer API MCP Server

    This server provides access to customer data.

    ## Available Tools
    - customer_lookup: Search for customers by ID or criteria
    - create_customer: Create new customer records

    ## Usage Guidelines
    - Always validate customer IDs before lookup
    - Use pagination for large result sets

  # Authentication
  auth:
    enabled: true
    type: bearer
    jwt-secret: "{{env.JWT_SECRET}}"
    jwt-issuer: "customer-api"

    # Per-method overrides
    methods:
      initialize:
        required: false
      tools/list:
        required: false
      tools/call:
        required: true
      resources/read:
        required: true
```

```yaml
# sqls/customer-lookup.yaml - MCP Tool Definition

mcp-tool:
  name: customer_lookup
  description: |
    Retrieve customer information by ID or search criteria.
    Returns customer details including name, email, and status.
  result-mime-type: application/json

request:
  - field-name: id
    field-in: query
    description: Customer ID (exact match)
    required: false
    validators:
      - type: int
        min: 1
        preventSqlInjection: true

  - field-name: name
    field-in: query
    description: Customer name (partial match)
    required: false
    validators:
      - type: string
        max-length: 100

  - field-name: status
    field-in: query
    description: Customer status filter
    required: false
    validators:
      - type: enum
        allowedValues: ["active", "inactive", "pending"]

template-source: customer-lookup.sql
connection:
  - customer-db

auth:
  enabled: true
  type: basic
  users:
    - username: api
      password: secret
      roles: [read]
```

```sql
-- sqls/customer-lookup.sql

SELECT
    id,
    name,
    email,
    status,
    created_at
FROM read_parquet('{{{ conn.path }}}')
WHERE 1=1
{{#params.id}}
  AND id = {{ params.id }}
{{/params.id}}
{{#params.name}}
  AND name ILIKE '%' || '{{{ params.name }}}' || '%'
{{/params.name}}
{{#params.status}}
  AND status = '{{{ params.status }}}'
{{/params.status}}
ORDER BY created_at DESC
```

No `limit` field and no `LIMIT`: over REST the endpoint is paginated (`?limit=`/`?offset=`, 100 rows
by default), and an MCP `tools/call` honours `limit`/`offset` arguments without declaring them. A
template `LIMIT {{ params.limit }}` would break REST paging (`?limit=2&offset=2` returns no rows).

---

## Appendix B: Error Reference

| Error Code | Message | Cause | Resolution |
|------------|---------|-------|------------|
| `-32700` | Parse error | Invalid JSON in request body | Check JSON syntax |
| `-32600` | Invalid Request | Missing required JSON-RPC fields | Include `jsonrpc`, `id`, `method` |
| `-32601` | Method not found | Unknown MCP method | Check method name spelling |
| `-32602` | Invalid params | Missing or invalid parameters | Check required params for method |
| `-32603` | Internal error | Server-side error | Check server logs |
| `-32001` | Authentication required | Method requires auth | Provide Authorization header |
| `-32000` | Session error | Session-related issue | Re-initialize session |
| `-32000` (HTTP 401) | `Authentication required for method: <m>` | `mcp.auth` on, no credentials sent | Send `Authorization` |
| `-32000` (HTTP 401) | `The credentials sent were not accepted.` | `mcp.auth` on, credentials refused (bad or expired JWT, wrong password) | Fix the credential |

A `tools/call` whose SQL or template fails is a result with `"isError": true` and the text
`Tool execution failed on the server. The details are in the server log under request_id req-...`,
the same contract as a REST 500. The database error, the SQL and template paths are in the server
log line carrying that id, never in the result. A bad argument (validator) or a `BadRequestError`
keeps its specific, actionable message. `structuredContent.rows` carries the rows with their keys
in SELECT / RETURNING column order; a write's result always has `data` (`[]` when no row came back).

---

## Related Documentation

- **[Documentation index](./README.md)** - Start here; organised by what you are trying to do
- **[Configuration Reference](./CONFIG_REFERENCE.md)** - Configuration file options (including MCP § 2.6)
- **[CLI Reference](./CLI_REFERENCE.md)** - Server executable command-line options
- **[Config Service API Reference](./CONFIG_SERVICE_API_REFERENCE.md)** - Runtime configuration REST API
- **[MCP Configuration Tools API](./MCP_CONFIG_TOOLS_API.md)** - 20 MCP tools for runtime management
- **[MCP Configuration Integration Guide](./MCP_CONFIG_INTEGRATION.md)** - Integration architecture and flows
