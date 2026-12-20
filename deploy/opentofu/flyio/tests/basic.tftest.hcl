mock_provider "fly" {}

run "defaults" {
  command = plan

  assert {
    condition     = fly_app.flapi.name == "flapi-app"
    error_message = "Default app_name should be flapi-app."
  }

  assert {
    condition     = fly_app.flapi.org_slug == "personal"
    error_message = "Default org_slug should be personal."
  }

  assert {
    condition     = fly_machine.flapi.region == "fra"
    error_message = "Default region should be fra."
  }

  assert {
    condition     = fly_machine.flapi.image == "ghcr.io/datazoode/flapi:latest"
    error_message = "Default image must be ghcr.io/datazoode/flapi:latest."
  }

  assert {
    condition     = fly_machine.flapi.env["FLAPI_EXTENSIONS_OFFLINE"] == "1"
    error_message = "Machine must set FLAPI_EXTENSIONS_OFFLINE=1 by default."
  }

  assert {
    condition     = fly_machine.flapi.env["FLAPI_EXTERNAL_ACCESS_FLOOR"] == "restricted"
    error_message = "Machine must set FLAPI_EXTERNAL_ACCESS_FLOOR=restricted by default."
  }

  assert {
    condition     = length([for c in fly_machine.flapi.check : c if c.path == "/health/live"]) == 1
    error_message = "Machine health check must target /health/live."
  }

  assert {
    condition     = fly_machine.flapi.guest.cpus == 2
    error_message = "Default cpus should be 2."
  }

  assert {
    condition     = fly_machine.flapi.guest.memory_mb == 2048
    error_message = "Default memory_mb should be 2048."
  }

  assert {
    condition     = fly_volume.data[0].size_gb == 1
    error_message = "Default volume_size_gb should be 1."
  }

  assert {
    condition     = fly_machine.flapi.service[0].internal_port == 8080
    error_message = "Service internal_port must be 8080."
  }

  assert {
    condition     = output.endpoint_url == "https://flapi-app.fly.dev"
    error_message = "endpoint_url should be https://<app_name>.fly.dev."
  }

  assert {
    condition     = output.health_live_url == "https://flapi-app.fly.dev/health/live"
    error_message = "health_live_url must end with /health/live."
  }

  assert {
    condition     = output.mcp_url == "https://flapi-app.fly.dev/mcp"
    error_message = "mcp_url must end with /mcp."
  }
}

run "custom_image_config_service_and_env" {
  command = plan

  variables {
    app_name              = "flapi-prod"
    org_slug              = "datazoo"
    region                = "ams"
    cpus                  = 4
    memory_mb             = 4096
    cpu_kind              = "performance"
    volume_size_gb        = 10
    flapi_image           = "ghcr.io/datazoode/flapi:v26.11.26-runtime"
    enable_config_service = true
    config_service_token  = "fly-secret-token-12345"
    external_access_floor = "full"
    extensions_offline    = false
    remote_config_url     = "s3://my-bucket/flapi.yaml"
    env_vars = {
      CUSTOM_FLAG = "true"
    }
  }

  assert {
    condition     = fly_machine.flapi.image == "ghcr.io/datazoode/flapi:v26.11.26-runtime"
    error_message = "Custom flapi_image must propagate to fly_machine."
  }

  assert {
    condition     = contains(fly_machine.flapi.cmd, "--config-service")
    error_message = "enable_config_service = true must pass --config-service in cmd."
  }

  assert {
    condition     = fly_machine.flapi.env["FLAPI_CONFIG_SERVICE_TOKEN"] == "fly-secret-token-12345"
    error_message = "FLAPI_CONFIG_SERVICE_TOKEN must be passed to machine env when enable_config_service = true and config_service_token is set."
  }

  assert {
    condition     = fly_machine.flapi.env["FLAPI_EXTERNAL_ACCESS_FLOOR"] == "full"
    error_message = "external_access_floor = full must propagate."
  }

  assert {
    condition     = fly_machine.flapi.env["FLAPI_EXTENSIONS_OFFLINE"] == "0"
    error_message = "extensions_offline = false must set FLAPI_EXTENSIONS_OFFLINE=0."
  }

  assert {
    condition     = fly_machine.flapi.env["FLAPI_CONFIG"] == "s3://my-bucket/flapi.yaml"
    error_message = "remote_config_url must set FLAPI_CONFIG."
  }

  assert {
    condition     = fly_machine.flapi.env["CUSTOM_FLAG"] == "true"
    error_message = "Custom env_vars must propagate to fly_machine.env."
  }

  assert {
    condition     = fly_volume.data[0].size_gb == 10
    error_message = "Custom volume_size_gb must propagate."
  }

  assert {
    condition     = output.endpoint_url == "https://flapi-prod.fly.dev"
    error_message = "endpoint_url must match custom app_name."
  }
}

run "invalid_external_access_floor" {
  command = plan

  variables {
    external_access_floor = "invalid"
  }

  expect_failures = [
    var.external_access_floor
  ]
}
