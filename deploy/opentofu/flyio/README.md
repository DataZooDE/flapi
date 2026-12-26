# flAPI on Fly.io (OpenTofu / Terraform)

Provisions a Fly.io app, optional persistent volume (mounted at `/data`), and a Fly Machine running `flapi` on port `8080` with forced HTTPS and a `/health/live` health check.

Uses the active **`stategraph/fly` (`~> 0.2`)** provider (verified on both OpenTofu 1.8.8 and Terraform 1.15.4). Note that `stategraph/fly` requires `FLY_API_TOKEN` and wraps `flyctl` for certain operations — ensure `flyctl` is available on `PATH` when running `tofu apply`.

> **Secrets note:** `stategraph/fly` v0.2's `fly_secret` resource uses a Terraform 1.11+ write-only attribute rejected by OpenTofu 1.8.8, so this module injects `config_service_token` via `fly_machine.env` for OpenTofu >= 1.6 compatibility. For production secret hygiene, leave `config_service_token = null` and set it directly with `fly secrets set FLAPI_CONFIG_SERVICE_TOKEN=... -a <app_name>`.

## Usage

```hcl
module "flapi" {
  source = "github.com/DataZooDE/flapi//deploy/opentofu/flyio?ref=main"

  app_name          = "my-flapi-api"
  org_slug          = "personal"
  region            = "fra"
  cpus              = 2
  memory_mb         = 2048
  cpu_kind          = "shared"
  volume_size_gb    = 1
  remote_config_url = "s3://my-bucket/flapi.yaml"

  external_access_floor = "restricted"
  extensions_offline    = true
}
```

> **Note:** Fly.io Machines run immutable container images. Pass a custom `flapi_image` with your config baked in (see `deploy/one-click/fly/`), use `remote_config_url` (`s3://`, `gs://`, `az://`), or copy config onto the `/data` volume. The `config_dir` input is retained for shared module interface parity.

> **Caches:** set `duckdb.db_path: /data/flapi_cache.db` in your `flapi.yaml` to keep cached endpoints across deployments and restarts. Without it they are in `./flapi_cache.db` inside the container and are built again by every new Machine.

## Inputs

| Name | Type | Default | Description |
| --- | --- | --- | --- |
| `name` | `string` | `"flapi"` | Logical resource prefix |
| `flapi_image` | `string` | `"ghcr.io/datazoode/flapi:latest"` | Container image |
| `config_dir` | `string` | `null` | Reserved for interface parity (bake into image or use `remote_config_url`) |
| `remote_config_url` | `string` | `null` | Remote `s3://`, `gs://`, or `az://` URL to `flapi.yaml` |
| `env_vars` | `map(string)` | `{}` | Extra container environment variables |
| `enable_config_service` | `bool` | `false` | Enables `--config-service` |
| `config_service_token` | `string` | `null` | Sensitive token passed via `FLAPI_CONFIG_SERVICE_TOKEN` env var (or set via `fly secrets set`) |
| `external_access_floor` | `string` | `"restricted"` | `FLAPI_EXTERNAL_ACCESS_FLOOR` (`"full"` or `"restricted"`) |
| `extensions_offline` | `bool` | `true` | Sets `FLAPI_EXTENSIONS_OFFLINE=1` when true |
| `app_name` | `string` | `"flapi-app"` | Globally unique Fly.io app name |
| `org_slug` | `string` | `"personal"` | Fly.io organization slug |
| `region` | `string` | `"fra"` | Fly.io region code |
| `cpus` | `number` | `2` | Machine vCPU count |
| `memory_mb` | `number` | `2048` | Machine memory in MB |
| `cpu_kind` | `string` | `"shared"` | `"shared"` or `"performance"` |
| `volume_size_gb` | `number` | `1` | Volume size at `/data` in GB (`0` disables) |

## Outputs

- `endpoint_url` — `https://<app_name>.fly.dev`
- `health_live_url` — `https://<app_name>.fly.dev/health/live`
- `mcp_url` — `https://<app_name>.fly.dev/mcp`
- `app_id`, `app_name`, `machine_id`, `volume_id`
