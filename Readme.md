<p align="center">
  <img src="https://raw.githubusercontent.com/DataZooDE/flapi/main/docs/assets/logo.svg" alt="flAPI logo" width="84">
</p>

<h1 align="center">flAPI</h1>
<p align="center"><strong>Turn SQL + YAML into Guarded MCP Tools, Visuals via MCP Apps, and REST APIs.</strong></p>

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
  <a href="#quick-start">Quick Start</a> ·
  <a href="#connect-your-coding-agent">Coding Agents</a> ·
  <a href="deploy/README.md">Deploy</a> ·
  <a href="https://flapi.io/llms.txt">llms.txt</a>
</p>

**flAPI** is a declarative C++20 MCP server and SQL-to-API framework with [DuckDB](https://duckdb.org/) 2.0.1 embedded inside. From one SQL template and YAML contract, `flapi` serves validated REST APIs (OpenAPI 3.0), role-guarded MCP tools, and interactive MCP App dashboards (`ui://`) over Parquet, Postgres, BigQuery, Snowflake, SAP (via [ERPL](https://github.com/DataZooDE/erpl)), Iceberg, Delta, S3/GCS/Azure, and 50+ DuckDB sources.

![flAPI overview: SQL + YAML to guarded MCP tools, visuals via MCP Apps, and REST APIs](https://raw.githubusercontent.com/DataZooDE/flapi/main/docs/assets/flapi-overview.png)

## Quick Start

Requires [uv](https://docs.astral.sh/uv/) (or use [Docker / offline release binaries](#install-and-deploy)).

**1. Scaffold a project** with the `flapii` CLI:

<!-- flapi: quickstart run -->
```bash
uvx --from flapi-io flapii project init demo
```

**2. Expose the same endpoint as an MCP tool:**

<!-- flapi: quickstart run -->
```bash
cat >> demo/sqls/sample.yaml <<'EOF'
mcp-tool:
  name: get_sample
  description: Look up sample products, optionally by id
EOF
```

**3. Start the server** on port `8080`:

<!-- flapi: quickstart serve -->
```bash
uvx --from flapi-io flapi -c demo/flapi.yaml
```

**4. Call it over REST and Streamable HTTP MCP** from a second terminal:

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

One SQL + YAML contract now serves paginated REST (`/sample`), Swagger UI (`/doc`), and MCP (`/mcp`) with shared validation. Next: [Getting started](docs/guides/getting-started.md) · [Authentication](docs/guides/authentication.md).

<details>
<summary>Watch the 30-second terminal demo</summary>

![flAPI terminal demo: one SQL template served as a REST endpoint and an MCP tool](https://raw.githubusercontent.com/DataZooDE/flapi/main/docs/promotion/assets/flapi-demo.gif)

</details>

## Connect Your Coding Agent

flAPI serves **Streamable HTTP MCP** at `http://localhost:8080/mcp` (MCP `2026-07-28` and legacy clients). For live schema inspection and hot-reload during development, start with `--config-service` and a privileged `X-Config-Token`.

| Client | MCP setup (Streamable HTTP) | Skills & plugin |
|---|---|---|
| **Claude Code** | `claude mcp add --transport http flapi http://localhost:8080/mcp` | `/plugin marketplace add DataZooDE/flapi` → `/plugin install flapi@flapi` (10 skills, 7 commands, auto-reload hook — [guide](docs/guides/claude-code.md)) |
| **Cursor / Generic MCP** | `{"mcpServers":{"flapi":{"url":"http://localhost:8080/mcp"}}}` (VS Code `.vscode/mcp.json`: use `"servers"`; stdio: [`mcp-remote`](https://www.npmjs.com/package/mcp-remote)) | — |
| **OpenAI Codex** | Add `[mcp_servers.flapi]` with `url = "http://localhost:8080/mcp"` to `~/.codex/config.toml` | Copy [`plugins/flapi/skills/flapi-*`](plugins/flapi/skills/) to `.agents/skills/` |
| **Google Antigravity (`agy`)** | Add `"flapi": {"url": "http://localhost:8080/mcp"}` to `mcpServers` in `~/.gemini/config/mcp_config.json` | Copy [`plugins/flapi/skills/flapi-*`](plugins/flapi/skills/) to `.agents/skills/` |

## One SQL + YAML Contract

One endpoint YAML pairs a SQL template with validation, REST routing, and MCP guardrails. REST `auth:` and MCP `mcp.auth` are enforced separately ([Authentication](docs/guides/authentication.md)) so an unauthenticated MCP surface cannot bypass REST rules.

```yaml
# sqls/customers.yaml
url-path: /customers
mcp-tool:
  name: get_customers
  description: Look up customers by id (max 50 rows; phone redacted).
  allowed-roles: [analyst]         # enforced when mcp.auth.enabled is true
  response:
    max-rows: 50
    redact-columns: [c_phone]
  rate-limit: { max: 30, interval: 60 }
request:
  - field-name: id
    field-in: query
    required: false
    validators: [{ type: int, min: 1 }]
template-source: customers.sql
connection: [customers-parquet]
```

```sql
-- sqls/customers.sql
SELECT c_custkey, c_name, c_mktsegment, c_acctbal, c_phone
FROM read_parquet('{{{ conn.path }}}')
WHERE 1=1
{{#params.id}}
  AND c_custkey = {{ params.id }}
{{/params.id}}
ORDER BY c_custkey
```

- **Visuals via MCP Apps (`ui://`):** A sibling `dashboards/*.yaml` + DuckDB SQL script (using optional [`anofox-visualization`](https://github.com/DataZooDE/anofox-visualization)) serves interactive dashboards with automatic SVG/HTML fallback when hosts block WebAssembly ([guide](docs/guides/mcp-apps.md) · [examples](examples/mcp-apps/README.md)).
- **Git-first workflow (like dbt for live serving):** Keep `flapi.yaml` and `sqls/*.{sql,yaml}` in Git; validate with `flapi --validate-config`, dry-run SQL with `flapii templates test`, and hot-reload atomically with `flapii endpoints reload`.
- **Also built in:** Write endpoints (`POST`/`PUT`/`PATCH`/`DELETE` with `RETURNING`), OpenAPI 3.0 (`/doc.yaml`), and remote configs (`s3://`, `gs://`, `az://`, `https://`) — see [REST endpoints](docs/guides/rest-endpoints.md), [MCP tools](docs/guides/mcp-tools.md), and [Cloud storage](docs/guides/cloud-storage.md).

## Caching

Cloud warehouses are built for batch scans, not repeated single-record lookups from AI agents. flAPI copies the data into a local DuckDB table on a schedule, so every REST and MCP read hits local disk in milliseconds with zero request-path cache-miss fan-out. A `cache:` block on the endpoint is all it takes.

```yaml
cache:
  enabled: true
  table: customers_cache           # mode inferred: Full | Append (cursor) | Merge (cursor + primary-key)
  schedule: 6h
  primary-key: [c_custkey]
  cursor: { column: updated_at, type: timestamp }
  template-file: customers_cache.sql
```

Cache tables live in `./flapi_cache.db` by default. Set `cache.backend: ducklake` in `flapi.yaml` to keep them in [DuckLake](https://ducklake.select) instead, when several instances share one cache or you need time travel.

**Trade-offs:** Cached endpoints are as fresh as your schedule (plus on-demand `flapii cache refresh <path>` and write-through refresh). Omit `cache:` for live reads ([Caching](docs/guides/caching.md) · [Serverless](docs/guides/serverless.md)).

**When not to use flAPI:** Use a hand-written service (FastAPI, Go, Node) for arbitrary imperative logic or high-concurrency OLTP.

## Security and Observability

- **Auth:** Per-surface auth (OIDC/JWKS, Bearer/JWT, Basic PBKDF2, AWS Secrets Manager rotation) and whitelisted `{{env.*}}`.
- **SQL injection:** Validators reject invalid inputs (`400`) before SQL runs; bare typed `{{ params.x }}` outside Mustache sections binds as a DuckDB `?` prepared parameter (inside `{{#…}}` sections, validators and quoting are the defense).
- **Isolation & hardening:** One `flapi` process shares one DuckDB instance and credential scope — run separate processes per tenant/secret boundary, and start hardened deployments from [`examples/flapi-hardened.yaml`](examples/flapi-hardened.yaml) (`--external-access-floor restricted`, strict endpoint keys).
- **Observability:** OpenTelemetry spans (with MCP trace correlation), server-minted `request_id`, JSONL audit logs, `flapii metrics`, `/health/live`, and `/health` ([Authentication](docs/guides/authentication.md) · [Security architecture](docs/spec/components/security.md) · [Observability](docs/guides/observability.md)).

## Install and Deploy

**PyPI (`flapi-io`)** carries both `flapi` (server) and `flapii` (CLI); it downloads DuckDB extensions on first start:

```bash
uvx --from flapi-io flapi --version
pip install flapi-io
```

**Docker:** `:latest` / `:v<version>` ship default extensions; `:v<version>-runtime` (and `:main-runtime`) also ship `bigquery`:

```bash
docker run --rm -p 8080:8080 -v "$PWD/demo:/config" ghcr.io/datazoode/flapi -c /config/flapi.yaml
```

- **Offline release binaries:** [GitHub Releases](https://github.com/DataZooDE/flapi/releases) provides Linux, macOS, and Windows archives with `extensions/` bundled.
- **Self-packaging (`flapi pack`):** Bundles config, SQL, dashboards, `embed://` data, and host extensions into one reproducible binary (refuses secret files; [guide](docs/guides/self-packaging.md)): `flapi pack --in ./demo --out flapi-prod --with-extensions`.
- **C++ embedding:** Link `flapi-lib` to run `flapi::Embedder` on your host's `duckdb::DuckDB` instance ([guide](docs/guides/embedding.md) · [example](examples/embed_host/main.cpp)).
- **Cloud deploy:** Launch the starter config with one click or use the 6 OpenTofu / Terraform modules (Cloud Run, AWS ECS Fargate, Azure Container Apps, Hetzner, Kubernetes, Fly.io) in [`deploy/README.md`](deploy/README.md) (hardened defaults: offline extensions, restricted external access).

[![Run on Google Cloud](https://deploy.cloud.run/button.svg)](https://deploy.cloud.run/?git_repo=https://github.com/DataZooDE/flapi&revision=main&dir=deploy/one-click/cloud-run) [![Deploy to Azure](https://aka.ms/deploytoazurebutton)](https://portal.azure.com/#create/Microsoft.Template/uri/https%3A%2F%2Fraw.githubusercontent.com%2FDataZooDE%2Fflapi%2Fmain%2Fdeploy%2Fone-click%2Fazure%2Fazuredeploy.json)

<details>
<summary>Build from source (C++20 + DuckDB submodule)</summary>

Install platform dependencies and [vcpkg](https://vcpkg.io) with `VCPKG_ROOT` set (see [`build.yaml`](.github/workflows/build.yaml) for every platform), then:

```bash
git clone --recurse-submodules https://github.com/DataZooDE/flapi.git && cd flapi
make release            # build/release/flapi
make test               # C++ unit tests
```

</details>

## Documentation and Ecosystem

Pair flAPI with DataZoo DuckDB extensions and examples: [ERPL](https://github.com/DataZooDE/erpl) (SAP ERP/BW, [`examples/sqls/sap/`](examples/sqls/sap/)), [`anofox-forecast`](https://github.com/DataZooDE/anofox-forecast), [`anofox-optimize`](https://github.com/DataZooDE/anofox-optimize), [`anofox-statistics`](https://github.com/DataZooDE/anofox-statistics), and [`examples/README.md`](examples/README.md).

Start at the **[documentation index](docs/README.md)** (or **[flapi.io/llms.txt](https://flapi.io/llms.txt)** for LLM/agent ingestion):

| Guides | Reference |
|---|---|
| [Getting started](docs/guides/getting-started.md) · [REST endpoints](docs/guides/rest-endpoints.md) · [SQL templates](docs/guides/sql-templates.md) | [Configuration reference](docs/CONFIG_REFERENCE.md) |
| [Data sources](docs/guides/data-sources.md) · [Cloud storage](docs/guides/cloud-storage.md) · [YAML includes](docs/guides/yaml-includes.md) | [CLI reference](docs/CLI_REFERENCE.md) |
| [MCP tools](docs/guides/mcp-tools.md) · [MCP Apps & Dashboards](docs/guides/mcp-apps.md) · [Claude Code](docs/guides/claude-code.md) | [MCP reference](docs/MCP_REFERENCE.md) |
| [Caching](docs/guides/caching.md) · [Authentication](docs/guides/authentication.md) · [Observability](docs/guides/observability.md) | [Config Service API](docs/CONFIG_SERVICE_API_REFERENCE.md) · [Observability spec](docs/OBSERVABILITY.md) |
| [Self-packaging](docs/guides/self-packaging.md) · [Serverless](docs/guides/serverless.md) · [C++ Embedding](docs/guides/embedding.md) · [CLI guide](docs/guides/cli.md) | [Architecture & design](docs/spec/ARCHITECTURE.md) · [Changelog](CHANGELOG.md) |

## Telemetry, License and Community

**Telemetry:** Enabled by default. Sends anonymous aggregate counts, route templates (e.g. `/customers/:id`), and registered MCP tool names (with a salted per-machine ID) to EU-hosted PostHog (`eu.i.posthog.com`) — never filled paths, query parameters, SQL, row data, or credentials ([TELEMETRY.md](TELEMETRY.md)). Opt out via `flapi --no-telemetry`, `FLAPI_NO_TELEMETRY=1`, `DATAZOO_DISABLE_TELEMETRY=1`, or `telemetry: { enabled: false }`.

**License:** **Business Source License 1.1 (BSL 1.1)** (Licensor: DataZoo GmbH) — free for internal production use, modification, and development; hosted services or third-party product embedding require a commercial license ([contact@data-zoo.de](mailto:contact@data-zoo.de)). Each version converts to **MPL 2.0 four years after publication** ([LICENSE](LICENSE)).

**Contributing & Support:** Issues and PRs welcome on [GitHub Issues](https://github.com/DataZooDE/flapi/issues) (include your config and logs matching `request_id` on `500`s); see [CLAUDE.md](CLAUDE.md) for codebase layout. Built on [DuckDB](https://duckdb.org), [DuckLake](https://ducklake.select), [Crow](https://github.com/CrowCpp/Crow), [yaml-cpp](https://github.com/jbeder/yaml-cpp), [jwt-cpp](https://github.com/Thalhammer/jwt-cpp), [OpenTelemetry C++](https://github.com/open-telemetry/opentelemetry-cpp), and [MCP](https://modelcontextprotocol.io).

mcp-name: io.github.datazoode/flapi
