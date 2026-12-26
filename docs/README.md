# flAPI documentation

flAPI turns SQL templates and YAML into REST APIs and MCP tools. These docs are
organised by **what you are trying to do**. Each guide gets you working, then
links to the reference for every option and to `spec/` for how it works inside.

New to flAPI? Start with [Getting started](./guides/getting-started.md).

---

## I want to…

### Get something running

| Goal | Start here |
|---|---|
| Install flAPI and serve my first endpoint | [guides/getting-started.md](./guides/getting-started.md) |
| Understand the config file layout | [CONFIG_REFERENCE.md § 1](./CONFIG_REFERENCE.md#1-overview) |
| Run the server with the right flags | [CLI_REFERENCE.md](./CLI_REFERENCE.md) |
| Manage a running server with `flapii`, or script it in CI | [guides/cli.md](./guides/cli.md) |

### Build an API

| Goal | Start here |
|---|---|
| Add a REST endpoint | [guides/rest-endpoints.md](./guides/rest-endpoints.md) |
| Write a SQL template safely | [guides/sql-templates.md](./guides/sql-templates.md) |
| Connect a database, files or a warehouse | [guides/data-sources.md](./guides/data-sources.md) |
| Validate incoming parameters | [CONFIG_REFERENCE.md § 5](./CONFIG_REFERENCE.md) |
| Reuse config across endpoints, or read secrets from the environment | [guides/yaml-includes.md](./guides/yaml-includes.md) |
| Read from S3, GCS or Azure | [guides/cloud-storage.md](./guides/cloud-storage.md) |
| Serve config and templates from a bucket | [guides/cloud-storage.md](./guides/cloud-storage.md) · [CONFIG_REFERENCE.md#remote-template-paths](./CONFIG_REFERENCE.md#remote-template-paths) |

### Expose it to an AI agent

| Goal | Start here |
|---|---|
| Turn an endpoint into an MCP tool | [guides/mcp-tools.md](./guides/mcp-tools.md) |
| Expose an interactive dashboard as an MCP App (`ui://`) | [guides/mcp-apps.md](./guides/mcp-apps.md) · [spec/components/dashboards-contract.md](./spec/components/dashboards-contract.md) |
| Look up an MCP method, error code or capability | [MCP_REFERENCE.md](./MCP_REFERENCE.md) |
| Manage configuration through MCP tools | [MCP_CONFIG_TOOLS_API.md](./MCP_CONFIG_TOOLS_API.md) · [MCP_CONFIG_INTEGRATION.md](./MCP_CONFIG_INTEGRATION.md) |
| Build, cache and run flAPI with Claude Code (plugin: skills, slash commands, MCP, hooks) | [guides/claude-code.md](./guides/claude-code.md) |

### Make it fast

| Goal | Start here |
|---|---|
| Cache an expensive query | [guides/caching.md](./guides/caching.md) |
| Choose full refresh vs incremental | [guides/caching.md#3-choose-a-refresh-strategy](./guides/caching.md#3-choose-a-refresh-strategy) |
| Handle deleted rows in an incremental cache | [guides/caching.md#deletes-in-merge-mode](./guides/caching.md#deletes-in-merge-mode) |
| Rebuild a cache from scratch, or understand when it refreshes | [guides/caching.md#2-when-it-refreshes](./guides/caching.md#2-when-it-refreshes) |
| Measure and shorten cache refresh time | [guides/caching.md#6-measure-and-tune-refresh-time](./guides/caching.md#6-measure-and-tune-refresh-time) |
| Understand cache snapshots and time travel | [guides/caching.md](./guides/caching.md) · [spec/components/caching.md](./spec/components/caching.md) |
| Run on Cloud Run / scale-to-zero without loading data at startup | [guides/serverless.md](./guides/serverless.md) |

### Secure it

| Goal | Start here |
|---|---|
| Require authentication | [guides/authentication.md](./guides/authentication.md) · [CONFIG_REFERENCE.md § 7](./CONFIG_REFERENCE.md) |
| Restrict an endpoint by role, or filter rows per caller | [guides/authentication.md](./guides/authentication.md) · [guides/sql-templates.md](./guides/sql-templates.md) |
| Understand the layered defences | [spec/components/security.md](./spec/components/security.md) |

### Operate it

| Goal | Start here |
|---|---|
| Debug a failed request, probe health, alert in production | [guides/observability.md](./guides/observability.md) |
| See request counts, error rates, latency and cache refresh times | [OBSERVABILITY.md § Runtime metrics](./OBSERVABILITY.md#runtime-metrics) · `flapii metrics` |
| Trace requests, find a slow one, join logs to traces | [OBSERVABILITY.md](./OBSERVABILITY.md) |
| See where the time went inside a query | [OBSERVABILITY.md § 4](./OBSERVABILITY.md#4-seeing-inside-a-slow-query) |
| Get an id out of a failed request | [OBSERVABILITY.md § 7](./OBSERVABILITY.md#7-getting-an-id-out-of-a-failed-request) |
| Check that span export is working | [OBSERVABILITY.md § 9](./OBSERVABILITY.md#9-checking-that-export-is-actually-working) |
| Keep an audit trail | [CONFIG_REFERENCE.md § 2.9.2](./CONFIG_REFERENCE.md#292-audit-log) · [OBSERVABILITY.md § 8](./OBSERVABILITY.md#8-correlation) |
| Change configuration at runtime | [CONFIG_SERVICE_API_REFERENCE.md](./CONFIG_SERVICE_API_REFERENCE.md) |
| Understand what product telemetry flAPI sends, and turn it off | [../TELEMETRY.md](../TELEMETRY.md) |

### Deploy it

| Goal | Start here |
|---|---|
| Ship one self-contained binary | [guides/self-packaging.md](./guides/self-packaging.md) |
| Deploy with OpenTofu/Terraform or one-click templates | [../deploy/README.md](../deploy/README.md) |
| Embed flAPI inside a C++ application | [guides/embedding.md](./guides/embedding.md) |
| Run in Kubernetes, serverless or air-gapped | [OBSERVABILITY.md § 6](./OBSERVABILITY.md#6-deployment) |

---

## Reference

Exhaustive, option-by-option. Reach for these once you know what you are looking
for.

| Document | Covers |
|---|---|
| [CONFIG_REFERENCE.md](./CONFIG_REFERENCE.md) | Every key in `flapi.yaml` and in an endpoint YAML |
| [CLI_REFERENCE.md](./CLI_REFERENCE.md) | `flapi` server flags, subcommands, environment variables |
| [MCP_REFERENCE.md](./MCP_REFERENCE.md) | The MCP protocol as flAPI implements it |
| [CONFIG_SERVICE_API_REFERENCE.md](./CONFIG_SERVICE_API_REFERENCE.md) | The runtime configuration REST API and `flapii` |
| [MCP_CONFIG_TOOLS_API.md](./MCP_CONFIG_TOOLS_API.md) | The MCP configuration tools |
| [MCP_CONFIG_INTEGRATION.md](./MCP_CONFIG_INTEGRATION.md) | How those tools are wired together |
| [CLOUD_STORAGE_GUIDE.md](./CLOUD_STORAGE_GUIDE.md) | S3 / GCS / Azure in depth: every provider, auth and failure mode |
| [OBSERVABILITY.md](./OBSERVABILITY.md) | Tracing, audit and log correlation |

---

## How it works

Implementation deep dives. Read these when you are changing flAPI, debugging
something strange, or deciding whether a design will fit.

| Document | Covers |
|---|---|
| [spec/ARCHITECTURE.md](./spec/ARCHITECTURE.md) | The layers and how components fit together |
| [spec/REQUEST_LIFECYCLE.md](./spec/REQUEST_LIFECYCLE.md) | One request, end to end, REST and MCP |
| [spec/DESIGN_DECISIONS.md](./spec/DESIGN_DECISIONS.md) | Why things are the way they are, and what was rejected |
| [spec/components/config-system.md](./spec/components/config-system.md) | Config loading, validation, the copy-on-write endpoint table |
| [spec/components/query-execution.md](./spec/components/query-execution.md) | Template rendering and DuckDB execution |
| [spec/components/caching.md](./spec/components/caching.md) | Caching internals: native and DuckLake |
| [spec/components/mcp-protocol.md](./spec/components/mcp-protocol.md) | MCP dispatch, sessions, SEP-414 trace context |
| [spec/components/dashboards-contract.md](./spec/components/dashboards-contract.md) | Dashboards as MCP Apps, planner/linter contract, and fallback rendering |
| [spec/components/security.md](./spec/components/security.md) | Auth, validation, and telemetry egress |
| [spec/components/observability.md](./spec/components/observability.md) | Span tree, request context, capture tiers, exporters |

---

## Elsewhere

- [../Readme.md](../Readme.md) — what flAPI is and a five-minute start
- [../CHANGELOG.md](../CHANGELOG.md) — what changed in each release
- [../TELEMETRY.md](../TELEMETRY.md) — product telemetry and how to disable it
- [archive/](./archive/) — historical design docs and completed plans, **not maintained**
