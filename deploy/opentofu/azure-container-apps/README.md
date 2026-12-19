# flAPI on Azure Container Apps (OpenTofu / Terraform)

Deploys **flAPI** to Azure Container Apps with:

- Optional Resource Group creation (`create_resource_group = true` by default) or reuse of an existing group.
- Azure Storage Account and private `config` Blob container with optional recursive upload of `config_dir` (credentials wired via a Container App secret `AZURE_STORAGE_CONNECTION_STRING`).
- Log Analytics Workspace and Container App Environment.
- External ingress on port `8080`, `/health/live` liveness probe, and `/health` readiness probe.
- `FLAPI_EXTENSIONS_OFFLINE=1` and `FLAPI_EXTERNAL_ACCESS_FLOOR=restricted` by default, plus optional `--config-service` with secret-backed `FLAPI_CONFIG_SERVICE_TOKEN`.

## Usage

```hcl
module "flapi" {
  source = "github.com/DataZooDE/flapi//deploy/opentofu/azure-container-apps?ref=main"

  resource_group_name   = "rg-flapi-prod"
  create_resource_group = true
  location              = "westeurope"
  name                  = "flapi"
  config_dir            = "${path.module}/flapi-config"

  cpu          = 1
  memory       = "2Gi"
  min_replicas = 0
  max_replicas = 5
}
```

## Notes

- **Config loading:** When `config_dir` is provided (or `remote_config_url` is omitted), flAPI is configured with `FLAPI_CONFIG=az://config/flapi.yaml`. When `remote_config_url` is set with `config_dir = null`, no storage account is provisioned.
- **Testing locally:**

```bash
tofu init -backend=false
tofu validate
tofu test
```
