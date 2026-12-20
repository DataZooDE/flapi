locals {
  namespace          = var.create_namespace ? kubernetes_namespace_v1.flapi[0].metadata[0].name : var.namespace
  use_inline_starter = var.config_dir == null && var.remote_config_url == null
  mount_config_map   = var.config_dir != null || local.use_inline_starter
  flapi_config_path  = var.remote_config_url != null ? var.remote_config_url : "/app/config/flapi.yaml"

  labels = {
    "app.kubernetes.io/name"       = var.name
    "app.kubernetes.io/managed-by" = "opentofu"
  }

  starter_files = {
    "flapi.yaml" = <<-YAML
      project-name: ${var.name}
      project-description: Starter flAPI project provisioned by OpenTofu

      template:
        path: './sqls'
        environment-whitelist:
          - '^FLAPI_.*'

      connections:
        starter:
          properties:
            note: 'inline-starter'
    YAML

    "sqls/hello.yaml" = <<-YAML
      url-path: /hello
      method: GET
      template-source: hello.sql
      connection: [starter]
      mcp-tool:
        name: hello_flapi
        description: Return a greeting from the deployed flAPI server.
    YAML

    "sqls/hello.sql" = <<-SQL
      SELECT
        'hello' AS message,
        '{{#params.name}}{{{ params.name }}}{{/params.name}}{{^params.name}}world{{/params.name}}' AS target,
        current_timestamp AS served_at
    SQL
  }

  raw_config_files = var.config_dir != null ? {
    for rel_path in fileset(var.config_dir, "**") :
    rel_path => file("${var.config_dir}/${rel_path}")
  } : (local.use_inline_starter ? local.starter_files : {})

  # ConfigMap keys cannot contain '/'; map nested paths deterministically for volume items.
  config_map_data = {
    for rel_path, content in local.raw_config_files :
    replace(rel_path, "/", "__") => content
  }

  config_map_items = [
    for rel_path in sort(keys(local.raw_config_files)) : {
      key  = replace(rel_path, "/", "__")
      path = rel_path
    }
  ]

  flapi_args = concat(
    ["-c", local.flapi_config_path, "--port", "8080"],
    var.enable_config_service ? ["--config-service"] : []
  )

  base_env = {
    HOME                        = "/tmp"
    FLAPI_CONFIG                = local.flapi_config_path
    FLAPI_PORT                  = "8080"
    FLAPI_EXTENSIONS_OFFLINE    = var.extensions_offline ? "1" : "0"
    FLAPI_EXTERNAL_ACCESS_FLOOR = var.external_access_floor
  }

  merged_env = merge(local.base_env, var.env_vars)

  create_token_secret = var.enable_config_service && var.config_service_token != null

  endpoint_scheme = var.tls_secret_name != null ? "https" : "http"
  endpoint_url    = var.ingress_host != null ? "${local.endpoint_scheme}://${var.ingress_host}" : "http://${var.name}.${local.namespace}.svc.cluster.local:8080"
}

resource "kubernetes_namespace_v1" "flapi" {
  count = var.create_namespace ? 1 : 0

  metadata {
    name   = var.namespace
    labels = local.labels
  }
}

resource "kubernetes_config_map_v1" "config" {
  count = local.mount_config_map ? 1 : 0

  metadata {
    name      = "${var.name}-config"
    namespace = local.namespace
    labels    = local.labels
  }

  data = local.config_map_data
}

resource "kubernetes_secret_v1" "config_service_token" {
  count = local.create_token_secret ? 1 : 0

  metadata {
    name      = "${var.name}-config-service"
    namespace = local.namespace
    labels    = local.labels
  }

  data = {
    FLAPI_CONFIG_SERVICE_TOKEN = var.config_service_token
  }
}

resource "kubernetes_deployment_v1" "flapi" {
  metadata {
    name      = var.name
    namespace = local.namespace
    labels    = local.labels
  }

  spec {
    replicas = var.replicas

    selector {
      match_labels = {
        "app.kubernetes.io/name" = var.name
      }
    }

    template {
      metadata {
        labels = local.labels
        annotations = local.mount_config_map ? {
          "flapi.io/config-checksum" = sha256(jsonencode(local.config_map_data))
        } : {}
      }

      spec {
        security_context {
          run_as_non_root = true
          run_as_user     = 65532
          run_as_group    = 65532
          fs_group        = 65532
        }

        container {
          name  = "flapi"
          image = var.flapi_image
          args  = local.flapi_args

          port {
            name           = "http"
            container_port = 8080
            protocol       = "TCP"
          }

          dynamic "env" {
            for_each = local.merged_env
            content {
              name  = env.key
              value = env.value
            }
          }

          dynamic "env" {
            for_each = local.create_token_secret ? [1] : []
            content {
              name = "FLAPI_CONFIG_SERVICE_TOKEN"
              value_from {
                secret_key_ref {
                  name = kubernetes_secret_v1.config_service_token[0].metadata[0].name
                  key  = "FLAPI_CONFIG_SERVICE_TOKEN"
                }
              }
            }
          }

          resources {
            requests = {
              cpu    = var.cpu_request
              memory = var.memory_request
            }
            limits = {
              cpu    = var.cpu_limit
              memory = var.memory_limit
            }
          }

          security_context {
            allow_privilege_escalation = false
            capabilities {
              drop = ["ALL"]
            }
          }

          liveness_probe {
            http_get {
              path = "/health/live"
              port = "http"
            }
            initial_delay_seconds = 10
            period_seconds        = 15
            timeout_seconds       = 5
            failure_threshold     = 3
          }

          readiness_probe {
            http_get {
              path = "/health"
              port = "http"
            }
            initial_delay_seconds = 5
            period_seconds        = 10
            timeout_seconds       = 5
            failure_threshold     = 3
          }

          volume_mount {
            name       = "tmp"
            mount_path = "/tmp"
          }

          dynamic "volume_mount" {
            for_each = local.mount_config_map ? [1] : []
            content {
              name       = "config"
              mount_path = "/app/config"
              read_only  = true
            }
          }
        }

        volume {
          name = "tmp"
          empty_dir {}
        }

        dynamic "volume" {
          for_each = local.mount_config_map ? [1] : []
          content {
            name = "config"
            config_map {
              name = kubernetes_config_map_v1.config[0].metadata[0].name
              dynamic "items" {
                for_each = local.config_map_items
                content {
                  key  = items.value.key
                  path = items.value.path
                }
              }
            }
          }
        }
      }
    }
  }
}

resource "kubernetes_service_v1" "flapi" {
  metadata {
    name      = var.name
    namespace = local.namespace
    labels    = local.labels
  }

  spec {
    selector = {
      "app.kubernetes.io/name" = var.name
    }

    port {
      name        = "http"
      port        = 8080
      target_port = "http"
      protocol    = "TCP"
    }

    type = "ClusterIP"
  }
}

resource "kubernetes_horizontal_pod_autoscaler_v2" "flapi" {
  count = var.enable_hpa ? 1 : 0

  metadata {
    name      = var.name
    namespace = local.namespace
    labels    = local.labels
  }

  spec {
    min_replicas = var.min_replicas
    max_replicas = var.max_replicas

    scale_target_ref {
      api_version = "apps/v1"
      kind        = "Deployment"
      name        = kubernetes_deployment_v1.flapi.metadata[0].name
    }

    metric {
      type = "Resource"
      resource {
        name = "cpu"
        target {
          type                = "Utilization"
          average_utilization = 70
        }
      }
    }
  }
}

resource "kubernetes_ingress_v1" "flapi" {
  count = var.ingress_host != null ? 1 : 0

  metadata {
    name      = var.name
    namespace = local.namespace
    labels    = local.labels
  }

  spec {
    ingress_class_name = var.ingress_class_name

    dynamic "tls" {
      for_each = var.tls_secret_name != null ? [1] : []
      content {
        hosts       = [var.ingress_host]
        secret_name = var.tls_secret_name
      }
    }

    rule {
      host = var.ingress_host

      http {
        path {
          path      = "/"
          path_type = "Prefix"

          backend {
            service {
              name = kubernetes_service_v1.flapi.metadata[0].name
              port {
                name = "http"
              }
            }
          }
        }
      }
    }
  }
}
