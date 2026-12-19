locals {
  flapi_args = concat(
    var.remote_config_url != null ? ["-c", var.remote_config_url] : [],
    ["--port", "8080"],
    var.enable_config_service ? ["--config-service"] : []
  )

  base_env = merge(
    {
      FLAPI_PORT                  = "8080"
      FLAPI_EXTENSIONS_OFFLINE    = var.extensions_offline ? "1" : "0"
      FLAPI_EXTERNAL_ACCESS_FLOOR = var.external_access_floor
    },
    var.remote_config_url != null ? { FLAPI_CONFIG = var.remote_config_url } : {},
    (var.enable_config_service && var.config_service_token != null) ? { FLAPI_CONFIG_SERVICE_TOKEN = var.config_service_token } : {}
  )

  merged_env = merge(local.base_env, var.env_vars)

  endpoint_url = "https://${var.app_name}.fly.dev"
}

resource "fly_app" "flapi" {
  name     = var.app_name
  org_slug = var.org_slug
}

resource "fly_volume" "data" {
  count = var.volume_size_gb > 0 ? 1 : 0

  app     = fly_app.flapi.name
  name    = "${replace(var.name, "-", "_")}_data"
  region  = var.region
  size_gb = var.volume_size_gb
}

resource "fly_machine" "flapi" {
  app    = fly_app.flapi.name
  name   = var.name
  region = var.region
  image  = var.flapi_image
  cmd    = local.flapi_args
  env    = local.merged_env

  guest {
    cpu_kind  = var.cpu_kind
    cpus      = var.cpus
    memory_mb = var.memory_mb
  }

  dynamic "mount" {
    for_each = var.volume_size_gb > 0 ? [1] : []
    content {
      volume = fly_volume.data[0].id
      path   = "/data"
    }
  }

  service {
    internal_port        = 8080
    protocol             = "tcp"
    force_https          = true
    autostart            = true
    autostop             = false
    min_machines_running = 1

    port {
      port        = 80
      handlers    = ["http"]
      force_https = true
    }

    port {
      port     = 443
      handlers = ["tls", "http"]
    }
  }

  check {
    name     = "health_live"
    type     = "http"
    port     = 8080
    path     = "/health/live"
    method   = "GET"
    interval = "15s"
    timeout  = "5s"
  }

  restart {
    policy      = "on-failure"
    max_retries = 5
  }
}
