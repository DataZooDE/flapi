# flAPI on Hetzner Cloud (OpenTofu / Terraform)

Provisions a single Hetzner Cloud VPS running `flapi` via Docker Compose (`docker-ce` base image), an `hcloud_firewall` allowing TCP `22`, `80`, and `443`, and optional automatic Let's Encrypt TLS via Caddy when `domain` is set.

## Usage

```hcl
module "flapi" {
  source = "github.com/DataZooDE/flapi//deploy/opentofu/hetzner-cloud?ref=main"

  name        = "flapi"
  location    = "nbg1"
  server_type = "cx22"
  ssh_keys    = ["my-ssh-key"]
  domain      = "api.example.com"
  config_dir  = "${path.module}/config"

  external_access_floor = "restricted"
  extensions_offline    = true
}
```

Set `HCLOUD_TOKEN` in your environment, then run:

```bash
tofu init
tofu apply
```

> **Note:** Cloud-init embeds `config_dir` (base64-encoded) directly into `/opt/flapi/config/`. Keep uploaded configs small (cloud-init user-data limit is 32 KiB on Hetzner Cloud); for larger datasets use `remote_config_url` (`s3://`, `gs://`, `az://`) or copy data over SSH after provisioning.

## Inputs

| Name | Type | Default | Description |
| --- | --- | --- | --- |
| `name` | `string` | `"flapi"` | Resource name prefix |
| `flapi_image` | `string` | `"ghcr.io/datazoode/flapi:latest"` | Container image |
| `config_dir` | `string` | `null` | Local flAPI config directory (inline starter used if both config inputs are null) |
| `remote_config_url` | `string` | `null` | Remote `s3://`, `gs://`, or `az://` URL to `flapi.yaml` |
| `env_vars` | `map(string)` | `{}` | Extra container environment variables |
| `enable_config_service` | `bool` | `false` | Enables `--config-service` |
| `config_service_token` | `string` | `null` | Sensitive token passed via `FLAPI_CONFIG_SERVICE_TOKEN` |
| `external_access_floor` | `string` | `"restricted"` | `FLAPI_EXTERNAL_ACCESS_FLOOR` (`"full"` or `"restricted"`) |
| `extensions_offline` | `bool` | `true` | Sets `FLAPI_EXTENSIONS_OFFLINE=1` when true |
| `location` | `string` | `"nbg1"` | Hetzner Cloud location |
| `server_type` | `string` | `"cx22"` | Hetzner Cloud server type |
| `ssh_keys` | `list(string)` | `[]` | SSH key names or IDs |
| `ssh_allowed_cidrs` | `list(string)` | `["0.0.0.0/0", "::/0"]` | CIDRs allowed to reach TCP `22` |
| `domain` | `string` | `null` | Enables Caddy automatic HTTPS on ports `80`/`443` |

## Outputs

- `endpoint_url` — `https://<domain>` when `domain` is set, otherwise `http://<ipv4>`
- `health_live_url` — `<endpoint_url>/health/live`
- `mcp_url` — `<endpoint_url>/mcp`
- `server_id`, `ipv4_address`, `ipv6_address`, `firewall_id`
