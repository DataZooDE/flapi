# MCP Protocol Implementation

This document describes the Model Context Protocol (MCP) server implementation in flAPI.

## Overview

flAPI implements a dual-era MCP server (`2026-07-28` stateless modern era and `2024-11-05`…`2025-11-25` legacy session era) to expose endpoints and dashboards to AI clients:
- JSON-RPC 2.0 over HTTP at `mcp.path` (default `/mcp`) and always at the `/mcp/jsonrpc` alias
- Plain-HTTP SSE notification stream (`GET /mcp` and `GET /mcp/jsonrpc` with `Accept: text/event-stream`) pushing `notifications/*/list_changed`
- Tools, Resources (including URI templates), Prompts, background MCP Tasks (`async: true`), and Dashboards as MCP Apps (`ui://flapi/dashboards/<id>`)
- Authentication via Basic, Bearer/JWT, or OIDC plus RFC 9728 OAuth Protected Resource discovery (`/.well-known/oauth-protected-resource`)
- Embedder host hooks (`authorize_mcp_call`, `host_authorizes_mcp_calls`, `mcp_list_filter`, `mcp_task_hooks`, `mcp_call_finished`, `mcp_auth_failed`)

## Architecture

```mermaid
graph TB
    subgraph "MCP Clients"
        AI[AI/LLM Client]
        Claude[Claude Desktop]
    end

    subgraph "Transport Layer"
        HTTP[HTTP POST /mcp]
        Session[Session Manager]
    end

    subgraph "Protocol Layer"
        MRH[MCPRouteHandlers]
        Auth[MCPAuthHandler]
        Caps[ClientCapabilitiesDetector]
    end

    subgraph "Execution Layer"
        MTH[MCPToolHandler]
        CM[ConfigManager]
        QE[QueryExecutor]
    end

    AI --> HTTP
    Claude --> HTTP
    HTTP --> MRH
    MRH --> Auth
    MRH --> Session
    MRH --> Caps
    MRH --> MTH
    MTH --> CM
    MTH --> QE
```

## MCPRouteHandlers

`MCPRouteHandlers` (src/mcp_route_handlers.cpp) handles all MCP JSON-RPC requests.

### Route Registration

```cpp
void registerRoutes(FlapiApp& app, int port) {
    // Primary MCP path (`mcp.path`, default "/mcp") and always "/mcp/jsonrpc" alias:
    // POST (JSON-RPC), GET (plain-HTTP SSE listChanged stream), DELETE (close session)
    CROW_ROUTE(app, mcp_path).methods("POST"_method, "GET"_method, "DELETE"_method)
        ([this](const crow::request& req) { return handleMCPRequest(req); });

    // OAuth 2.0 Protected Resource Metadata (RFC 9728; names mcp.path unless canonical-resource-uri is set)
    CROW_ROUTE(app, "/.well-known/oauth-protected-resource").methods("GET"_method)
        ([this](const crow::request& req) { return handleOAuthProtectedResource(req); });

    // Health check
    CROW_ROUTE(app, "/mcp/health").methods("GET"_method)
        ([this](const crow::request& req) {
            return handleHealth(req);
        });
}
```

### Request Processing Flow

```cpp
crow::response handleMCPRequest(const crow::request& req) {
    // 1. Parse single JSON-RPC object (batches/arrays rejected with HTTP 400 / -32600)
    auto mcp_request = parseMCPRequest(req);
    if (!mcp_request) {
        return createJsonRpcErrorResponse("-32700", "Parse error");
    }

    // 2. Validate authentication (shared REST/MCP Basic/Bearer/OIDC helpers; fires mcp_auth_failed on 401)
    if (!auth_handler_->validateAuth(req)) {
        return createJsonRpcErrorResponse("-32001", "Authentication failed");
    }

    // 3. Session lookup: stateless 2026-07-28 ignores Mcp-Session-Id; on the legacy path,
    //    ONLY `initialize` creates a session (capped by mcp.sessions.max-count / idle-timeout-s).
    auto session_id = extractSessionIdFromRequest(req);

    // 4. Pin live endpoint/dashboard snapshot, run host authorize_mcp_call / RBAC, dispatch
    auto response = dispatchMCPRequest(*mcp_request, req);

    // 5. Return JSON-RPC response (and invoke Embedder::Options::mcp_call_finished)
    return createJsonRpcResponse(*mcp_request, response, session_id);
}
```

### SSE Transport (`GET /mcp` and `GET /mcp/jsonrpc`)

Over plain HTTP, clients may hold a Server-Sent Events stream for `notifications/tools/list_changed`, `notifications/resources/list_changed`, and `notifications/prompts/list_changed`:
- **RFC 9110 `Accept` parsing:** requires exact media type `text/event-stream` with `q > 0`; wildcards (`*/*`), `q=0` (`q=0.0`/`0.000`), and non-exact types return `405`.
- **Direct TLS:** when `enforce-https.enabled: true`, `GET` returns `405` before auth/session side effects and `initialize` advertises `listChanged: false`.
- **Auth & session binding:** enforces MCP auth (`401`) and, when `Mcp-Session-Id` is sent, checks session existence (`404`) and principal ownership (`403`). Bounded outbox per subscriber coalesces overflow; session eviction/expiry and `SIGTERM` close streams cleanly.

### Dual-Era MCP `2026-07-28` & Tasks

Requests carrying `params._meta["io.modelcontextprotocol/protocolVersion"]` take the stateless `2026-07-28` path: `server/discover` replaces `initialize`, no `Mcp-Session-Id` is minted, `request[].mcp-header` emits `x-mcp-header` in tool schemas, and `async: true` tools execute via `MCPTaskManager` (`tasks/get`, `tasks/result`, `tasks/list`, `tasks/cancel`, persisted in `flapi_mcp_tasks` unless `Embedder::Options::persist_mcp_tasks = false`).

### Dashboards as MCP Apps

When `dashboard:` YAML files are loaded (see [dashboards-contract.md](./dashboards-contract.md)), flAPI exposes `flapi://dashboards/<id>` (describing JSON), `ui://flapi/dashboards/<id>` (`text/html;profile=mcp-app`, negotiated via `capabilities.extensions["io.modelcontextprotocol/ui"]`), versioned static assets under `/ui-assets/<version>/...`, and the four dashboard tools (`dashboard_panel`, `open_dashboard`, `set_dashboard_view`, `render_dashboard_view`). When `mcp.auth.enabled: true`, dashboards enforce deny-by-default `dashboard.allowed-roles` and filter both `tools/list` and `resources/list` per caller.

### Embedder MCP Hooks

When embedded via `flapi::Embedder` (`src/include/embedder.hpp`), the host can customize MCP behavior via `Embedder::Options`:
- `authorize_mcp_call` (and `host_authorizes_mcp_calls` to replace flAPI's `allowed-roles` checks)
- `mcp_list_filter` (per-caller filtering on `tools/list`, `resources/list`, `resources/templates/list`, `prompts/list`)
- `mcp_task_hooks` (`around` worker wrapper and `on_cancel` status message hook)
- `mcp_call_finished` and `mcp_auth_failed` (host audit/observability callbacks)

### Method Dispatch

```cpp
MCPResponse dispatchMCPRequest(const MCPRequest& request, const crow::request& http_req) {
    const auto& method = request.method;

    if (method == "initialize") return handleInitializeRequest(request, http_req);
    if (method == "tools/list") return handleToolsListRequest(request, http_req);
    if (method == "tools/call") return handleToolsCallRequest(request, http_req);
    if (method == "resources/list") return handleResourcesListRequest(request, http_req);
    if (method == "resources/read") return handleResourcesReadRequest(request, http_req);
    if (method == "prompts/list") return handlePromptsListRequest(request, http_req);
    if (method == "prompts/get") return handlePromptsGetRequest(request, http_req);
    if (method == "ping") return handlePingRequest(request, http_req);

    // Method not found
    MCPResponse response;
    response.error = formatJsonRpcError(-32601, "Method not found");
    return response;
}
```

## MCP Methods

### initialize

Protocol handshake and capability negotiation:

```json
// Request
{
  "jsonrpc": "2.0",
  "method": "initialize",
  "params": {
    "protocolVersion": "2024-11-05",
    "capabilities": {
      "tools": {},
      "resources": {}
    },
    "clientInfo": {
      "name": "claude-desktop",
      "version": "1.0.0"
    }
  },
  "id": 1
}

// Response
{
  "jsonrpc": "2.0",
  "result": {
    "protocolVersion": "2024-11-05",
    "capabilities": {
      "tools": { "listChanged": true },
      "resources": { "subscribe": false, "listChanged": true },
      "prompts": { "listChanged": true }
    },
    "serverInfo": {
      "name": "flapi-mcp-server",
      "version": "<FLAPI_VERSION>"
    }
  },
  "id": 1
}
```

(When direct TLS is enabled via `enforce-https.enabled: true`, SSE is disabled and `listChanged` is advertised as `false`.)

### tools/list

Lists available tools derived from endpoint and dashboard configurations. The tool, resource
and prompt lists are rebuilt on every endpoint or dashboard change (create, update, delete or
reload, through the REST config service, `Embedder::reloadEndpoints()`, or the `flapi_*` tools),
so they never lag the loaded configuration; cursors issued before a change are rejected.
Over plain HTTP, `listChanged` is `true` and connected SSE subscribers receive
`notifications/tools/list_changed` (or the resources/prompts equivalent); under direct TLS,
`listChanged` is `false`. Property types and typed `default` values come from the field's validators.

```json
// Response
{
  "jsonrpc": "2.0",
  "result": {
    "tools": [
      {
        "name": "get_customers",
        "description": "Retrieve customer data",
        "inputSchema": {
          "type": "object",
          "properties": {
            "id": { "type": "integer", "description": "Customer ID" },
            "limit": { "type": "integer", "description": "Max results", "default": 100 }
          }
        }
      }
    ]
  },
  "id": 2
}
```

### tools/call

Executes a tool (endpoint):

```json
// Request
{
  "jsonrpc": "2.0",
  "method": "tools/call",
  "params": {
    "name": "get_customers",
    "arguments": {
      "id": 123,
      "limit": 10
    }
  },
  "id": 3
}

// Response
{
  "jsonrpc": "2.0",
  "result": {
    "content": [
      {
        "type": "text",
        "text": "[{\"id\": 123, \"name\": \"Alice\"}]"
      }
    ]
  },
  "id": 3
}
```

## MCPToolHandler

`MCPToolHandler` (src/mcp_tool_handler.cpp) executes tool calls.

### Tool Execution Flow

```mermaid
sequenceDiagram
    participant MRH as MCPRouteHandlers
    participant MTH as MCPToolHandler
    participant CM as ConfigManager
    participant STP as SQLTemplateProcessor
    participant QE as QueryExecutor

    MRH->>MTH: handleToolCall("get_customers", {id: 123})

    MTH->>CM: getEndpointByMCPToolName("get_customers")
    CM-->>MTH: EndpointConfig

    MTH->>MTH: mapArgumentsToParams(arguments)
    Note over MTH: {id: 123} → params map

    MTH->>STP: processTemplate(endpoint, params)
    STP-->>MTH: rendered SQL

    MTH->>QE: executeQuery(sql)
    QE-->>MTH: QueryResult

    MTH->>MTH: formatMCPContent(result)
    MTH-->>MRH: MCPResponse
```

### Argument to Parameter Mapping

```cpp
std::map<std::string, std::string> mapArgumentsToParams(
    const EndpointConfig& endpoint,
    const crow::json::wvalue& arguments) {

    std::map<std::string, std::string> params;

    for (const auto& field : endpoint.request_fields) {
        if (arguments.has(field.fieldName)) {
            params[field.fieldName] = arguments[field.fieldName].dump();
        } else if (!field.defaultValue.empty()) {
            params[field.fieldName] = field.defaultValue;
        }
    }

    return params;
}
```

## Unified Configuration

Endpoints can serve both REST and MCP:

```yaml
# sqls/customers.yaml
url-path: /customers
method: GET
request:
  - field-name: id
    field-in: query
    required: false
template-source: customers.sql
connection: [my-data]

# MCP tool definition (optional)
mcp-tool:
  name: get_customers
  description: Retrieve customer information by ID
```

### MCP-Only Entities

Entities can be MCP-only (no REST endpoint):

```yaml
# sqls/customer_lookup.yaml (MCP tool only)
mcp-tool:
  name: customer_lookup
  description: Look up customer by various criteria

request:
  - field-name: query
    description: Search query
template-source: customer_lookup.sql
connection: [my-data]
```

## Session Management

`MCPSessionManager` (src/mcp_session_manager.cpp) tracks client sessions.

### Session ID Header

```
Mcp-Session-Id: abc123
```

### Session State

```cpp
struct MCPSession {
    std::string session_id;
    std::chrono::time_point<std::chrono::steady_clock> created_at;
    std::chrono::time_point<std::chrono::steady_clock> last_accessed;
    crow::json::wvalue client_capabilities;
    crow::json::wvalue client_info;
};
```

## Authentication

`MCPAuthHandler` (src/mcp_auth_handler.cpp) validates MCP requests.

### Configuration

```yaml
mcp:
  enabled: true
  path: /mcp               # default /mcp; /mcp/jsonrpc always answers as an alias
  auth:
    enabled: true
    type: bearer           # or "basic", "oidc"
    jwt-secret: '{{env.JWT_SECRET}}'
    jwt-issuer: flapi
    methods:
      tools/call:
        required: true
      resources/read:
        required: false    # Read-only, no auth
```

### Per-Method Auth

```cpp
bool validateAuth(const crow::request& req, const std::string& method) {
    auto& method_config = auth_config_.methods[method];
    if (!method_config.required) {
        return true;  // Auth not required for this method
    }
    return validateToken(req);
}
```

## Client Capabilities

`MCPClientCapabilitiesDetector` (src/mcp_client_capabilities.cpp) adapts responses based on client.

### Capability Detection

```cpp
struct ClientCapabilities {
    bool supports_streaming = false;
    bool supports_progress = false;
    bool supports_cancellation = false;
    std::string client_name;
    std::string client_version;
};

ClientCapabilities detectCapabilities(const crow::json::wvalue& init_params) {
    ClientCapabilities caps;
    if (init_params.has("capabilities")) {
        auto& client_caps = init_params["capabilities"];
        // Parse client capabilities
    }
    return caps;
}
```

## MCP Server Configuration

```yaml
# flapi.yaml
mcp:
  enabled: true
  instructions: |
    This MCP server provides access to customer data.
    Use the get_customers tool to query the database.
  instructions-file: ./mcp_instructions.md  # Alternative
  auth:
    enabled: true
    type: bearer
```

## JSON-RPC Error Codes

| Code | Meaning | When Used |
|------|---------|-----------|
| -32700 | Parse error | Invalid JSON |
| -32600 | Invalid request | Missing required fields |
| -32601 | Method not found | Unknown method |
| -32602 | Invalid params | Missing/invalid arguments |
| -32603 | Internal error | Server error |
| -32001 | Authentication error | Auth failed |
| -32002 | Tool not found | Unknown tool name |

## Trace context (SEP-414)

MCP revision `2026-07-28` reserves the **unprefixed** keys `traceparent`,
`tracestate` and `baggage` inside `params._meta`. flAPI honours them.

```json
{
  "jsonrpc": "2.0",
  "method": "tools/call",
  "params": {
    "name": "customer_lookup",
    "arguments": { "id": 42 },
    "_meta": {
      "traceparent": "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"
    }
  }
}
```

Three things about this are worth knowing:

1. **`_meta` beats the HTTP `traceparent` header.** Over a gateway the HTTP hop
   carries the *gateway's* span, while `_meta` carries the agent's — and the
   agent's is the one an operator is trying to follow. Disagreement is recorded
   as `flapi.trace.context_source = meta_over_header`.
2. **It is parsed even when tracing is disabled**, because correlating an MCP
   call into the audit and application logs is useful on its own.
3. **The keys are deliberately unprefixed**, unlike flAPI's other `_meta` keys
   (`protocolVersion`, `clientCapabilities`, `logLevel`). Their constants live in
   `trace_context.hpp` rather than `mcp_constants.hpp` specifically so that
   nobody "fixes" them into the reverse-DNS block.

Parsing is strict and bounded: version `ff` rejected, all-zero ids rejected,
`traceparent` capped at 256 bytes, `tracestate` and `baggage` clamped at list
member boundaries. The middleware peeks the body for `_meta` **before** auth
runs, so that peek is bounded at 64 KiB.

flAPI also enforces that the `MCP-Protocol-Version` header matches
`_meta.protocolVersion` when both are present.

## Observability contracts

**One call, one span.** A `tools/call` produces a single SERVER span named
`tools/call <tool>`, carrying both the `http.*` and the `mcp.*`/`gen_ai.*`
attribute sets — not a `POST /mcp` span with a child. This holds for `POST`
JSON-RPC requests (one call per HTTP request; JSON-RPC batches are rejected with
HTTP 400 / `-32600`). For the plain-HTTP `GET` SSE stream, the handshake span
ends as soon as the stream opens and `RequestContextScope` is re-activated on
IO-thread close.

**One call, one audit line.** The tool handler sets `audit_suppressed` so the
HTTP middleware does not also write one and report the same work twice under two
names. Denials (401, 403, 429) are never suppressed.

**Caller-supplied names are bounded before they can become span names.** The
method goes through `knownMcpMethodOrUnknown()`; the tool name is recorded only
after it resolves against the configured endpoints, and unknown tools collapse to
`<unknown_tool>`. Without this a caller could mint unbounded span names and place
arbitrary content into the export at the default capture tier.

## Source Files

| File | Purpose |
|------|---------|
| `src/mcp_route_handlers.cpp` | Main request handling |
| `src/mcp_tool_handler.cpp` | Tool execution |
| `src/trace_context.cpp` | W3C / SEP-414 parsing |
| `src/request_context_middleware.cpp` | Span and audit emission |
| `src/mcp_session_manager.cpp` | Session state |
| `src/mcp_auth_handler.cpp` | Authentication |
| `src/mcp_client_capabilities.cpp` | Client detection |
| `src/include/mcp_types.hpp` | Type definitions |
| `src/include/mcp_constants.hpp` | Protocol constants |

## Related Documentation

- [DESIGN_DECISIONS.md](../DESIGN_DECISIONS.md#7-json-rpc-for-mcp-transport) - Why JSON-RPC
- [DESIGN_DECISIONS.md](../DESIGN_DECISIONS.md#3-unified-restmcp-configuration) - Unified config
- [../../MCP_REFERENCE.md](../../MCP_REFERENCE.md) - MCP API reference
- [observability.md](./observability.md) - Trace context and span contracts
