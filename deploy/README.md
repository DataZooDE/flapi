# Deploying flAPI

This directory holds ready-to-use deployment assets for **flAPI**:

- **[`starter-config/`](./starter-config/)** — minimal self-contained project (`GET /hello` + MCP tool `hello_flapi` reading `data/sample.csv`) with zero external credentials.
- **[`one-click/`](./one-click/)** — browser-launchable deploy buttons (Google Cloud Run, Azure Container Apps) and 1-command starters (AWS CloudFormation, Fly.io).
- **[`opentofu/`](./opentofu/)** — six OpenTofu (≥ 1.6) / Terraform (≥ 1.6) modules sharing one consistent variable/output interface.

---

## One-Click Deploy

> **Branch pinning:** The buttons below launch from `main`. To pin a specific release tag, replace `revision=main` (Cloud Run) or `/main/` in the template URI (Azure) with your release tag.

| Platform | Deploy |
|---|---|
| **Google Cloud Run** | [![Run on Google Cloud](https://deploy.cloud.run/button.svg)](https://deploy.cloud.run/?git_repo=https://github.com/DataZooDE/flapi&revision=main&dir=deploy/one-click/cloud-run) |
| **Azure Container Apps** | [![Deploy to Azure](https://aka.ms/deploytoazurebutton)](https://portal.azure.com/#create/Microsoft.Template/uri/https%3A%2F%2Fraw.githubusercontent.com%2FDataZooDE%2Fflapi%2Fmain%2Fdeploy%2Fone-click%2Fazure%2Fazuredeploy.json) |
| **AWS ECS Fargate** | [`one-click/aws/`](./one-click/aws/) — 1-command `aws cloudformation deploy` (pulls GHCR directly, no ECR mirror needed) |
| **Fly.io** | [`one-click/fly/`](./one-click/fly/) — `fly launch` starter with `fly.toml` and `Dockerfile` |

---

## OpenTofu / Terraform Modules

Every module lives under `deploy/opentofu/<module>/`, accepts a shared core interface (`name`, `flapi_image`, `config_dir`, `remote_config_url`, `env_vars`, `enable_config_service`, `config_service_token` [marked `sensitive = true`], `external_access_floor`, `extensions_offline`), and exports `endpoint_url`, `health_live_url`, and `mcp_url`.

| Module | Platform | Highlights |
|---|---|---|
| [`opentofu/gcp-cloud-run/`](./opentofu/gcp-cloud-run/) | Google Cloud Run | GCS FUSE `/config` mount, dedicated SA, `/health/live` startup & liveness probes, optional DuckLake refresh job |
| [`opentofu/aws-ecs-fargate/`](./opentofu/aws-ecs-fargate/) | AWS ECS Fargate + ALB | Direct GHCR pull, S3 config bucket + IAM task role, HTTP/HTTPS ALB with `/health/live` check |
| [`opentofu/azure-container-apps/`](./opentofu/azure-container-apps/) | Azure Container Apps | Log Analytics, Blob Storage config upload, `/health/live` liveness & `/health` readiness probes |
| [`opentofu/hetzner-cloud/`](./opentofu/hetzner-cloud/) | Hetzner Cloud VPS | Firewall + `docker-ce` server with cloud-init Compose & optional Caddy automatic TLS |
| [`opentofu/kubernetes/`](./opentofu/kubernetes/) | Kubernetes (any cloud) | ConfigMap, non-root Deployment, Service, optional HPA v2 & Ingress v1 with TLS |
| [`opentofu/flyio/`](./opentofu/flyio/) | Fly.io | App, optional volume, machine/app config with `/health/live` health check & HTTPS |

### Quickstart

```hcl
module "flapi" {
  source = "github.com/DataZooDE/flapi//deploy/opentofu/gcp-cloud-run?ref=main"

  project_id = "my-gcp-project"     # module-specific (GCP)
  region     = "europe-west1"       # module-specific (GCP)
  config_dir = "./my-flapi-config"  # shared across all 6 modules
}
```

```bash
tofu init
tofu apply
```

### Connect Your Coding Agent (`mcp_url`)

After `tofu apply` succeeds, copy the `mcp_url` output (`https://<your-service>/mcp`) straight into your coding agent (enable `mcp.auth` before exposing a public URL):

- **Claude Code:**
  ```bash
  claude mcp add --transport http flapi "$(tofu output -raw mcp_url)"
  ```
- **OpenAI Codex (`~/.codex/config.toml`):** set `[mcp_servers.flapi]` with `url = "<mcp_url>"`.
- **Google Antigravity (`~/.gemini/config/mcp_config.json`):** set `"mcpServers": { "flapi": { "url": "<mcp_url>" } }`.

---

## Operational Notes

- **Health probes (`/health/live` vs `/health`):** Wire **startup and liveness** probes to `/health/live` (returns `200` as soon as the port listens, so cache warm-ups never cause restart loops). Wire **traffic readiness** probes (such as Azure Container Apps' readiness probe) to `/health` (returns `503` while caches warm or if an initial build fails, and `200` once ready for traffic).
- **Offline extensions (`FLAPI_EXTENSIONS_OFFLINE=1`):** All modules default to `extensions_offline = true` and `external_access_floor = "restricted"`. With `FLAPI_EXTENSIONS_OFFLINE=1`, flAPI fails fast at startup if your config requires a DuckDB extension not shipped in the image. For BigQuery, set `flapi_image = "ghcr.io/datazoode/flapi:v26.12.20-runtime"` (or the matching release `-runtime` tag); for other extensions, pre-install them into a custom image layer with `flapi extensions install --config flapi.yaml` or set `extensions_offline = false`.
- **Where the caches live:** an endpoint with a `cache:` block needs no further setup: flAPI keeps the tables in `./flapi_cache.db`, in the container's working directory (`/app`). A new container starts without that file and builds the caches again. To keep them, put the file on a volume with `duckdb.db_path` (`/data/flapi_cache.db` in the Fly.io module). On Cloud Run the container's file system is memory, so the file counts against the memory limit. The Kubernetes module runs as a non-root user that cannot write to `/app`: set `duckdb.db_path: /tmp/flapi_cache.db` there, or flAPI stops at startup and says so. Several instances each build and refresh their own copy; to share one, use DuckLake.
- **DuckLake state on serverless Cloud Run:** Cloud Run containers have ephemeral local storage and scale to zero, so local DuckLake files do not survive cold starts. For cached endpoints on Cloud Run, store the catalog in a shared Postgres database (`cache.ducklake.metadata-path: postgres:...`, password in `PGPASSWORD`) with Parquet files in GCS (`cache.ducklake.data-path: gs://...`), run Cloud Run service replicas with `cache.ducklake.read-only: true`, and set `enable_ducklake_refresh_job = true` to run the scheduled `flapi cache refresh --all` writer job. See [Serverless guide](../docs/guides/serverless.md).

---

## Local Validation

Validate the starter config before deploying:

```bash
flapi -c deploy/starter-config/flapi.yaml --validate-config
```

Test any OpenTofu module locally without cloud credentials:

```bash
cd deploy/opentofu/gcp-cloud-run
tofu init -backend=false && tofu validate && tofu test
```
