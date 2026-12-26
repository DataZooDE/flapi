# flAPI on Kubernetes (OpenTofu / Terraform)

Deploys `flapi` to any Kubernetes cluster (EKS, GKE, AKS, IONOS, STACKIT, k3s) with:

- Optional `Namespace`
- `ConfigMap` mounted read-only at `/app/config` (supports nested `sqls/` paths; falls back to a tiny inline starter when both `config_dir` and `remote_config_url` are unset)
- `Deployment` running non-root (`runAsNonRoot: true`, UID/GID `65532`) with `/health/live` liveness and `/health` readiness probes
- Optional `Secret` for `FLAPI_CONFIG_SERVICE_TOKEN` when `enable_config_service = true`
- `Service` (`ClusterIP:8080`)
- Optional `HorizontalPodAutoscaler` (`autoscaling/v2`)
- Optional `Ingress` (`networking.k8s.io/v1`) with TLS

## Usage

```hcl
module "flapi" {
  source = "github.com/DataZooDE/flapi//deploy/opentofu/kubernetes?ref=main"

  name            = "flapi"
  namespace       = "flapi"
  config_dir      = "${path.module}/config"
  ingress_host    = "api.example.com"
  tls_secret_name = "flapi-tls"

  external_access_floor = "restricted"
  extensions_offline    = true
}
```

> **Note:** ConfigMaps are capped at 1 MiB. For large Parquet datasets or DuckLake catalogs, use `remote_config_url` (`s3://`, `gs://`, `az://`) or mount object storage / PVCs.

> **Cached endpoints need a writable path.** Without `duckdb.db_path` flAPI keeps them in
> `./flapi_cache.db`, and the non-root container cannot write to its working directory `/app`, so it
> stops at startup and says so. Set `duckdb.db_path: /tmp/flapi_cache.db` in your `flapi.yaml` (`/tmp`
> is an `emptyDir`: each pod builds its caches when it starts), or use `cache.backend: ducklake` with a
> Postgres catalog to share one cache between the replicas.

## Inputs

| Name | Type | Default | Description |
| --- | --- | --- | --- |
| `name` | `string` | `"flapi"` | Resource name prefix |
| `flapi_image` | `string` | `"ghcr.io/datazoode/flapi:latest"` | Container image |
| `config_dir` | `string` | `null` | Local flAPI config directory |
| `remote_config_url` | `string` | `null` | Remote `s3://`, `gs://`, or `az://` URL to `flapi.yaml` |
| `env_vars` | `map(string)` | `{}` | Extra container environment variables |
| `enable_config_service` | `bool` | `false` | Enables `--config-service` |
| `config_service_token` | `string` | `null` | Sensitive token stored in a Kubernetes Secret |
| `external_access_floor` | `string` | `"restricted"` | `FLAPI_EXTERNAL_ACCESS_FLOOR` (`"full"` or `"restricted"`) |
| `extensions_offline` | `bool` | `true` | Sets `FLAPI_EXTENSIONS_OFFLINE=1` when true |
| `namespace` | `string` | `"flapi"` | Target namespace |
| `create_namespace` | `bool` | `true` | Create namespace if managed here |
| `replicas` | `number` | `2` | Initial replica count |
| `min_replicas` | `number` | `2` | HPA minimum replicas |
| `max_replicas` | `number` | `10` | HPA maximum replicas |
| `enable_hpa` | `bool` | `true` | Create HPA v2 resource |
| `cpu_request` / `cpu_limit` | `string` | `"500m"` / `"2"` | Container CPU request/limit |
| `memory_request` / `memory_limit` | `string` | `"1Gi"` / `"2Gi"` | Container memory request/limit |
| `ingress_host` | `string` | `null` | Enables Ingress when set |
| `ingress_class_name` | `string` | `"nginx"` | IngressClass name |
| `tls_secret_name` | `string` | `null` | Optional TLS Secret name |

## Outputs

- `endpoint_url`, `health_live_url`, `mcp_url`
- `namespace`, `deployment_name`, `service_name`, `config_map_name`, `ingress_name`
