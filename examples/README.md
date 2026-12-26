# flAPI Examples

This directory contains working examples that demonstrate flAPI's capabilities. The examples are organized as a progressive tutorial - start with the basics and work your way up to advanced patterns.

## Quick Start

```bash
# From the project root
./build/release/flapi --config examples/flapi.yaml

# Server starts at http://localhost:8080
# MCP endpoint at http://localhost:8080/mcp (also aliased at /mcp/jsonrpc)
```

## Directory Structure

```
examples/
├── flapi.yaml              # Main configuration (connections, DuckDB settings, MCP config)
├── flapi-hardened.yaml     # Production-hardened config (DuckDB restriction, JWT, CORS, MCP bounds)
├── mcp-apps/               # Interactive MCP Apps & Dashboards (`dashboard:` & `ui://`)
│   ├── flapi.yaml          # Self-contained dashboards configuration
│   └── dashboards/         # `sales_overview.yaml` + `sales_overview.sql`
├── data/                   # Data files used by the examples
│   ├── customers.parquet   # TPC-H customer data (1500 rows)
│   ├── northwind.sqlite    # Northwind sample database
│   └── write-examples/     # Tutorial 4: write endpoints in front of a cache
├── sqls/                   # Endpoint configurations organized by topic
│   ├── customers/          # Tutorial 2-3: Config reuse, validators, MCP
│   ├── northwind/          # Tutorial 1: REST CRUD, POST read search, modern MCP tool
│   ├── publicis/           # Tutorial 4: BigQuery + caching (inactive)
│   ├── sap/                # Tutorial 5: Enterprise integration
│   ├── taxi/               # Advanced: AWS Secrets Manager (inactive)
│   └── recommendations/    # Advanced: Composite keys (inactive)
└── sqls-hardened/          # Strict-key endpoints used by `flapi-hardened.yaml`
```

---

## Tutorial 1: Your First REST API (Northwind)

**Goal:** Understand basic endpoint configuration and SQL templates.

**Files to examine:**
- `sqls/northwind/products-list.yaml` - Endpoint configuration
- `sqls/northwind/products.sql` - SQL template

### Understanding the Config Structure

Open `sqls/northwind/products-list.yaml`:

```yaml
url-path: /northwind/products/     # The REST endpoint path
method: GET                         # HTTP method (default: GET)

request:                            # Input parameters
  - field-name: product_name
    field-in: query                 # Where to find it: query, path, body, header
    required: false
    validators:
      - type: string
        min: 1
        max: 100

template-source: products.sql       # SQL file to execute
connection:
  - northwind-sqlite               # Which data source to use
```

### The SQL Template

Open `sqls/northwind/products.sql`:

```sql
SELECT ProductID, ProductName, UnitPrice, UnitsInStock
FROM nw.Products
WHERE 1=1
{{#params.product_name}}
    AND ProductName LIKE '%{{{ params.product_name }}}%'
{{/params.product_name}}
ORDER BY ProductName
```

**Key concepts:**
- `WHERE 1=1` allows optional filters to be appended with `AND`
- `{{#params.field}}...{{/params.field}}` - Mustache conditional (only renders if parameter exists)
- `{{{ }}}` triple braces - Renders the raw value without Mustache HTML-entity escaping (does **not** SQL-escape strings; use inside single-quoted string literals and rely on validators + prepared binding for injection defense)
- `{{ }}` double braces - Outside `{{#...}}`/`{{^...}}` sections and SQL string literals, typed parameters are rewritten to DuckDB `?` placeholders and bound as prepared-statement values (`#277`). Validators (`RequestValidator`) plus prepared-statement binding provide the SQL-injection defense.

### Try It Yourself

```bash
# List all products
curl http://localhost:8080/northwind/products/

# Filter by name (LIKE is case-sensitive)
curl "http://localhost:8080/northwind/products/?product_name=Chai"

# Get single product
curl http://localhost:8080/northwind/products/1

# Create a product
curl -X POST http://localhost:8080/northwind/products/ \
  -H "Content-Type: application/json" \
  -d '{"product_name": "Test Product", "supplier_id": 1, "category_id": 1}'

# Update a product
curl -X PUT http://localhost:8080/northwind/products/78 \
  -H "Content-Type: application/json" \
  -d '{"product_name": "Updated Name", "unit_price": "29.99"}'

# Delete a product
curl -X DELETE http://localhost:8080/northwind/products/78

# Search products via POST read endpoint (`operation: {type: read}`) with JSON body + pagination
curl -X POST "http://localhost:8080/northwind/products/search?limit=5&offset=0" \
  -H "Content-Type: application/json" \
  -d '{"min_price": 20.0, "category_id": 1, "in_stock_only": true}'
```

**Key Takeaways:**
- Endpoint config = YAML file defining URL, parameters, and SQL reference
- SQL templates use Mustache syntax for dynamic query building
- Full CRUD operations with a few config files

See [sqls/northwind/README.md](sqls/northwind/README.md) for detailed Northwind documentation.

---

## Tutorial 2: Configuration Reuse & Validation (Customers)

**Goal:** Learn how to reuse configuration across endpoints and validate input.

**Files to examine:**
- `sqls/customers/customer-common.yaml` - Shared configuration
- `sqls/customers/customers-rest.yaml` - REST endpoint using includes

### YAML Includes Pattern

Instead of duplicating configuration, define it once and include it:

**customer-common.yaml** (shared config):
```yaml
# Request parameters - reusable across endpoints
request:
  - field-name: id
    field-in: query
    validators:
      - type: int
        min: 1
        max: 1000000

  - field-name: segment
    field-in: query
    validators:
      - type: enum
        allowedValues: [AUTOMOBILE, BUILDING, FURNITURE, HOUSEHOLD, MACHINERY]

# Authentication config
auth:
  enabled: true
  type: basic
  users:
    - username: admin
      password: secret
      roles: [admin, read, write]
```

**customers-rest.yaml** (uses the shared config):
```yaml
url-path: /customers/

# Include sections from common file
{{include:request from customer-common.yaml}}
{{include:auth from customer-common.yaml}}
{{include:connection from customer-common.yaml}}

# Served from its cache: customers_cache.sql builds the table,
# customers-rest.sql reads it
template-source: customers-rest.sql
cache:
  enabled: true
  table: customers_rest_cache
  schema: analytics
  template-file: customers_cache.sql
```

### Input Validators

flAPI validates all input before executing SQL:

| Validator | Options | Example |
|-----------|---------|---------|
| `int` | min, max | `type: int, min: 1, max: 1000` |
| `string` | min, max, regex | `type: string, regex: "^[A-Za-z]+$"` |
| `enum` | allowedValues | `type: enum, allowedValues: [a, b, c]` |
| `email` | - | `type: email` |
| `uuid` | - | `type: uuid` |
| `date` | min, max | `type: date, min: "2020-01-01"` |

### Try It Yourself

```bash
# Without auth - returns 401
curl http://localhost:8080/customers/

# With basic auth
curl -u admin:secret http://localhost:8080/customers/

# Filter by segment (validates against enum)
curl -u admin:secret "http://localhost:8080/customers/?segment=AUTOMOBILE"

# Invalid segment - returns 400
curl -u admin:secret "http://localhost:8080/customers/?segment=invalid"
```

**Key Takeaways:**
- `{{include:section from file.yaml}}` eliminates config duplication
- Validators protect against invalid input and SQL injection
- Auth can be configured per-endpoint or shared via includes

---

## Tutorial 3: MCP Integration (AI Tools)

**Goal:** Expose your data as AI-compatible tools using the Model Context Protocol.

**Files to examine:**
- `sqls/customers/customers-mcp-tool.yaml` - MCP tool definition
- `sqls/customers/customers-mcp-resource.yaml` - MCP resource definition
- `sqls/customers/customers-mcp-prompt.yaml` - MCP prompt definition
- `sqls/northwind/products-catalog-mcp.yaml` - Modern MCP tool showcase (response shaping, column redaction, per-tool rate limit, async task promotion)

### MCP Tools

Tools are callable functions that AI models can invoke:

```yaml
mcp-tool:
  name: customer_lookup
  description: Retrieve customer information by ID, segment, or other criteria
  result-mime-type: application/json

# Same request/connection/template as REST
{{include:request from customer-common.yaml}}
{{include:connection from customer-common.yaml}}
{{include:template-source from customer-common.yaml}}
```

### MCP Resources

Resources provide read-only data like schemas or documentation:

```yaml
mcp-resource:
  name: customer_schema
  description: Customer database schema definition
  mime-type: application/json

template-source: customer-mcp-resource-schema.sql
{{include:connection from customer-common.yaml}}
```

### MCP Prompts

Prompts are templates that guide AI behavior:

```yaml
mcp-prompt:
  name: customer_data_analysis
  description: Generate comprehensive customer analysis
  template: |
    You are a customer data analyst. Analyze the customer data.

    {{#customer_id}}
    **Customer ID**: {{customer_id}}
    {{/customer_id}}

    Use the `customer_lookup` MCP tool to retrieve data.
  arguments:
    - customer_id
    - segment
```

### Testing MCP

The MCP endpoint defaults to `http://localhost:8080/mcp` (configurable via `mcp.path`; `/mcp/jsonrpc` always works as an alias). Connected SSE clients (`GET /mcp` or `GET /mcp/jsonrpc` with `Accept: text/event-stream`) also receive `listChanged` notifications (`notifications/tools/list_changed`, `notifications/resources/list_changed`, `notifications/prompts/list_changed`) whenever endpoints are created, updated, deleted, or reloaded (`#232`).

```bash
# List available tools
curl -X POST http://localhost:8080/mcp \
  -H "Content-Type: application/json" \
  -d '{"jsonrpc": "2.0", "id": 1, "method": "tools/list"}'

# Call a tool
curl -X POST http://localhost:8080/mcp \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 2,
    "method": "tools/call",
    "params": {
      "name": "customer_lookup",
      "arguments": {"segment": "AUTOMOBILE"}
    }
  }'

# Call the modern Northwind MCP tool (response shaping, redaction, rate limit, async-after-ms)
curl -X POST http://localhost:8080/mcp \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 3,
    "method": "tools/call",
    "params": {
      "name": "northwind_products_catalog",
      "arguments": {"min_price": 15.0, "category_id": 1}
    }
  }'
```

### Live `listChanged` Notifications over SSE (`GET /mcp`)

Keep an SSE stream open on `GET /mcp` (or `GET /mcp/jsonrpc`) to receive live `notifications/tools/list_changed`, `notifications/resources/list_changed`, and `notifications/prompts/list_changed` events whenever endpoints change:

```bash
# Terminal 1: start flAPI with Config Service enabled
./build/release/flapi --config examples/flapi.yaml \
  --config-service --config-service-token dev-secret

# Terminal 2: subscribe to MCP SSE notifications
curl -N -H "Accept: text/event-stream" http://localhost:8080/mcp

# Terminal 3: trigger a live reload (or create/update an endpoint) via Config Service
curl -X POST http://localhost:8080/api/v1/_config/endpoints/reload-file \
  -H "X-Config-Token: dev-secret" \
  -H "Content-Type: application/json" \
  -d '{"file": "sqls/northwind/products-catalog-mcp.yaml"}'
# (or with the CLI: `flapii --base-url http://localhost:8080 --config-service-token dev-secret endpoints reload --file examples/sqls/northwind/products-catalog-mcp.yaml`)
```

Terminal 2 receives JSON-RPC notification frames such as `data: {"jsonrpc":"2.0","method":"notifications/tools/list_changed"}`.

**Key Takeaways:**
- Same endpoint can be both REST and MCP tool
- MCP tools make your data accessible to AI assistants
- Resources provide metadata, prompts guide AI behavior

---

## Tutorial 4: Caching

**Goal:** Serve an endpoint from a local copy of its data instead of asking the source on every request.

**Files to examine:**
- `sqls/customers/customers-rest.yaml` - Endpoint with a `cache:` block
- `sqls/customers/customers_cache.sql` - The SQL that builds the cache table
- `sqls/customers/customers-rest.sql` - The SQL that serves from it
- `sqls/publicis/` - The same over BigQuery (`publicis.yaml.inactive`, needs a Google Cloud project)
- `data/write-examples/` - Write endpoints that refresh the cache ([below](#write-endpoints-with-a-cache))

### Cache Configuration

The endpoint names the table, the schedule and the SQL that builds it:

```yaml
cache:
  enabled: true
  table: customers_rest_cache       # Where to store cached data
  schema: analytics
  schedule: 5m                      # Refresh every 5 minutes
  template-file: customers_cache.sql
```

`customers_cache.sql` writes the table, `customers-rest.sql` reads it:

```sql
CREATE OR REPLACE TABLE {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS
SELECT ... FROM read_parquet('{{{conn.path}}}');
```

```sql
SELECT ... FROM {{cache.catalog}}.{{cache.schema}}.{{cache.table}} WHERE 1=1 ...
```

### How It Works

1. **At startup** flAPI runs the build SQL. Until it is done the endpoint answers `503` with `Retry-After`.
2. **Requests** read the cache table. A request never refreshes it.
3. **On schedule**, flAPI runs the build SQL again. Readers keep the old rows until it commits.
4. **If a refresh fails**, the endpoint keeps serving the last good data.

The table lives in `./flapi_cache.db`, in the directory you start flAPI from, and is still there after a restart.
Set `duckdb.db_path` in `flapi.yaml` to put the file somewhere else.

### Keeping the Cache in DuckLake

Several flAPI instances that share one cache, or queries over older versions of it, need DuckLake. The endpoints
stay as they are; `flapi.yaml` says where the tables go (it has this block as a comment):

```yaml
cache:
  backend: ducklake
  ducklake:
    alias: cache
    metadata-path: ./data/cache.ducklake
    data-path: ./data/cache
    retention:
      keep-last-snapshots: 10
      max-snapshot-age: 30d
```

### Write Endpoints with a Cache

`data/write-examples/` is a small project of its own: `GET /customers` serves from a cache, and the `POST`, `PUT`,
`PATCH` and `DELETE` endpoints refresh it before they answer, so the next read shows the change.

```bash
cd examples/data/write-examples
API_PASSWORD=secret flapi -c flapi.yaml
```

**Key Takeaways:**
- A `cache:` block on the endpoint is enough; there is nothing to set up
- You write the SQL that builds the table and the SQL that reads it
- DuckLake is a choice in `flapi.yaml`, not in the endpoints

---

## Tutorial 5: Enterprise Integration (SAP)

**Goal:** Connect to enterprise systems using DuckDB extensions.

**Files to examine:**
- `sqls/sap/flights-rest-read-table.yaml` - SAP endpoint
- `flapi.yaml` - SAP connection configuration

### Connection Init Scripts

Complex data sources need initialization. In `flapi.yaml`:

```yaml
connections:
  sap-abap-trial:
    init: |
      INSTALL 'erpl' FROM 'http://get.erpl.io';
      LOAD 'erpl';

      CREATE OR REPLACE PERSISTENT SECRET abap_trial (
        TYPE sap_rfc,
        ASHOST 'localhost',
        SYSNR '00',
        CLIENT '001',
        USER 'DEVELOPER',
        PASSWD 'password',
        LANG 'EN'
      );
```

### The SAP Endpoint

```yaml
url-path: /sap/flights
template-source: flights.sql
connection: [sap-abap-trial]

{{include:request from flights-common.yaml}}
```

The SQL template uses SAP-specific functions:

```sql
SELECT * FROM sap_read_table('SFLIGHT') AS f
```

**Note:** This example requires a running SAP ABAP trial system.

**Key Takeaways:**
- Connection `init` scripts run SQL to set up extensions and credentials
- DuckDB extensions enable access to 50+ data sources
- Same endpoint patterns work regardless of data source

---

## Advanced Patterns (Inactive Examples)

These examples demonstrate advanced patterns but are marked inactive (`.yaml.inactive`) because they require specific infrastructure.

### AWS Secrets Manager (`sqls/taxi/`)

Demonstrates fetching Basic-auth users from AWS Secrets Manager using the AWS SDK default credential chain, with scheduled background refresh (and on-demand rotation via `POST /api/v1/_config/auth/secrets/refresh`):

```yaml
auth:
  enabled: true
  type: basic
  from-aws-secretmanager:
    secret-name: flapi_endpoint_users
    region: us-east-1
    refresh: 5m
```

### Composite Primary Keys (`sqls/recommendations/`)

Demonstrates caching with composite keys for incremental refresh:

```yaml
cache:
  primary-key: [material_number, country_code]  # Composite key
  schedule: 10m
```

To activate these examples, rename the file (remove `.inactive`) and ensure the required infrastructure is available.

---

## Additional Capabilities & Examples

### Interactive MCP Apps & Dashboards (`mcp-apps/`)

[mcp-apps/](mcp-apps/) is a self-contained project declaring [`dashboards/sales_overview.yaml`](mcp-apps/dashboards/sales_overview.yaml) and [`dashboards/sales_overview.sql`](mcp-apps/dashboards/sales_overview.sql) over `data/customers.parquet` (kept in its own sibling directory so `examples/flapi.yaml` does not auto-scan its `dashboards/` folder). It demonstrates `flapi://dashboards/<id>`, `ui://flapi/dashboards/<id>`, `open_dashboard`, `set_dashboard_view`, `dashboard_panel`, `render_dashboard_view` (server-rendered SVG fallback), and single-binary packaging with `flapi pack`. See [mcp-apps/README.md](mcp-apps/README.md) and [docs/guides/mcp-apps.md](../docs/guides/mcp-apps.md).

### POST Read Endpoints & Prepared-Statement Binding (`sqls/northwind/products-search.yaml`)

[`sqls/northwind/products-search.yaml`](sqls/northwind/products-search.yaml) and [`sqls/northwind/products-search.sql`](sqls/northwind/products-search.sql) expose `POST /northwind/products/search` with `operation: {type: read}`. JSON body fields (`min_price`, `in_stock_only`, `category_id`, `name_contains`) run through full validation and pagination without write transactions, and unquoted `{{ params.min_price }}` / `{{ params.in_stock_only }}` outside Mustache sections bind directly as DuckDB `?` prepared parameters.

### Modern MCP Tool Showcase (`sqls/northwind/products-catalog-mcp.yaml`)

[`sqls/northwind/products-catalog-mcp.yaml`](sqls/northwind/products-catalog-mcp.yaml) and [`sqls/northwind/products-catalog-mcp.sql`](sqls/northwind/products-catalog-mcp.sql) showcase `mcp-tool.response` (`max-rows`, `redact-columns`, `sample`), per-tool `mcp-tool.rate-limit`, and `async-after-ms` task promotion.

### Hardened Production Config (`flapi-hardened.yaml`)

[`flapi-hardened.yaml`](flapi-hardened.yaml) (paired with [`sqls-hardened/customers-summary.yaml`](sqls-hardened/customers-summary.yaml)) combines `duckdb-hardening` (`external-access: restricted`, `allowed-directories`), `http.trusted-proxies`, `cors.reject-disallowed-origins: true`, `max-request-body-bytes`, `template.strict-endpoint-keys: true`, explicit `template.environment-whitelist`, hardened Bearer JWT auth (`allowed-audiences`, `require-exp`, plus commented OIDC & AWS Secrets Manager templates), and bounded MCP `sessions` and `tasks`. Operators can enforce a minimum floor that `flapi.yaml` cannot lower using `--external-access-floor restricted` or `FLAPI_EXTERNAL_ACCESS_FLOOR=restricted`.

### C++ Library Embedding (`embed_host/`)

[embed_host/](embed_host/) is a standalone C++ host program linking `flapi-lib` via `flapi::Embedder` on the host's own DuckDB instance—demonstrating custom host routes, atomic `reloadEndpoints()`, and MCP authorization/audit hooks.

---

## Configuration Reference

### Main Config (`flapi.yaml`)

| Section | Purpose |
|---------|---------|
| `connections` | Define data sources (databases, files, APIs) |
| `duckdb` | DuckDB engine settings (memory, threads) |
| `cache` | Where endpoint caches are stored, warm-up and scheduling |
| `mcp` | MCP server settings |
| `template.path` | Where to find endpoint configs |

### Endpoint Config

| Field | Purpose |
|-------|---------|
| `url-path` | REST API path |
| `method` | HTTP method (GET, POST, PUT, DELETE) |
| `request` | Input parameters with validators |
| `template-source` | SQL file to execute |
| `connection` | Data source(s) to use |
| `cache` | Caching configuration |
| `auth` | Authentication settings |
| `mcp-tool` | Expose as MCP tool |
| `mcp-resource` | Expose as MCP resource |

---

## Next Steps

1. **Create your own endpoint**: Copy a northwind example, modify the SQL
2. **Add caching**: Add a `cache` section to improve performance
3. **Enable MCP**: Add `mcp-tool` to make your data AI-accessible
4. **Read the docs**: See the main project documentation for complete reference

## Troubleshooting

**401 Unauthorized**: The endpoint requires authentication. Use `-u admin:secret` or check the auth config.

**400 Bad Request**: Input validation failed. Check the validator constraints.

**500 Internal Server Error**: Check the server logs for SQL errors. Common issues:
- Missing connection
- Invalid SQL syntax
- Template variable typo

**Server won't start**: Check `flapi.yaml` syntax. Use `--log-level debug` for more info.
