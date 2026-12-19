# Interactive MCP Apps & Dashboards (`dashboard:` & `ui://`)

**Goal:** expose interactive, SQL-backed dashboards over MCP Apps (`ui://flapi/dashboards/<id>`), with automatic server-rendered SVG fallback when a host blocks WebAssembly.

Instead of building a separate frontend service, declare a `dashboard:` YAML file pointing at a DuckDB SQL script. flAPI plans and lints the script at startup, serves data panels and describing resources over MCP, delivers a self-hosted HTML shell and static assets, and keeps chat and embedded UI views synchronized statelessly.

See [dashboards-contract.md](../spec/components/dashboards-contract.md) for the wire contract and [MCP_REFERENCE.md](../MCP_REFERENCE.md#7a-dashboards-dashboard-mcp-apps-ui--view-tools) for method-level schemas.

---

## Architecture & Discovery

flAPI discovers `dashboard:` YAML files from two locations:

1. Configured `template.path` (recursive scan alongside REST/MCP endpoint YAML files).
2. Sibling `<base_path>/dashboards/` directory.

Top-level `dashboard:` blocks are routed to `DashboardLoader` and do not require `url-path` or `mcp-tool` keys.

At startup, `--validate-config`, and endpoint reload, flAPI executes three prepared DuckDB planner/linter calls inside the dashboard's configured connection:

- `SELECT anofox_lint_dashboard(?) AS lint_json` — errors (`severity: "error"`) abort startup and `--validate-config`; warnings log without aborting.
- `SELECT anofox_plan_dashboard(?) AS plan_json` — extracts `version`, `title`, `setup_sql`, `tabs` (with `panels` having `name`, `title`, `subtitle`, optional `kind`/`type`/`viz`, `sql`, `roles`), and `vars` (`name`, `type`, `default`, `options`).
- `SELECT anofox_visualization_version()` (when defined) — checked against `manifest.json` `"version"` in the configured UI assets directory.

---

## Configuration

### Dashboard YAML

```yaml
dashboard:
  id: carrier-decision
  source: ./carrier-decision.sql        # SQL script passed to anofox_lint/plan/render_dashboard_*
  connection: warehouse                 # Connection name(s) defined in flapi.yaml
  allowed-roles: [planner, viewer]      # Optional RBAC allow-list across resources & all 4 dashboard tools
  vars: [route, strategy]               # Optional allow-list restricting exposed dashboard vars
  max-rows: 500                         # Optional per-panel row cap (defaults to 1000)
  redact-columns: [margin_secret]       # Optional columns redacted to "<redacted>" in rows
```

### Static UI Assets (`dashboards.ui-assets-dir`)

Point `flapi.yaml` at your renderer bundle (containing `manifest.json` with `{"version": "<ver>"}`, `app.js`, `renderer.wasm`, and `theme.css`), or place assets in `<base_path>/ui-assets/`:

```yaml
dashboards:
  ui-assets-dir: ./ui-assets
```

Assets are served read-only at `GET /ui-assets/<version>/<asset_path>` with path-traversal rejection, `Cache-Control: public, max-age=31536000, immutable`, and `X-Content-Type-Options: nosniff`.

### Single-Binary Packaging (`flapi pack`)

`flapi pack --in ./my-project --out ./flapi-dashboards` embeds both `dashboards/` and configured `ui-assets` into the self-contained binary while refusing secrets such as `.env`, `secrets/*`, `*.pem`, and `*.key` by default (`--exclude .env` omits dotenv files when needed). At runtime, `/ui-assets/<version>/...`, `flapi://dashboards/<id>`, `ui://flapi/dashboards/<id>`, and all four dashboard tools run directly from memory with no filesystem dependency.

---

## MCP Resources, Tools, and View Sync

| Surface | Availability | Behavior |
|---|---|---|
| `flapi://dashboards/<id>` | Always in `resources/list` | Describing JSON: `{id, tabs, panels (name, title, subtitle, roles), vars, view_schema, model_context_schema}`. Never exposes SQL or row data. |
| `ui://flapi/dashboards/<id>` | `resources/list` when client negotiates `io.modelcontextprotocol/ui` (`text/html;profile=mcp-app`) | Self-hosted HTML shell with strict self-origin `_meta.ui.csp` (`resourceDomains`, `connectDomains`). |
| `open_dashboard(dashboard, view?)` | `tools/list` | Validates RBAC + optional initial `view`; returns `{dashboard, view, title, tabs}` and `_meta.ui.resourceUri`. |
| `set_dashboard_view(dashboard, view)` | `tools/list` | Stateless `{tab, vars, selection}` validator/normalizer; emits normalized view + `_meta.ui.resourceUri`. |
| `dashboard_panel(dashboard, panel, view?, page?)` | `tools/list` | Runs panel SQL on an isolated DuckDB connection with `setup_sql`, typed `SET VARIABLE`, column redaction, and `max-rows`. |
| `render_dashboard_view(dashboard, view?)` | `tools/list` | Wasm-blocked fallback renderer returning sanitized SVG (`svg`) + pre-executed redacted `table_panels`. |

**Chat ↔ UI synchronization:**

1. **Chat → View:** When an agent calls `set_dashboard_view`, the host pushes `ui/notifications/tool-result` with `structuredContent.view` into the frame. The shell updates `state.view`, syncs controls, and refreshes active panels.
2. **View → Chat:** Changing a tab, variable control, or table selection inside the frame calls `set_dashboard_view`, refreshes panels, and emits `ui/update-model-context` constrained to `model_context_schema` (`max_bytes: 4096`).

---

## Wasm-Blocked Hosts & Server-Rendered SVG Fallback

Some MCP hosts apply strict CSP rules that forbid `WebAssembly.compile`. The `ui://flapi/dashboards/<id>` shell probes `WebAssembly.compile(new Uint8Array([0,97,115,109,1,0,0,0]))` at boot (and honors `window.__flapiForceWasmBlocked = true` for testing):

1. If WebAssembly is blocked, the shell switches automatically to **SVG fallback mode** inside `#flapi-dashboard-root`.
2. It builds plain HTML controls (`button[data-tab-id]` for tabs and `select[data-var-name]` / `input[data-var-name]` for vars).
3. It calls `render_dashboard_view` over `tools/call`. On the server, flAPI runs `SELECT anofox_render_dashboard_svg(?, ?, ?)` using prepared parameter binding after `setup_sql` and typed `SET VARIABLE`, sanitizes the returned SVG via `DashboardFallback::sanitizeSvg`, and executes any table panels separately via `DashboardExecutor::execute`.
4. Charts render into `#flapi-fallback-svg`; table panels render as selectable plain HTML `<table>` elements in `#flapi-fallback-tables` (never rasterized inside SVG) with `redact-columns` applied.
5. Control changes, table row selections, and `ui/notifications/tool-result` stay synchronized with `set_dashboard_view` and `ui/update-model-context`.

---

## Security Checklist

- **Zero raw SQL from clients:** `dashboard_panel`, `open_dashboard`, `set_dashboard_view`, and `render_dashboard_view` reject any `sql` key with JSON-RPC `-32602` (HTTP 400).
- **Strict view & variable validation:** Variable names must be valid SQL identifiers; values are validated against declared `options` and scalar types (`integer`, `number`, `boolean`, `string`) before typed `SET VARIABLE`. Selection objects reject unknown keys and payloads exceeding 4096 bytes.
- **Restricted external-access enforcement:** Both `setup_sql` and panel SQL are checked via `RefuseRestrictedTemplateStatements` under `external-access: restricted`.
- **RBAC everywhere:** `dashboard.allowed-roles` is enforced consistently across `resources/read`, `dashboard_panel`, `open_dashboard`, `set_dashboard_view`, and `render_dashboard_view` (HTTP 403 / `-32000` when unauthorized).
- **SVG XSS sanitization:** `DashboardFallback::sanitizeSvg` strips `<script>`, `<iframe>`, `<foreignObject>`, `<object>`, `<embed>`, `<applet>`, `<link>`, `<meta>`, `<base>`, `<form>`, all `on*=` handlers, and `javascript:` / `vbscript:` / `data:text/html` / `data:image/svg+xml` URIs in a fixed-point pass before sending `structuredContent.svg`.
- **No prompt injection / row data leakage in discovery:** `tools/list` descriptions and `flapi://dashboards/<id>` include only metadata (IDs, tab/panel titles, column roles, declared vars, schemas), never `setup_sql`, panel SQL, or query rows.
- **Strict CSP:** `ui://flapi/dashboards/<id>` returns `_meta.ui.csp` restricting `resourceDomains` and `connectDomains` strictly to flAPI's own origin.

---

## Per-Host Conformance Matrix

Automated CI runs `test/integration/test_dashboards_conformance.py` and `test/integration/test_dashboards_fallback.py` against the live built `flapi` binary (both unpacked and `flapi pack`ed) using a real Node.js `postMessage` host/DOM harness. Interactive third-party desktop/IDE clients are tracked for manual release sign-off:

| host | open | controls | chat -> view | view -> chat | fallback | date | host version |
|---|---|---|---|---|---|---|---|
| Automated CI Conformance Harness (Node + live `flapi` unpacked & packed) | pass | pass | pass | pass | pass | 2026-12-19 | CI automated harness |
| Claude desktop | manual pending | manual pending | manual pending | manual pending | manual pending | pending | - |
| claude.ai | manual pending | manual pending | manual pending | manual pending | manual pending | pending | - |
| ChatGPT desktop | manual pending | manual pending | manual pending | manual pending | manual pending | pending | - |
| ChatGPT web | manual pending | manual pending | manual pending | manual pending | manual pending | pending | - |
| VS Code | manual pending | manual pending | manual pending | manual pending | manual pending | pending | - |
| Goose | manual pending | manual pending | manual pending | manual pending | manual pending | pending | - |
