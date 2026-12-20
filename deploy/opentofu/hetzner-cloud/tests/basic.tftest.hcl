mock_provider "hcloud" {
  mock_resource "hcloud_firewall" {
    defaults = {
      id = "1001"
    }
  }
  mock_resource "hcloud_server" {
    defaults = {
      id           = "2002"
      ipv4_address = "203.0.113.10"
      ipv6_address = "2001:db8::10"
      status       = "running"
    }
  }
}

run "defaults" {
  command = plan

  assert {
    condition     = hcloud_server.flapi.server_type == "cx22"
    error_message = "Default server_type should be cx22."
  }

  assert {
    condition     = hcloud_server.flapi.location == "nbg1"
    error_message = "Default location should be nbg1."
  }

  assert {
    condition     = hcloud_server.flapi.image == "docker-ce"
    error_message = "Hetzner server should use docker-ce image."
  }

  assert {
    condition     = strcontains(hcloud_server.flapi.user_data, "ghcr.io/datazoode/flapi:latest")
    error_message = "cloud-init must run the default flapi container image."
  }

  assert {
    condition     = strcontains(hcloud_server.flapi.user_data, "FLAPI_EXTENSIONS_OFFLINE=1")
    error_message = "cloud-init must set FLAPI_EXTENSIONS_OFFLINE=1 by default."
  }

  assert {
    condition     = strcontains(hcloud_server.flapi.user_data, "FLAPI_EXTERNAL_ACCESS_FLOOR=restricted")
    error_message = "cloud-init must set FLAPI_EXTERNAL_ACCESS_FLOOR=restricted by default."
  }

  assert {
    condition     = strcontains(hcloud_server.flapi.user_data, "/health/live")
    error_message = "docker-compose healthcheck must probe /health/live (never /health)."
  }

  assert {
    condition     = !strcontains(hcloud_server.flapi.user_data, "--config-service")
    error_message = "config-service must be disabled by default."
  }

  assert {
    condition     = !strcontains(hcloud_server.flapi.user_data, "Caddyfile")
    error_message = "Caddy TLS config should not be rendered when domain is null."
  }

  assert {
    condition     = length([for r in hcloud_firewall.flapi.rule : r if r.direction == "in" && r.port == "22"]) == 1
    error_message = "Firewall must allow inbound TCP 22."
  }

  assert {
    condition     = length([for r in hcloud_firewall.flapi.rule : r if r.direction == "in" && r.port == "80"]) == 1
    error_message = "Firewall must allow inbound TCP 80."
  }

  assert {
    condition     = length([for r in hcloud_firewall.flapi.rule : r if r.direction == "in" && r.port == "443"]) == 1
    error_message = "Firewall must allow inbound TCP 443."
  }

  assert {
    condition     = endswith(output.health_live_url, "/health/live")
    error_message = "health_live_url output must end with /health/live."
  }

  assert {
    condition     = endswith(output.mcp_url, "/mcp")
    error_message = "mcp_url output must end with /mcp."
  }
}

run "custom_image_domain_config_service_and_env" {
  command = plan

  variables {
    name                  = "analytics-api"
    flapi_image           = "ghcr.io/datazoode/flapi:v26.11.26-runtime"
    domain                = "api.example.com"
    enable_config_service = true
    config_service_token  = "super-secret-token-12345"
    external_access_floor = "full"
    extensions_offline    = false
    env_vars = {
      CUSTOM_FOO = "bar"
    }
    ssh_allowed_cidrs = ["198.51.100.0/24"]
  }

  assert {
    condition     = strcontains(hcloud_server.flapi.user_data, "ghcr.io/datazoode/flapi:v26.11.26-runtime")
    error_message = "Custom flapi_image must propagate into docker-compose.yml."
  }

  assert {
    condition     = strcontains(hcloud_server.flapi.user_data, "api.example.com") && strcontains(hcloud_server.flapi.user_data, "Caddyfile")
    error_message = "Setting domain must configure Caddy automatic TLS."
  }

  assert {
    condition     = strcontains(hcloud_server.flapi.user_data, "--config-service")
    error_message = "enable_config_service = true must pass --config-service."
  }

  assert {
    condition     = strcontains(hcloud_server.flapi.user_data, "FLAPI_CONFIG_SERVICE_TOKEN=super-secret-token-12345")
    error_message = "config_service_token must be written to env when enable_config_service = true."
  }

  assert {
    condition     = strcontains(hcloud_server.flapi.user_data, "FLAPI_EXTERNAL_ACCESS_FLOOR=full")
    error_message = "external_access_floor = full must propagate."
  }

  assert {
    condition     = strcontains(hcloud_server.flapi.user_data, "FLAPI_EXTENSIONS_OFFLINE=0")
    error_message = "extensions_offline = false must set FLAPI_EXTENSIONS_OFFLINE=0."
  }

  assert {
    condition     = strcontains(hcloud_server.flapi.user_data, "CUSTOM_FOO=bar")
    error_message = "Custom env_vars must propagate into docker-compose.yml."
  }

  assert {
    condition     = output.endpoint_url == "https://api.example.com"
    error_message = "endpoint_url should use https://<domain> when domain is set."
  }

  assert {
    condition     = output.health_live_url == "https://api.example.com/health/live"
    error_message = "health_live_url should use https://<domain>/health/live when domain is set."
  }

  assert {
    condition     = output.mcp_url == "https://api.example.com/mcp"
    error_message = "mcp_url should use https://<domain>/mcp when domain is set."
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
