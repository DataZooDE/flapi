locals {
  use_inline_starter = var.config_dir == null && var.remote_config_url == null
  mount_local_config = var.config_dir != null || local.use_inline_starter
  flapi_config_path  = var.remote_config_url != null ? var.remote_config_url : "/app/config/flapi.yaml"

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

  uploaded_files_b64 = var.config_dir != null ? {
    for rel_path in fileset(var.config_dir, "**") :
    rel_path => filebase64("${var.config_dir}/${rel_path}")
  } : {}

  config_files_b64 = local.use_inline_starter ? {
    for k, v in local.starter_files : k => base64encode(v)
  } : local.uploaded_files_b64

  flapi_args = concat(
    ["-c", local.flapi_config_path, "--port", "8080"],
    var.enable_config_service ? ["--config-service"] : []
  )

  base_env = {
    FLAPI_CONFIG                = local.flapi_config_path
    FLAPI_PORT                  = "8080"
    FLAPI_EXTENSIONS_OFFLINE    = var.extensions_offline ? "1" : "0"
    FLAPI_EXTERNAL_ACCESS_FLOOR = var.external_access_floor
  }

  config_service_env = (var.enable_config_service && var.config_service_token != null) ? {
    FLAPI_CONFIG_SERVICE_TOKEN = var.config_service_token
  } : {}

  env_map = merge(local.base_env, local.config_service_env, var.env_vars)

  endpoint_url = var.domain != null ? "https://${var.domain}" : "http://${hcloud_server.flapi.ipv4_address}"
}

resource "hcloud_firewall" "flapi" {
  name = "${var.name}-fw"

  rule {
    description = "Allow SSH"
    direction   = "in"
    protocol    = "tcp"
    port        = "22"
    source_ips  = var.ssh_allowed_cidrs
  }

  rule {
    description = "Allow HTTP"
    direction   = "in"
    protocol    = "tcp"
    port        = "80"
    source_ips  = ["0.0.0.0/0", "::/0"]
  }

  rule {
    description = "Allow HTTPS"
    direction   = "in"
    protocol    = "tcp"
    port        = "443"
    source_ips  = ["0.0.0.0/0", "::/0"]
  }
}

resource "hcloud_server" "flapi" {
  name         = var.name
  image        = "docker-ce"
  server_type  = var.server_type
  location     = var.location
  ssh_keys     = var.ssh_keys
  firewall_ids = [tonumber(hcloud_firewall.flapi.id)]

  user_data = templatefile("${path.module}/templates/cloud-init.yaml.tftpl", {
    flapi_image        = var.flapi_image
    flapi_args         = local.flapi_args
    env_map            = local.env_map
    domain             = var.domain
    mount_local_config = local.mount_local_config
    config_files_b64   = local.config_files_b64
  })

  labels = {
    app        = "flapi"
    managed-by = "opentofu"
  }
}
