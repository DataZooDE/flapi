# Dashboards Contract (`dashboard:` Config & Planner Interface)

This document defines the versioned contract between **flAPI** and the external SQL dashboard planner/linter (for example, DuckDB extension scalar functions loaded in a connection's `init` or installed as an extension).

flAPI intentionally keeps SQL comment/pragma parsing and chart-role interpretation out of C++. DuckDB evaluates the SQL script on the shared DuckDB instance (holding serialised access for connections that require it) via two prepared scalar calls (`anofox_lint_dashboard(?)` and `anofox_plan_dashboard(?)`).

---

## 1. Discovery & YAML Configuration

flAPI discovers `dashboard:` YAML files automatically from two locations:

1. Under `template.path` (recursive scan alongside endpoints).
2. Under sibling `<base_path>/dashboards/` (recursive scan when present).

Endpoint YAMLs and dashboard YAMLs are disambiguated by top-level key: files with a top-level `dashboard:` block are routed to `DashboardLoader` and do not require REST `url-path` or `mcp-tool` keys (even when `template.strict-endpoint-keys: true`).

```yaml
dashboard:
  id: carrier-decision
  source: carrier-decision.sql        # Required: relative to YAML dir or base_path, remote URI, or embed://
  connection: [ncr]                   # Required: non-empty list of configured connection name(s)
  allowed-roles: [planner, viewer]    # Optional RBAC allow-list for resources/read & dashboard_panel
  vars: [route, strategy]             # Optional allow-list restricting exposed dashboard vars
  max-rows: 100                       # Optional per-panel row cap (defaults to 1000)
  timeout-s: 30                       # Optional per-execution timeout in seconds (1..3600, defaults to 30)
  redact-columns: [margin_secret]     # Optional columns redacted before returning rows
```

Reloading a dashboard YAML under `template.path` via `POST /api/v1/_config/endpoints/reload-file` or performing a full endpoint reload updates the dashboard snapshot atomically and emits `notifications/resources/list_changed` and `notifications/tools/list_changed`.

---

## 2. Lint Contract (`anofox_lint_dashboard`)

Invoked at startup, `--validate-config`, and hot reload as a single-parameter prepared query:

```sql
SELECT anofox_lint_dashboard(?) AS lint_json
```

Argument `$1` is the full UTF-8 text of the dashboard's `source` SQL script.

The function returns a JSON array (or `NULL`/empty string when clean) of findings:

```json
[
  {
    "severity": "warning",
    "panel": "panel_2",
    "message": "Unnamed panel without @title"
  },
  {
    "severity": "error",
    "panel": "broken_kpi",
    "message": "Missing SELECT statement after panel header"
  }
]
```

- `severity: "error"` aborts startup, fails `--validate-config` non-zero, and rejects hot reload with a message naming the dashboard id, `panel`, and `message`.
- `severity: "warning"` logs a structured warning and allows loading to continue.

---

## 3. Plan Contract (`anofox_plan_dashboard`)

Invoked after lint passes as a single-parameter prepared query:

```sql
SELECT anofox_plan_dashboard(?) AS plan_json
```

Argument `$1` is the full UTF-8 text of the dashboard's `source` SQL script.

The function returns a JSON object conforming to `version` `"1"` / `"1.x"`:

```json
{
  "version": "1",
  "setup_sql": "CREATE OR REPLACE TEMP VIEW shipments AS ...",
  "vars": [
    {
      "name": "route",
      "type": "string",
      "default": "ALL",
      "options": ["ALL", "EU-US", "US-APAC"]
    }
  ],
  "tabs": [
    {
      "id": "overview",
      "title": "Overview",
      "panels": [
        {
          "name": "carrier_scorecard",
          "title": "Carrier Scorecard",
          "subtitle": "On-time performance",
          "sql": "SELECT carrier, on_time_pct FROM shipments",
          "roles": {
            "carrier": "dimension",
            "on_time_pct": "measure"
          }
        }
      ]
    }
  ]
}
```

Unsupported major `version` strings fail loading with a clear version error.

---

## 4. MCP Exposure

- **Describing resource (`flapi://dashboards/<id>`)**: listed in `resources/list` and readable via `resources/read` (`application/json`). Returns `{id, tabs, panels (name, title, subtitle, kind when the plan has one, roles), vars (filtered by dashboard.vars), view_schema, model_context_schema}`. Never exposes `setup_sql`, panel SQL, or query row data. Enforces `dashboard.allowed-roles`.
  - **`view_schema`**: normalized stateless `{tab, vars, selection}` contract (`selection` allows `{panel?, column?, values?, range?}` and rejects unknown keys or oversized payloads > 4096 bytes with `-32602` / HTTP 400).
  - **`model_context_schema`**: canonical `ui/update-model-context` payload contract with `max_bytes` (4096) and required keys `{dashboard, view, visible_panels: [{name, title, headline?}]}`.
- **Interactive MCP App resource (`ui://flapi/dashboards/<id>`)**: listed in `resources/list` (`mimeType: "text/html;profile=mcp-app"`) only when the client negotiates MCP Apps (`capabilities.extensions["io.modelcontextprotocol/ui"].mimeTypes` includes `"text/html;profile=mcp-app"`). `resources/read` enforces `dashboard.allowed-roles`, returns an HTML shell wired for `ui/initialize`, `ui/notifications/tool-result`, `tools/call`, and `ui/update-model-context`, boots renderer assets from `<origin>/ui-assets/<version>/...`, and declares `_meta.ui.csp` (`resourceDomains` and `connectDomains` restricted strictly to flAPI's own origin).
- **Tools (`dashboard_panel`, `open_dashboard`, `set_dashboard_view`, `render_dashboard_view`)**:
  - **`dashboard_panel`**: listed in `tools/list` whenever at least one dashboard is loaded. Accepts `{dashboard, panel, view?: {tab?, vars?, selection?}, page?: {limit?, offset?}}` (no raw SQL parameter). Executes on an isolated per-call DuckDB connection using `setup_sql`, typed `SET VARIABLE`, column redaction, and row cap; returns `structuredContent = {columns, rows, roles, title, subtitle, row_count, truncated}` preserving exact SQL column order. Role keys starting with `__` are between planner and renderer: they are in the describing resource only, not in panel results.
  - **`open_dashboard(dashboard, view?)`**: validates RBAC + optional initial `view`, returns normalized `{dashboard, view, title, tabs}` in `structuredContent`, and attaches `_meta.ui.resourceUri: "ui://flapi/dashboards/<id>"` when the session negotiated MCP Apps.
  - **`set_dashboard_view(dashboard, view)`**: stateless view validator/normalizer returning `{dashboard, view: {tab, vars, selection}}` in `structuredContent` (plus `_meta.ui.resourceUri` when MCP Apps negotiated).
  - **`render_dashboard_view(dashboard, view?)`**: server-rendered SVG fallback for hosts that block `WebAssembly.compile`. Enforces `dashboard.allowed-roles` and restricted external-access policy on `setup_sql`, `script_sql`, and panel SQL (`-32603` / HTTP 500 on refusal), opens one configured connection with a shared timeout deadline, prepares and calls `SELECT anofox_render_dashboard_svg(?, ?, ?)`, sanitizes SVG via allowlist (`DashboardFallback::sanitizeSvg`), executes active-tab table panels on the same connection, and returns `{dashboard, view, tab, svg, table_panels}` in `structuredContent`.

---

## 5. UI Asset Bundle, Public Origin & Version Match (`dashboards.ui-assets-dir`, `dashboards.public-origin`)

Optional renderer assets (`manifest.json` with `{"version": "<ver>"}`, `app.js`, `renderer.wasm`, `theme.css`) can be configured under `dashboards.ui-assets-dir` in `flapi.yaml` (or placed in `<base_path>/ui-assets/`).

- At startup, `--validate-config`, and `flapi pack`, flAPI verifies `manifest.json` `"version"` matches `SELECT anofox_visualization_version()` (when defined in DuckDB) or each dashboard's `plan.version` (`anofox_plan_dashboard`); mismatches refuse startup and `--validate-config`.
- **`dashboards.public-origin`** (optional `http(s)://host[:port]`, no path/query/userinfo): pins the public origin used to construct `<origin>/ui-assets/<version>/...` asset URLs and `_meta.ui.csp` (`resourceDomains` / `connectDomains`) in `ui://flapi/dashboards/<id>` responses behind reverse proxies or CDNs. When unset, flAPI derives the origin from validated `Host`/scheme (honoring `http.trusted-proxies`).
- Assets are served read-only at `GET /ui-assets/<version>/<asset_path>` with strict path-traversal rejection, `Cache-Control: public, max-age=31536000, immutable`, `X-Content-Type-Options: nosniff`, `Content-Security-Policy: default-src 'none'; sandbox`, and `Access-Control-Allow-Origin: *` whatever `cors.allow-origins` and `cors.reject-disallowed-origins` say: an MCP host shows the app in a sandboxed frame whose `Origin` is `null`, which no allowlist can name.
- `flapi pack` bundles configured `ui-assets` and `dashboards/` into the single-binary archive so `/ui-assets/<version>/...`, `ui://`, `open_dashboard`, `set_dashboard_view`, `dashboard_panel`, and `render_dashboard_view` run directly from the packed executable.

---

## 6. Wasm-Blocked SVG Fallback (`anofox_render_dashboard_svg`)

When `WebAssembly.compile` fails at boot (or `window.__flapiForceWasmBlocked === true`), the `ui://flapi/dashboards/<id>` shell renders plain HTML controls (`button[data-tab-id]`, `select[data-var-name]` / `input[data-var-name]`), calls `render_dashboard_view`, renders sanitized `svg` into `#flapi-fallback-svg`, and renders `table_panels` as selectable plain HTML `<table>` elements inside `#flapi-fallback-tables`.

```sql
SELECT anofox_render_dashboard_svg(?, ?, ?) AS svg_out
```

- `$1`: full UTF-8 dashboard SQL script.
- `$2`: normalized active tab id (`VARCHAR`).
- `$3`: normalized view JSON (`VARCHAR`) plus `redact`, the dashboard's `redact-columns` (always there, `[]` when there are none): the renderer runs the panels' SQL itself, so it must leave those columns out of the picture. A renderer should refuse a view without the list, which a flAPI before this field sends. Executed after `setup_sql` and typed `SET VARIABLE` statements on an isolated connection.
