# Deploy flAPI to Azure Container Apps (One-Click)

[![Deploy to Azure](https://aka.ms/deploytoazurebutton)](https://portal.azure.com/#create/Microsoft.Template/uri/https%3A%2F%2Fraw.githubusercontent.com%2FDataZooDE%2Fflapi%2Fmain%2Fdeploy%2Fone-click%2Fazure%2Fazuredeploy.json)

This ARM template (`azuredeploy.json`) provisions:

- A **Log Analytics Workspace** (`Microsoft.OperationalInsights/workspaces`)
- An **Azure Container Apps Managed Environment** (`Microsoft.App/managedEnvironments`)
- An **Azure Container App** (`Microsoft.App/containerApps`) running `ghcr.io/datazoode/flapi:latest` on port `8080` with:
  - External HTTPS ingress
  - `/health/live` liveness probe (never `/health`, which returns `503` while caches warm)
  - `/health` readiness probe
  - `FLAPI_EXTENSIONS_OFFLINE=1` and `FLAPI_EXTERNAL_ACCESS_FLOOR=restricted`

## Deploy via Azure CLI

```bash
az group create --name flapi-rg --location westeurope

az deployment group create \
  --resource-group flapi-rg \
  --template-file deploy/one-click/azure/azuredeploy.json \
  --parameters name=flapi \
               flapiImage=ghcr.io/datazoode/flapi:latest \
               flapiConfigUrl=https://your-account.blob.core.windows.net/config/flapi.yaml
```

For full infrastructure management (including Blob Storage config uploads), see
[`deploy/opentofu/azure-container-apps/`](../../opentofu/azure-container-apps/).
