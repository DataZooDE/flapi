# Dashboards Contract (`dashboard:` Config & Planner Interface)

This document defines the versioned contract between **flAPI** and the external SQL dashboard planner/linter (for example, DuckDB extension scalar functions loaded in a connection's `init` or installed as an extension).

flAPI intentionally keeps SQL comment/pragma parsing and chart-role interpretation out of C++. DuckDB evaluates the SQL script inside the configured connection via two prepared scalar calls (`anofox_lint_dashboard(?)` and `anofox_plan_dashboard(?)`).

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

- **Describing resource (`flapi://dashboards/<id>`)**: listed in `resources/list` and readable via `resources/read` (`application/json`). Returns `{id, tabs, panels (name, title, subtitle, roles), vars (filtered by dashboard.vars), view_schema}`. Never exposes `setup_sql`, panel SQL, or query row data. Enforces `dashboard.allowed-roles`.
- **Execution tool (`dashboard_panel`)**: listed in `tools/list` whenever at least one dashboard is loaded. Accepts `{dashboard, panel, view?: {tab?, vars?, selection?}, page?: {limit?, offset?}}` (no raw SQL parameter). Executes on an isolated per-call DuckDB connection using `setup_sql`, typed `SET VARIABLE`, column redaction, and row cap; returns `structuredContent = {columns, rows, roles, title, subtitle, row_count, truncated}` preserving exact SQL column order.
