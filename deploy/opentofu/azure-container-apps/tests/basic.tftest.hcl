mock_provider "azurerm" {
  mock_resource "azurerm_storage_account" {
    defaults = {
      id                        = "/subscriptions/12345678-1234-9876-4563-123456789012/resourceGroups/rg-flapi-test/providers/Microsoft.Storage/storageAccounts/stflapi12345678"
      primary_connection_string = "DefaultEndpointsProtocol=https;AccountName=stflapi12345678;AccountKey=mockkey==;EndpointSuffix=core.windows.net"
    }
  }

  mock_resource "azurerm_storage_container" {
    defaults = {
      id = "/subscriptions/12345678-1234-9876-4563-123456789012/resourceGroups/rg-flapi-test/providers/Microsoft.Storage/storageAccounts/stflapi12345678/blobServices/default/containers/config"
    }
  }

  mock_resource "azurerm_log_analytics_workspace" {
    defaults = {
      id = "/subscriptions/12345678-1234-9876-4563-123456789012/resourceGroups/rg-flapi-test/providers/Microsoft.OperationalInsights/workspaces/flapi-logs"
    }
  }

  mock_resource "azurerm_container_app_environment" {
    defaults = {
      id = "/subscriptions/12345678-1234-9876-4563-123456789012/resourceGroups/rg-flapi-test/providers/Microsoft.App/managedEnvironments/flapi-env"
    }
  }
}

variables {
  resource_group_name = "rg-flapi-test"
}

run "defaults_and_health_probes" {
  command = plan

  assert {
    condition     = azurerm_container_app.flapi.template[0].container[0].image == "ghcr.io/datazoode/flapi:latest"
    error_message = "Expected default flapi image ghcr.io/datazoode/flapi:latest"
  }

  assert {
    condition     = contains([for e in azurerm_container_app.flapi.template[0].container[0].env : "${e.name}=${e.value != null ? e.value : ""}"], "FLAPI_EXTENSIONS_OFFLINE=1")
    error_message = "Expected FLAPI_EXTENSIONS_OFFLINE=1 in container env"
  }

  assert {
    condition     = contains([for e in azurerm_container_app.flapi.template[0].container[0].env : "${e.name}=${e.value != null ? e.value : ""}"], "FLAPI_EXTERNAL_ACCESS_FLOOR=restricted")
    error_message = "Expected FLAPI_EXTERNAL_ACCESS_FLOOR=restricted in container env"
  }

  assert {
    condition     = azurerm_container_app.flapi.template[0].container[0].liveness_probe[0].path == "/health/live"
    error_message = "Expected liveness_probe path to be /health/live"
  }

  assert {
    condition     = azurerm_container_app.flapi.template[0].container[0].readiness_probe[0].path == "/health"
    error_message = "Expected readiness_probe path to be /health"
  }

  assert {
    condition     = azurerm_container_app.flapi.ingress[0].external_enabled == true && azurerm_container_app.flapi.ingress[0].target_port == 8080
    error_message = "Expected external ingress targeting port 8080"
  }

  assert {
    condition     = length(azurerm_resource_group.flapi) == 1
    error_message = "Expected resource group creation when create_resource_group = true"
  }
}

run "custom_image_config_service_env_and_existing_rg" {
  command = plan

  variables {
    name                  = "analytics-api"
    flapi_image           = "ghcr.io/datazoode/flapi:v1.2.3-runtime"
    create_resource_group = false
    enable_config_service = true
    config_service_token  = "super-secret-token"
    remote_config_url     = "az://my-container/flapi.yaml"
    env_vars = {
      DB_SCHEMA = "prod"
      LOG_LEVEL = "debug"
    }
  }

  assert {
    condition     = azurerm_container_app.flapi.template[0].container[0].image == "ghcr.io/datazoode/flapi:v1.2.3-runtime"
    error_message = "Expected custom flapi_image to propagate"
  }

  assert {
    condition     = contains(azurerm_container_app.flapi.template[0].container[0].args, "--config-service")
    error_message = "Expected --config-service arg when enable_config_service = true"
  }

  assert {
    condition     = contains([for e in azurerm_container_app.flapi.template[0].container[0].env : "${e.name}:${e.secret_name != null ? e.secret_name : ""}"], "FLAPI_CONFIG_SERVICE_TOKEN:config-service-token")
    error_message = "Expected FLAPI_CONFIG_SERVICE_TOKEN to reference config-service-token secret"
  }

  assert {
    condition     = contains([for s in azurerm_container_app.flapi.secret : "${s.name}=${s.value}"], "config-service-token=super-secret-token")
    error_message = "Expected config-service-token secret to contain var.config_service_token"
  }

  assert {
    condition     = contains([for e in azurerm_container_app.flapi.template[0].container[0].env : "${e.name}=${e.value != null ? e.value : ""}"], "DB_SCHEMA=prod")
    error_message = "Expected custom env_vars to propagate"
  }

  assert {
    condition     = contains([for e in azurerm_container_app.flapi.template[0].container[0].env : "${e.name}=${e.value != null ? e.value : ""}"], "FLAPI_CONFIG=az://my-container/flapi.yaml")
    error_message = "Expected remote_config_url to set FLAPI_CONFIG"
  }

  assert {
    condition     = length(azurerm_resource_group.flapi) == 0
    error_message = "Expected resource group creation to be skipped when create_resource_group = false"
  }
}

run "invalid_external_access_floor_rejected" {
  command = plan

  variables {
    external_access_floor = "invalid"
  }

  expect_failures = [
    var.external_access_floor,
  ]
}
