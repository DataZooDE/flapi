<p align="center">
  <img src="https://raw.githubusercontent.com/DataZooDE/flapi/main/docs/assets/logo.svg" alt="flAPI logo" width="84">
</p>

<h1 align="center">flAPI</h1>
<p align="center"><strong>Turn Enterprise Data into Guarded MCP Tools, Visuals via MCP Apps, and REST APIs — from one SQL + YAML contract.</strong></p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-BSL%201.1-blue.svg" alt="License: BSL 1.1"></a>
  <a href="https://duckdb.org"><img src="https://img.shields.io/badge/DuckDB-2.0.1-green.svg" alt="DuckDB 2.0.1"></a>
  <a href="https://github.com/DataZooDE/flapi/actions/workflows/build.yaml"><img src="https://github.com/DataZooDE/flapi/actions/workflows/build.yaml/badge.svg?branch=main" alt="Build"></a>
  <a href="https://pypi.org/project/flapi-io/"><img src="https://img.shields.io/pypi/v/flapi-io.svg?label=PyPI%20flapi-io" alt="PyPI flapi-io"></a>
  <a href="docs/MCP_REFERENCE.md"><img src="https://img.shields.io/badge/MCP-2026--07--28-orange.svg" alt="MCP 2026-07-28"></a>
</p>

<p align="center">
  <a href="https://flapi.io">Website (flapi.io)</a> ·
  <a href="docs/README.md">Docs</a> ·
  <a href="#-quick-start">Quick Start</a> ·
  <a href="#-connect-your-coding-agent">Coding Agents</a> ·
  <a href="deploy/README.md">One-Click &amp; OpenTofu</a> ·
  <a href="https://flapi.io/llms.txt">llms.txt</a>
</p>

**flAPI** (`DataZooDE/flapi`) is a declarative, C++20 MCP server and SQL-to-API framework with [DuckDB](https://duckdb.org/) 2.0.1 embedded inside. From one SQL template and YAML contract, the **`flapi`** server binary serves validated REST endpoints (with OpenAPI 3.0), role-guarded MCP tools, and interactive MCP App dashboards (`ui://`). It queries Parquet, CSV, Postgres, BigQuery, Snowflake, SAP ERP/BW (via [ERPL](https://github.com/DataZooDE/erpl)), Iceberg, Delta, S3/GCS/Azure, and 50+ DuckDB sources — backed by [DuckLake](https://ducklake.select) snapshot caching, OpenTelemetry tracing, and single-binary packaging. **`flapii`** is the companion management CLI, and **`flapi-io`** is the PyPI package carrying both `flapi` and `flapii`. flAPI is **source-available under BSL 1.1**, converting to **MPL 2.0** on each version's Change Date.

![flAPI overview: SQL + YAML to guarded MCP tools, visuals via MCP Apps, and REST APIs](https://raw.githubusercontent.com/DataZooDE/flapi/main/docs/assets/flapi-overview.png)

## 🚀 Quick Start

Requires [uv](https://docs.astral.sh/uv/) and network access: release archives and Docker images ship DuckDB extensions in `extensions/`, whereas the `flapi-io` PyPI package downloads them on first start. CI executes every block below against each build.

**1. Scaffold a project.** Creates `demo/` with `flapi.yaml`, a sample CSV, and a `/sample` endpoint with an `id` validator:

<!-- flapi: quickstart run -->
```bash
uvx --from flapi-io flapii project init demo
```

**2. Expose the same endpoint as an MCP tool.** Add three lines to `demo/sqls/sample.yaml`:

<!-- flapi: quickstart run -->
```bash
cat >> demo/sqls/sample.yaml <<'EOF'
mcp-tool:
  name: get_sample
  description: Look up sample products, optionally by id
EOF
```

**3. Start the server.** Runs on port `8080` (Ctrl+C to stop). It prints `MCP_UNAUTHENTICATED_TOOLS`, which is expected for a local demo; see [Authentication](docs/guides/authentication.md).

<!-- flapi: quickstart serve -->
```bash
uvx --from flapi-io flapi -c demo/flapi.yaml
```

**4. Call it from a second terminal — once over REST, once over Streamable HTTP MCP:**

<!-- flapi: quickstart try expect="Gadget" -->
```bash
curl -s 'http://localhost:8080/sample?id=2'
# {"data":[{"id":2,"name":"Gadget","category":"tools","price":19.5}],"next":"","total_count":1}
```

<!-- flapi: quickstart try expect="structuredContent" -->
```bash
curl -s http://localhost:8080/mcp -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"get_sample","arguments":{"id":2}}}'
# {"result":{...,"structuredContent":{"rows":[{"id":2,"name":"Gadget",...}],"row_count":1}}}
```

**What just happened:** One SQL template (`demo/sqls/sample.sql`) and YAML contract (`demo/sqls/sample.yaml`) served a paginated REST endpoint (`/sample`), OpenAPI 3.0 Swagger UI (`/doc`), and a typed MCP tool (`/mcp`, with `/mcp/jsonrpc` as an alias) on one port, sharing the same `int` validator.
**Next:** [Getting started](docs/guides/getting-started.md) connects your own data; [Authentication](docs/guides/authentication.md) locks down REST `auth:` and `mcp.auth` before deploying.

<details>
<summary>Watch the 30-second terminal demo</summary>

![flAPI terminal demo: one SQL template served as a REST endpoint and an MCP tool](https://raw.githubusercontent.com/DataZooDE/flapi/main/docs/promotion/assets/flapi-demo.gif)

</details>

## 🧭 One Config, Three Surfaces

One endpoint YAML file serves **REST** (`url-path`) and a **guarded MCP tool** (`mcp-tool`, alongside `mcp-resource` and `mcp-prompt`); a sibling `dashboards/*.yaml` file adds the third surface — interactive MCP Apps (`ui://`). REST `auth:` and MCP `mcp.auth` + `allowed-roles` are enforced separately so an unauthenticated MCP surface cannot bypass REST rules.

```yaml
# sqls/customers.yaml
url-path: /customers
mcp-tool:
  name: get_customers
  description: Look up customers by id or market segment (max 50 rows; phone redacted).
  allowed-roles: [analyst]           # enforced when mcp.auth.enabled is true
  response:
    max-rows: 50                     # stops query execution near the cap; sets truncated: true
    redact-columns: [c_phone]        # replaces values with "<redacted>" for MCP callers
  rate-limit:
    max: 30
    interval: 60

request:
  - field-name: id
    field-in: query
    required: false
    validators:
      - type: int
        min: 1

template-source: customers.sql
connection: [customers-parquet]

auth:                                # guards REST only
  enabled: true
  type: basic
  users:
    - username: analyst
      # PBKDF2 hash; list ANALYST_PASSWORD in template.environment-whitelist
      password: '{{env.ANALYST_PASSWORD}}'
      roles: [analyst]
```

```sql
-- sqls/customers.sql (no LIMIT: GET pagination owns ?limit= and ?offset=, 100 rows/page)
SELECT c_custkey, c_name, c_mktsegment, c_acctbal, c_phone
FROM read_parquet('{{{ conn.path }}}')
WHERE 1=1
{{#params.id}}
  AND c_custkey = {{ params.id }}
{{/params.id}}
ORDER BY c_custkey
```

The third surface is **interactive visuals via MCP Apps**: declare a `dashboard:` YAML file pointing at a DuckDB SQL script, and flAPI exposes an interactive `ui://flapi/dashboards/<id>` app alongside `flapi://dashboards/<id>` metadata and stateless chat ↔ UI view sync. When a host blocks WebAssembly, flAPI automatically falls back to server-rendered SVG charts and plain HTML tables. Dashboards use the optional [`anofox-visualization`](https://github.com/DataZooDE/anofox-visualization) DuckDB extension (loaded via `duckdb.default-extensions` or bundled with `flapi pack --with-extensions`; [`examples/mcp-apps/`](examples/mcp-apps/README.md) ships offline macros to test without installing it).

```yaml
# dashboards/sales_overview.yaml -> ui://flapi/dashboards/sales_overview
dashboard:
  id: sales_overview
  source: sales_overview.sql
  connection: [customers-parquet]
  allowed-roles: [analyst, admin]
  vars: [segment, min_balance]
  max-rows: 500
  timeout-s: 15
  redact-columns: [c_phone]
```

Endpoints also support write operations (`POST`/`PUT`/`PATCH`/`DELETE`) with `RETURNING` rows and cache invalidation, OpenAPI 3.0 at `/doc.yaml` + Swagger UI at `/doc`, and remote config trees (`flapi -c s3://bucket/flapi.yaml`, `gs://`, `az://`, `https://`). See [REST endpoints](docs/guides/rest-endpoints.md), [MCP tools](docs/guides/mcp-tools.md), and [Dashboards as MCP Apps](docs/guides/mcp-apps.md).

## 🔄 Declarative Workflow ("If You Know dbt…")

dbt brought Git, SQL-first authoring, and CI validation to batch transformations. flAPI applies that same workflow to live data serving:

1. **Declare in Git:** Keep `flapi.yaml`, `sqls/*.yaml`, `sqls/*.sql`, and `dashboards/*.yaml` in one repository. Share auth/rate-limit blocks via `{{include:...}}` and bind environments with whitelisted `{{env.*}}` variables.
2. **Validate & test:** `flapi -c flapi.yaml --validate-config` checks YAML keys, env whitelists, routes, and dashboard scripts; `flapii templates expand` and `flapii templates test` dry-run SQL against DuckDB with sample parameters.
3. **Hot-reload live:** `flapii endpoints reload` publishes an atomic copy-on-write endpoint snapshot (in-flight requests finish cleanly) and pushes `notifications/tools/list_changed` over SSE to connected MCP clients.
4. **Pack & operate:** Ship one reproducible executable with `flapi pack --with-extensions` or a container, monitored via `/health`, `flapii metrics`, and OpenTelemetry traces.

**dbt → flAPI at a glance:** `dbt_project.yml` → `flapi.yaml` · `models/*.sql` + `schema.yml` → `sqls/*.sql` + `sqls/*.yaml` · `dbt compile` / `dbt test` → `flapi --validate-config` & `flapii templates test` · `materialized="incremental"` → `cache:` with `cursor` & `primary-key`.

| Approach | Best for | Trade-off |
|---|---|---|
| **Hand-written FastAPI / backend** | Arbitrary application logic & non-SQL workflows | Backend code, validation, auth, and MCP boilerplate to maintain |
| **dbt** | Versioned batch transformations in a warehouse | Not a live REST, MCP tool, or interactive dashboard serving layer |
| **Direct agent-to-warehouse** | Ad-hoc, strictly real-time analytical queries | Exposes warehouse concurrency, latency, and per-scan cost to agent loops |
| **flAPI** | Declarative, governed REST + MCP + dashboard serving | SQL/YAML contract; cached endpoints trade real-time freshness for speed |

## ⚡ Why DuckLake Between AI Agents and Your Warehouse

Analytical cloud warehouses are built for large batch scans, not hundreds of repeated single-record lookups from AI agents and dashboards. flAPI puts a local [DuckLake](https://ducklake.select) snapshot table in between: a scheduled populate query synchronizes data from your warehouse or ERP, and every REST or MCP call reads local Parquet files in milliseconds with **no cache-miss fan-out on the request path**.

**Honest assumptions & trade-offs:** Cost and latency savings scale with read repetition relative to refresh frequency — for example, when an agent fleet runs thousands of lookups per day against slowly changing reference or account-health tables, refreshing a snapshot hourly avoids repeating warehouse scans on every tool call. Freshness follows your refresh cadence (plus on-demand `flapii cache refresh <path>` or write-through invalidation). flAPI **complements** your warehouse rather than replacing it: omit `cache:` when a query needs live transactional reads.

```yaml
cache:
  enabled: true
  table: customers_cache
  # Mode inferred: Full (none) | Append (cursor) | Merge (cursor + primary-key)
  schedule: 6h
  primary-key: [c_custkey]
  cursor:
    column: updated_at
    type: timestamp
  template-file: customers_cache.sql
```

Supports snapshots, time travel, retention/GC (`flapii cache gc`), one-shot CI/cron builds (`flapi cache refresh -c flapi.yaml --all`), and **prebuilt caches with read-only replicas** for scale-to-zero platforms. See [Caching guide](docs/guides/caching.md) and [Serverless guide](docs/guides/serverless.md).

## 🤖 Connect Your Coding Agent

flAPI serves **Streamable HTTP MCP** at `http://localhost:8080/mcp` (alias `/mcp/jsonrpc`), supporting MCP `2026-07-28` (async Tasks, typed `structuredContent`, OAuth discovery, SSE `listChanged`) and legacy `initialize` clients on the same endpoint. Start with `--config-service` and pass `X-Config-Token` so your coding agent can also inspect schemas, test templates, and hot-reload endpoints live.

| Client | MCP setup (Streamable HTTP) | flAPI skills & automation |
|---|---|---|
| **Claude Code** | `claude mcp add --transport http flapi http://localhost:8080/mcp` | Official plugin: `/plugin marketplace add DataZooDE/flapi` then `/plugin install flapi@flapi` (**10 skills**, **7 slash commands**, `.mcp.json`, and validate-and-reload hook; local test: `claude --plugin-dir ./plugins/flapi`) |
| **OpenAI Codex** | Add `[mcp_servers.flapi]` with `url = "http://localhost:8080/mcp"` to `~/.codex/config.toml` | Copy [`plugins/flapi/skills/flapi-*`](plugins/flapi/skills/) into `.agents/skills/` (auto-discovered) |
| **Google Antigravity (`agy`)** | Add `"flapi": {"url": "http://localhost:8080/mcp"}` under `mcpServers` in `~/.gemini/config/mcp_config.json` | Copy [`plugins/flapi/skills/flapi-*`](plugins/flapi/skills/) into `.agents/skills/` or `~/.gemini/config/skills/` |
| **Generic MCP client** (Cursor, VS Code, Python SDK) | `{"mcpServers":{"flapi":{"url":"http://localhost:8080/mcp"}}}` (stdio-only clients: bridge with [`mcp-remote`](https://www.npmjs.com/package/mcp-remote)) | — |

The Claude Code plugin covers the full lifecycle across **10 skills** (`flapi-setup`, `flapi-rest`, `flapi-mcp`, `flapi-auth`, `flapi-testing`, `flapi-live-config`, `flapi-cache-design`, `flapi-cache-tuning`, `flapi-deploy`, `flapi-operate`) and **7 slash commands** (`/flapi:init`, `/flapi:new-endpoint`, `/flapi:add-cache`, `/flapi:auth-setup`, `/flapi:deploy-check`, `/flapi:diagnose`, `/flapi:metrics`). See [Using flAPI with Claude Code](docs/guides/claude-code.md) and [Creating MCP tools](docs/guides/mcp-tools.md).

## 🧩 Real-World Recipes & Ecosystem

Because DuckDB runs in-process, flAPI pairs directly with DataZoo's analytical DuckDB extensions and maintained project recipes:

| Domain | Extension / Technology | What you can expose as MCP / REST / Dashboard | Start here |
|---|---|---|---|
| **SAP ERP & BW** | [ERPL](https://github.com/DataZooDE/erpl) | Live or cached SAP tables, RFC/BAPI/ODP extracts, and shortage lookups | [`examples/sqls/sap/`](examples/sqls/sap/) |
| **Interactive Dashboards** | [`anofox-visualization`](https://github.com/DataZooDE/anofox-visualization) | Multi-tab SQL dashboards via MCP Apps (`ui://`) with Wasm + SVG fallback | [`examples/mcp-apps/`](examples/mcp-apps/README.md) |
| **Time-Series Forecasting** | [`anofox-forecast`](https://github.com/DataZooDE/anofox-forecast) | In-SQL demand, inventory-shortage, and revenue forecast tools | [Data sources](docs/guides/data-sources.md) |
| **Mathematical Optimization** | [`anofox-optimize`](https://github.com/DataZooDE/anofox-optimize) | LP/MIP replenishment, allocation, and scheduling tools directly in SQL | [Data sources](docs/guides/data-sources.md) |
| **Statistical Modeling** | [`anofox-statistics`](https://github.com/DataZooDE/anofox-statistics) | Regression, anomaly scoring, and hypothesis testing over warehouse data | [Data sources](docs/guides/data-sources.md) |
| **Snapshot Caching** | [DuckLake](https://ducklake.select) | Versioned Parquet lakehouse caches with incremental merge & time travel | [Caching guide](docs/guides/caching.md) |
| **Hardened REST, CRUD & C++** | Built-in DuckDB 2.0.1 | Northwind CRUD + POST search, JWT/OIDC hardened config, S3/GCS/Azure, C++ host | [`examples/README.md`](examples/README.md) · [`examples/flapi-hardened.yaml`](examples/flapi-hardened.yaml) · [`examples/embed_host/`](examples/embed_host/main.cpp) |

## 📦 Install & Deploy Anywhere

**PyPI (`flapi-io`):** carries both `flapi` and `flapii` (downloads DuckDB extensions on first start due to PyPI's 100 MB wheel limit):

```bash
uvx --from flapi-io flapi --version     # run without installing
pip install flapi-io                    # install `flapi` (server) and `flapii` (CLI)
```

**Release binaries:** [GitHub Releases](https://github.com/DataZooDE/flapi/releases) provides Linux (amd64, arm64), macOS (arm64), and Windows (amd64) archives containing `flapi` and its `extensions/` directory so it starts offline. Keep both together.

**Docker:** `:latest` / `:v<version>` ship default extensions; `:v26.12.20-runtime` (and `:main-runtime`) also ship `bigquery`. Port `8080` serves REST and MCP:

```bash
docker pull ghcr.io/datazoode/flapi:latest
docker run --rm -p 8080:8080 -v "$PWD/demo:/config" ghcr.io/datazoode/flapi -c /config/flapi.yaml
```

**One-Click Deploy & OpenTofu / Terraform (`>= 1.6`):** Deploy the starter config in one click (tracks `main`), or compose any of the **6 OpenTofu / Terraform modules** (Google Cloud Run, AWS ECS Fargate, Azure Container Apps, Hetzner Cloud, Kubernetes, Fly.io) in [`deploy/README.md`](deploy/README.md) — all sharing one variable/output contract (`endpoint_url`, `health_live_url`, `mcp_url`) with `FLAPI_EXTENSIONS_OFFLINE=1` and `FLAPI_EXTERNAL_ACCESS_FLOOR=restricted` by default.

[![Run on Google Cloud](https://deploy.cloud.run/button.svg)](https://deploy.cloud.run/?git_repo=https://github.com/DataZooDE/flapi&revision=main&dir=deploy/one-click/cloud-run) [![Deploy to Azure](https://aka.ms/deploytoazurebutton)](https://portal.azure.com/#create/Microsoft.Template/uri/https%3A%2F%2Fraw.githubusercontent.com%2FDataZooDE%2Fflapi%2Fmain%2Fdeploy%2Fone-click%2Fazure%2Fazuredeploy.json)

**Self-packaging (`flapi pack`):** Fold configs, SQL templates, dashboards, `embed://` data, and host DuckDB extensions into one reproducible (`SOURCE_DATE_EPOCH`) binary — then `scp` is the whole deploy. Refuses `*.env`, `.env.*`, `secrets/*`, `*.pem`, `*.key`, and symlinks. See [Self-packaging](docs/guides/self-packaging.md).

```bash
flapi pack --in ./demo --out flapi-prod --with-extensions
```

**C++ Embedding (`flapi::Embedder`):** Link `flapi-lib` to run flAPI's REST and MCP server inside your own C++ process on your host's `duckdb::DuckDB` instance — with custom Crow routes, host-owned MCP authorization (`authorize_mcp_call`), listing filters, async task hooks, audit callbacks, and atomic `reloadEndpoints()`. See [Embedding flAPI in C++](docs/guides/embedding.md).

## 🔐 Security, Observability & FAQ

- **Injection defense & runtime boundary:** Request validators reject invalid inputs (`400`) before SQL runs; bare typed `{{ params.x }}` outside Mustache sections compiles to a DuckDB `?` prepared parameter; `--external-access-floor restricted` (`FLAPI_EXTERNAL_ACCESS_FLOOR`) blocks templates from reading arbitrary files, buckets, or hosts; `template.strict-endpoint-keys: true` turns unknown endpoint keys into load errors.
- **Auth, roles & secrets:** Separate REST `auth:` and `mcp.auth` supporting Basic (PBKDF2 hashes), Bearer/JWT, and OIDC (`ES256`, `ES384`, `RS256` JWKS); per-tool `allowed-roles`, `response.max-rows`, `redact-columns`, per-tool rate limits, and prompt-injection scanning on descriptions; AWS Secrets Manager user lists with `refresh:` rotation and whitelisted `{{env.*}}`.
- **Observability:** OpenTelemetry spans (joined to MCP callers via SEP-414 trace context), server-minted `request_id` on every response and log line, JSONL audit logs, `flapii metrics`, `/health/live` (liveness) and `/health` (readiness), and `log-http-requests` for debugging DuckDB HTTP calls. See [Authentication](docs/guides/authentication.md) and [Observability](docs/guides/observability.md).

### FAQ

- **When should I not use flAPI?** When you need arbitrary imperative application logic, complex multi-service workflows, or high-concurrency OLTP transactions — a hand-written service (FastAPI, Go, Node) fits better. Use flAPI when the contract is governed SQL data serving.
- **Is flAPI open source?** flAPI is **source-available under BSL 1.1**: free for internal production use, modification, and development; offering flAPI as a hosted service or embedding it in a third-party product requires a commercial license. Each version converts to **MPL 2.0** on its Change Date ([LICENSE](LICENSE)).
- **How does SQL injection protection work?** Defense in depth: validators enforce types, ranges, enums, and regexes before SQL runs, and bare typed `{{ params.x }}` placeholders outside `{{#…}}` sections bind as DuckDB `?` prepared-statement parameters. Inside conditional sections, validators are the primary defense ([Writing SQL templates](docs/guides/sql-templates.md)).
- **How fresh is DuckLake cache data?** Every read hits the latest committed snapshot immediately; freshness follows `cache.schedule`, `flapii cache refresh <path>`, write-through (`invalidate-on-write` / `refresh-on-write`), or scheduled jobs (`flapi cache refresh -c flapi.yaml --all`). Omit `cache:` for live queries.
- **Can I embed flAPI in my own C++ product?** Yes — link `flapi-lib` and construct `flapi::Embedder` on your host's `duckdb::DuckDB` instance ([Embedding guide](docs/guides/embedding.md)). Commercial embedding in third-party products requires a license ([contact@data-zoo.de](mailto:contact@data-zoo.de)).

## 📚 Documentation

Start at the **[documentation index](docs/README.md)** (or **[flapi.io/llms.txt](https://flapi.io/llms.txt)** for LLM/agent ingestion).

| Guides | Reference |
|---|---|
| [Getting started](docs/guides/getting-started.md) · [REST endpoints](docs/guides/rest-endpoints.md) · [SQL templates](docs/guides/sql-templates.md) | [Configuration reference](docs/CONFIG_REFERENCE.md) |
| [Data sources](docs/guides/data-sources.md) · [Cloud storage](docs/guides/cloud-storage.md) · [YAML includes](docs/guides/yaml-includes.md) | [CLI reference](docs/CLI_REFERENCE.md) (`pack`, `cache`, `extensions`, …) |
| [MCP tools](docs/guides/mcp-tools.md) · [MCP Apps & Dashboards](docs/guides/mcp-apps.md) · [Claude Code](docs/guides/claude-code.md) | [MCP reference](docs/MCP_REFERENCE.md) |
| [DuckLake caching](docs/guides/caching.md) · [Authentication](docs/guides/authentication.md) · [Observability](docs/guides/observability.md) | [Config Service API](docs/CONFIG_SERVICE_API_REFERENCE.md) · [Observability spec](docs/OBSERVABILITY.md) |
| [Self-packaging](docs/guides/self-packaging.md) · [Serverless](docs/guides/serverless.md) · [C++ Embedding](docs/guides/embedding.md) · [CLI guide](docs/guides/cli.md) | [Architecture & design](docs/spec/ARCHITECTURE.md) · [Changelog](CHANGELOG.md) |

### MCP Registry

flAPI is listed in the official [MCP Registry](https://registry.modelcontextprotocol.io) under the name below (also the registry's PyPI ownership marker):

mcp-name: io.github.datazoode/flapi

## 🏭 Building from Source

flAPI is C++20 with DuckDB v2.0.1 as a git submodule (see [`build.yaml`](.github/workflows/build.yaml) for every platform). On Ubuntu, install build dependencies (`build-essential cmake ninja-build git curl zip unzip pkg-config autoconf libssl-dev`) and bootstrap [vcpkg](https://vcpkg.io) with `VCPKG_ROOT` set:

```bash
git clone --recurse-submodules https://github.com/DataZooDE/flapi.git
cd flapi
make release            # build/release/flapi
make test               # C++ unit tests
```

## 📊 Telemetry

flAPI sends anonymous, aggregate usage events (`server_started`, `$exception`, and at most once per minute per route/status a count with durations) — never request paths, query data, SQL, credentials, or personal information. [TELEMETRY.md](TELEMETRY.md) lists every property. Opt out via any one of:

```bash
flapi --no-telemetry -c flapi.yaml   # CLI flag
export DATAZOO_DISABLE_TELEMETRY=1   # or FLAPI_NO_TELEMETRY=1
```

```yaml
telemetry:          # flapi.yaml
  enabled: false
```

## 📄 License

**Business Source License 1.1 (BSL 1.1)** — Free for internal production use, modification, and development; commercial license required to offer flAPI as a hosted service or embed it in a third-party product ([contact@data-zoo.de](mailto:contact@data-zoo.de)). Converts to **MPL 2.0** on each version's Change Date ([LICENSE](LICENSE)). Licensor: DataZoo GmbH.

## 🤝 Contributing

We welcome issues and pull requests ([GitHub Issues](https://github.com/DataZooDE/flapi/issues)). Working in this repo? Start with [CLAUDE.md](CLAUDE.md) (code layout, conventions, and test targets), [docs/README.md](docs/README.md), and `flapi --validate-config`.

## 📞 Support

- **Documentation:** [docs/](docs/README.md) · [flapi.io](https://flapi.io) · [llms.txt](https://flapi.io/llms.txt)
- **Issues:** [GitHub Issues](https://github.com/DataZooDE/flapi/issues)
- **Commercial support and licensing:** [contact@data-zoo.de](mailto:contact@data-zoo.de)

## 🎓 Citation

```bibtex
@software{flapi,
  title  = {flAPI: SQL to Guarded MCP Tools, MCP Apps, and REST APIs},
  author = {Joachim Rosskopf and DataZoo GmbH},
  year   = {2026},
  url    = {https://github.com/DataZooDE/flapi}
}
```

## 🏆 Acknowledgments

Built on [DuckDB](https://duckdb.org), [DuckLake](https://ducklake.select), [Crow](https://github.com/CrowCpp/Crow), [yaml-cpp](https://github.com/jbeder/yaml-cpp), [jwt-cpp](https://github.com/Thalhammer/jwt-cpp), [OpenTelemetry C++](https://github.com/open-telemetry/opentelemetry-cpp), and the [Model Context Protocol](https://modelcontextprotocol.io).

---

## Feedback

If flAPI misbehaves, [open an issue](https://github.com/DataZooDE/flapi/issues) with your config and the server log lines matching the `request_id` returned on a `500`. If it saved you time, a star on the repo helps others find it. Interactive starts print a once-a-day banner; silence it with `DATAZOO_NO_BANNER=1`.
