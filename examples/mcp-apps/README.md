# Interactive Dashboards & MCP Apps Example

This self-contained project demonstrates flAPI's `dashboard:` configuration and MCP Apps support (`ui://flapi/dashboards/<id>`), complete with stateless chat-to-UI view synchronization and server-rendered SVG fallback for Wasm-blocked hosts.

## Files

- [`flapi.yaml`](flapi.yaml) — Main config with `customers-parquet`, optional read-only `northwind-sqlite`, `http.trusted-proxies`, `mcp.path: /mcp`, and commented `dashboards:` (`ui-assets-dir`, `public-origin`) and `duckdb.default-extensions` settings.
- [`dashboards/sales_overview.yaml`](dashboards/sales_overview.yaml) — `dashboard:` declaration (`id: sales_overview`, `vars: [segment, min_balance]`, `max-rows: 500`, `timeout-s: 15`, `redact-columns: []`, commented `allowed-roles`).
- [`dashboards/sales_overview.sql`](dashboards/sales_overview.sql) — Multi-tab SQL dashboard script over `../data/customers.parquet` (`overview` and `accounts` tabs).

> **Offline demo macros vs. `anofox_visualization` extension:** `flapi.yaml` defines lightweight DuckDB macros implementing the v1.0 `anofox_lint_dashboard` / `anofox_plan_dashboard` / `anofox_render_dashboard_svg` contract so this example validates and runs completely offline. To use the `anofox_visualization` DuckDB extension instead, uncomment `duckdb.default-extensions: [anofox_visualization]` and remove the inline macros from `connections.customers-parquet.init`.

## 1. Validate the Configuration

```bash
flapi -c examples/mcp-apps/flapi.yaml --validate-config
```

`--validate-config` runs `anofox_lint_dashboard(?)` and `anofox_plan_dashboard(?)` against `dashboards/sales_overview.sql`, failing fast if any lint errors or UI asset version mismatches are detected.

## 2. Start the Server

Run from `examples/mcp-apps/` so the relative Parquet path (`../data/customers.parquet`) resolves cleanly:

```bash
cd examples/mcp-apps
flapi -c flapi.yaml
```

The MCP endpoint listens at `http://localhost:8080/mcp` (and `/mcp/jsonrpc`).

## 3. Explore via MCP Tools & Resources

### Inspect the Describing Resource

```bash
curl -s -X POST http://localhost:8080/mcp \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 1,
    "method": "resources/read",
    "params": { "uri": "flapi://dashboards/sales_overview" }
  }' | jq .
```

### Open the Dashboard (`open_dashboard`)

```bash
curl -s -X POST http://localhost:8080/mcp \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 2,
    "method": "tools/call",
    "params": {
      "name": "open_dashboard",
      "arguments": {
        "dashboard": "sales_overview",
        "view": {
          "tab": "overview",
          "vars": { "segment": "AUTOMOBILE", "min_balance": 5000 }
        }
      }
    }
  }' | jq .
```

### Update View State Statelessly (`set_dashboard_view`)

```bash
curl -s -X POST http://localhost:8080/mcp \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 3,
    "method": "tools/call",
    "params": {
      "name": "set_dashboard_view",
      "arguments": {
        "dashboard": "sales_overview",
        "view": {
          "tab": "accounts",
          "vars": { "segment": "MACHINERY", "min_balance": 7500 }
        }
      }
    }
  }' | jq .
```

### Read a Single Panel's Data (`dashboard_panel`)

```bash
curl -s -X POST http://localhost:8080/mcp \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 4,
    "method": "tools/call",
    "params": {
      "name": "dashboard_panel",
      "arguments": {
        "dashboard": "sales_overview",
        "panel": "segment_summary",
        "view": { "vars": { "segment": "ALL", "min_balance": 2000 } },
        "page": { "limit": 10, "offset": 0 }
      }
    }
  }' | jq .
```

### Render Server-Side SVG Fallback (`render_dashboard_view`)

For MCP hosts whose CSP blocks `WebAssembly.compile`, flAPI renders sanitized SVG charts plus active-tab HTML table data on the server:

```bash
curl -s -X POST http://localhost:8080/mcp \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 5,
    "method": "tools/call",
    "params": {
      "name": "render_dashboard_view",
      "arguments": {
        "dashboard": "sales_overview",
        "view": {
          "tab": "accounts",
          "vars": { "segment": "AUTOMOBILE", "min_balance": 5000 }
        }
      }
    }
  }' | jq .
```

## 4. Self-Package into a Single Binary (`flapi pack`)

`flapi pack` automatically bundles `dashboards/` (and `dashboards.ui-assets-dir` when configured) into a standalone executable:

```bash
# Bundle the dashboards project into a single binary
flapi pack --in examples/mcp-apps --out /tmp/flapi-dashboards

# Inspect the embedded bundle
/tmp/flapi-dashboards info

# Run the packaged binary (point data paths to embed:// or local files as needed)
/tmp/flapi-dashboards --port 8080
```

See [docs/guides/mcp-apps.md](../../docs/guides/mcp-apps.md) for the full MCP Apps, CSP, RBAC, and `ui-assets` renderer bundle guide.
