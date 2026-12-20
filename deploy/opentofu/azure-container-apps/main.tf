locals {
  use_storage  = var.config_dir != null || var.remote_config_url == null
  config_path  = var.remote_config_url != null ? var.remote_config_url : "az://${azurerm_storage_container.config[0].name}/flapi.yaml"
  config_files = var.config_dir != null ? fileset(var.config_dir, "**") : toset([])

  rg_name     = var.create_resource_group ? azurerm_resource_group.flapi[0].name : data.azurerm_resource_group.flapi[0].name
  rg_location = var.create_resource_group ? azurerm_resource_group.flapi[0].location : data.azurerm_resource_group.flapi[0].location

  storage_account_name = substr(
    lower(replace("st${var.name}${substr(md5("${var.resource_group_name}-${var.name}"), 0, 8)}", "/[^a-z0-9]/", "")),
    0,
    24,
  )

  container_args = concat(
    [
      "-c", local.config_path,
      "--port", "8080",
      "--host", "0.0.0.0",
    ],
    var.enable_config_service ? ["--config-service"] : [],
  )

  plain_env = merge(
    {
      FLAPI_CONFIG                = local.config_path
      FLAPI_EXTENSIONS_OFFLINE    = var.extensions_offline ? "1" : "0"
      FLAPI_EXTERNAL_ACCESS_FLOOR = var.external_access_floor
    },
    var.env_vars,
  )

  has_config_service_token = var.enable_config_service && var.config_service_token != null
}

resource "azurerm_resource_group" "flapi" {
  count = var.create_resource_group ? 1 : 0

  name     = var.resource_group_name
  location = var.location
}

data "azurerm_resource_group" "flapi" {
  count = var.create_resource_group ? 0 : 1

  name = var.resource_group_name
}

resource "azurerm_storage_account" "config" {
  count = local.use_storage ? 1 : 0

  name                     = local.storage_account_name
  resource_group_name      = local.rg_name
  location                 = local.rg_location
  account_tier             = "Standard"
  account_replication_type = "LRS"
  min_tls_version          = "TLS1_2"
}

resource "azurerm_storage_container" "config" {
  count = local.use_storage ? 1 : 0

  name                  = "config"
  storage_account_id    = azurerm_storage_account.config[0].id
  container_access_type = "private"
}

resource "azurerm_storage_blob" "config_files" {
  for_each = local.config_files

  name                 = each.value
  storage_container_id = azurerm_storage_container.config[0].id
  type                 = "Block"
  source               = "${var.config_dir}/${each.value}"
}

resource "azurerm_log_analytics_workspace" "flapi" {
  name                = "${var.name}-logs"
  location            = local.rg_location
  resource_group_name = local.rg_name
  sku                 = "PerGB2018"
  retention_in_days   = 30
}

resource "azurerm_container_app_environment" "flapi" {
  name                       = "${var.name}-env"
  location                   = local.rg_location
  resource_group_name        = local.rg_name
  log_analytics_workspace_id = azurerm_log_analytics_workspace.flapi.id
}

resource "azurerm_container_app" "flapi" {
  name                         = var.name
  container_app_environment_id = azurerm_container_app_environment.flapi.id
  resource_group_name          = local.rg_name
  revision_mode                = "Single"

  dynamic "secret" {
    for_each = local.has_config_service_token ? [1] : []
    content {
      name  = "config-service-token"
      value = var.config_service_token
    }
  }

  dynamic "secret" {
    for_each = local.use_storage ? [1] : []
    content {
      name  = "azure-storage-connection-string"
      value = azurerm_storage_account.config[0].primary_connection_string
    }
  }

  template {
    min_replicas = var.min_replicas
    max_replicas = var.max_replicas

    container {
      name   = var.name
      image  = var.flapi_image
      cpu    = var.cpu
      memory = var.memory
      args   = local.container_args

      dynamic "env" {
        for_each = local.plain_env
        content {
          name  = env.key
          value = env.value
        }
      }

      dynamic "env" {
        for_each = local.has_config_service_token ? [1] : []
        content {
          name        = "FLAPI_CONFIG_SERVICE_TOKEN"
          secret_name = "config-service-token"
        }
      }

      dynamic "env" {
        for_each = local.use_storage ? [1] : []
        content {
          name        = "AZURE_STORAGE_CONNECTION_STRING"
          secret_name = "azure-storage-connection-string"
        }
      }

      liveness_probe {
        transport               = "HTTP"
        port                    = 8080
        path                    = "/health/live"
        initial_delay           = 10
        interval_seconds        = 30
        failure_count_threshold = 3
      }

      readiness_probe {
        transport               = "HTTP"
        port                    = 8080
        path                    = "/health"
        interval_seconds        = 15
        failure_count_threshold = 3
      }
    }
  }

  ingress {
    external_enabled = true
    target_port      = 8080

    traffic_weight {
      percentage      = 100
      latest_revision = true
    }
  }
}
