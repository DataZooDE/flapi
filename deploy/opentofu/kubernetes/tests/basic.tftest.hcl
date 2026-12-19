mock_provider "kubernetes" {}

run "defaults" {
  command = plan

  assert {
    condition     = length(kubernetes_namespace_v1.flapi) == 1
    error_message = "Namespace should be created by default."
  }

  assert {
    condition     = kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].container[0].image == "ghcr.io/datazoode/flapi:latest"
    error_message = "Default container image must be ghcr.io/datazoode/flapi:latest."
  }

  assert {
    condition = anytrue([
      for e in kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].container[0].env :
      e.name == "FLAPI_EXTENSIONS_OFFLINE" && e.value == "1"
    ])
    error_message = "Container must set FLAPI_EXTENSIONS_OFFLINE=1 by default."
  }

  assert {
    condition = anytrue([
      for e in kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].container[0].env :
      e.name == "FLAPI_EXTERNAL_ACCESS_FLOOR" && e.value == "restricted"
    ])
    error_message = "Container must set FLAPI_EXTERNAL_ACCESS_FLOOR=restricted by default."
  }

  assert {
    condition     = kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].container[0].liveness_probe[0].http_get[0].path == "/health/live"
    error_message = "Liveness probe must target /health/live."
  }

  assert {
    condition     = kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].container[0].readiness_probe[0].http_get[0].path == "/health"
    error_message = "Readiness probe must target /health."
  }

  assert {
    condition     = kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].security_context[0].run_as_non_root == true
    error_message = "Pod securityContext must enforce run_as_non_root = true."
  }

  assert {
    condition     = length(kubernetes_horizontal_pod_autoscaler_v2.flapi) == 1
    error_message = "HPA v2 should be enabled by default."
  }

  assert {
    condition     = length(kubernetes_ingress_v1.flapi) == 0
    error_message = "Ingress should not be created when ingress_host is null."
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

run "custom_image_config_service_ingress_and_env" {
  command = plan

  variables {
    name                  = "data-api"
    namespace             = "analytics"
    create_namespace      = false
    flapi_image           = "ghcr.io/datazoode/flapi:v26.11.26-runtime"
    enable_config_service = true
    config_service_token  = "k8s-secret-token-12345"
    external_access_floor = "full"
    extensions_offline    = false
    env_vars = {
      CUSTOM_ENV = "enabled"
    }
    ingress_host    = "flapi.example.com"
    tls_secret_name = "flapi-tls"
    enable_hpa      = false
  }

  assert {
    condition     = length(kubernetes_namespace_v1.flapi) == 0
    error_message = "Namespace should not be created when create_namespace = false."
  }

  assert {
    condition     = kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].container[0].image == "ghcr.io/datazoode/flapi:v26.11.26-runtime"
    error_message = "Custom flapi_image must propagate to Deployment container."
  }

  assert {
    condition     = contains(kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].container[0].args, "--config-service")
    error_message = "enable_config_service = true must pass --config-service in args."
  }

  assert {
    condition     = length(kubernetes_secret_v1.config_service_token) == 1
    error_message = "Secret must be created for config_service_token when enable_config_service = true."
  }

  assert {
    condition = anytrue([
      for e in kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].container[0].env :
      e.name == "FLAPI_CONFIG_SERVICE_TOKEN"
    ])
    error_message = "FLAPI_CONFIG_SERVICE_TOKEN env var must be wired when config_service_token is set."
  }

  assert {
    condition = anytrue([
      for e in kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].container[0].env :
      e.name == "FLAPI_EXTERNAL_ACCESS_FLOOR" && e.value == "full"
    ])
    error_message = "external_access_floor = full must propagate."
  }

  assert {
    condition = anytrue([
      for e in kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].container[0].env :
      e.name == "FLAPI_EXTENSIONS_OFFLINE" && e.value == "0"
    ])
    error_message = "extensions_offline = false must set FLAPI_EXTENSIONS_OFFLINE=0."
  }

  assert {
    condition = anytrue([
      for e in kubernetes_deployment_v1.flapi.spec[0].template[0].spec[0].container[0].env :
      e.name == "CUSTOM_ENV" && e.value == "enabled"
    ])
    error_message = "Custom env_vars must propagate to container env."
  }

  assert {
    condition     = length(kubernetes_horizontal_pod_autoscaler_v2.flapi) == 0
    error_message = "HPA should be omitted when enable_hpa = false."
  }

  assert {
    condition     = length(kubernetes_ingress_v1.flapi) == 1
    error_message = "Ingress should be created when ingress_host is set."
  }

  assert {
    condition     = output.endpoint_url == "https://flapi.example.com"
    error_message = "endpoint_url should use https://<ingress_host> when TLS secret is configured."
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
