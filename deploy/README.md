# Deploying flAPI

This directory holds ready-to-use deployment assets for **flAPI**:

- **[`starter-config/`](./starter-config/)** — minimal self-contained project (`GET /hello` + MCP tool `hello_flapi` reading `data/sample.csv`) with zero external credentials.
- **[`one-click/`](./one-click/)** — browser-launchable deploy buttons (Google Cloud Run, Azure Container Apps) and 1-command starters (AWS CloudFormation, Fly.io).
- **[`opentofu/`](./opentofu/)** — six OpenTofu (≥ 1.6) / Terraform (≥ 1.6) modules sharing one consistent variable/output interface.

---

## One-Click Deploy

| Platform | Deploy |
|---|---|
| **Google Cloud Run** | [![Run on Google Cloud](https://deploy.cloud.run/button.svg)](https://deploy.cloud.run/?git_repo=https://github.com/DataZooDE/flapi&revision=main&dir=deploy/one-click/cloud-run) |
| **Azure Container Apps** | [![Deploy to Azure](https://aka.ms/deploytoazurebutton)](https://portal.azure.com/#create/Microsoft.Template/uri/https%3A%2F%2Fraw.githubusercontent.com%2FDataZooDE%2Fflapi%2Fmain%2Fdeploy%2Fone-click%2Fazure%2Fazuredeploy.json) |
| **AWS ECS Fargate** | [`one-click/aws/`](./one-click/aws/) — 1-command `aws cloudformation deploy` (pulls GHCR directly, no ECR mirror needed) |
| **Fly.io** | [`one-click/fly/`](./one-click/fly/) — `fly launch` starter with `fly.toml` and `Dockerfile` |

---

## OpenTofu / Terraform Modules

Every module lives under `deploy/opentofu/<module>/`, accepts a shared core interface (`name`, `flapi_image`, `config_dir`, `remote_config_url`, `env_vars`, `enable_config_service`, `config_service_token`, `external_access_floor`, `extensions_offline`), and exports `endpoint_url`, `health_live_url`, and `mcp_url`.

| Module | Platform | Highlights |
|---|---|---|
| [`opentofu/gcp-cloud-run/`](./opentofu/gcp-cloud-run/) | Google Cloud Run | GCS FUSE `/config` mount, dedicated SA, `/health/live` startup probe, optional DuckLake refresh job |
| [`opentofu/aws-ecs-fargate/`](./opentofu/aws-ecs-fargate/) | AWS ECS Fargate + ALB | Direct GHCR pull, S3 config bucket + IAM task role, HTTP/HTTPS ALB with `/health/live` check |
| [`opentofu/azure-container-apps/`](./opentofu/azure-container-apps/) | Azure Container Apps | Log Analytics, Blob Storage config upload, `/health/live` liveness & `/health` readiness probes |
| [`opentofu/hetzner-cloud/`](./opentofu/hetzner-cloud/) | Hetzner Cloud VPS | Firewall + `docker-ce` server with cloud-init Compose & optional Caddy automatic TLS |
| [`opentofu/kubernetes/`](./opentofu/kubernetes/) | Kubernetes (any cloud) | ConfigMap, non-root Deployment, Service, optional HPA v2 & Ingress v1 with TLS |
| [`opentofu/flyio/`](./opentofu/flyio/) | Fly.io | App, optional volume, machine/app config with `/health/live` health check & HTTPS |

### Quickstart

```hcl
module "flapi" {
  source = "github.com/DataZooDE/flapi//deploy/opentofu/gcp-cloud-run?ref=main"

  project_id = "my-gcp-project"
  region     = "europe-west1"
  config_dir = "./my-flapi-config"
}
```

```bash
tofu init
tofu apply
```

> **Tip:** All modules default to `FLAPI_EXTENSIONS_OFFLINE=1`, `FLAPI_EXTERNAL_ACCESS_FLOOR=restricted`, and probe `/health/live` for liveness (never `/health`, which returns `503` while caches warm).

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
