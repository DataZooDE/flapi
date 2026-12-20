variable "name" {
  description = "Logical name prefix for Fly.io resources (machine name / labels)."
  type        = string
  default     = "flapi"
}

variable "flapi_image" {
  description = "flAPI container image to deploy (bake your config into a custom image or combine with remote_config_url)."
  type        = string
  default     = "ghcr.io/datazoode/flapi:latest"
}

variable "config_dir" {
  description = "Reserved for shared module interface parity. Fly.io Machines do not accept direct host uploads via API; bake config_dir into flapi_image, place it on the /data volume, or set remote_config_url."
  type        = string
  default     = null
}

variable "remote_config_url" {
  description = "Optional remote URL (s3://, gs://, az://) for flapi.yaml."
  type        = string
  default     = null
}

variable "env_vars" {
  description = "Additional environment variables passed to the Fly.io machine."
  type        = map(string)
  default     = {}
}

variable "enable_config_service" {
  description = "Enable the runtime configuration REST API and MCP tools (--config-service)."
  type        = bool
  default     = false
}

variable "config_service_token" {
  description = "Bearer token for --config-service (passed via FLAPI_CONFIG_SERVICE_TOKEN env var; leave null and run `fly secrets set FLAPI_CONFIG_SERVICE_TOKEN=...` to avoid storing it in state)."
  type        = string
  default     = null
  sensitive   = true
}

variable "external_access_floor" {
  description = "Operator floor for DuckDB external access (FLAPI_EXTERNAL_ACCESS_FLOOR)."
  type        = string
  default     = "restricted"

  validation {
    condition     = contains(["full", "restricted"], var.external_access_floor)
    error_message = "external_access_floor must be either \"full\" or \"restricted\"."
  }
}

variable "extensions_offline" {
  description = "Set FLAPI_EXTENSIONS_OFFLINE=1 so missing DuckDB extensions fail fast instead of downloading."
  type        = bool
  default     = true
}

variable "app_name" {
  description = "Globally unique Fly.io application name."
  type        = string
  default     = "flapi-app"
}

variable "org_slug" {
  description = "Fly.io organization slug."
  type        = string
  default     = "personal"
}

variable "region" {
  description = "Primary Fly.io region code (e.g. fra, ams, iad, sjc)."
  type        = string
  default     = "fra"
}

variable "cpus" {
  description = "Number of vCPUs allocated to the Fly.io machine."
  type        = number
  default     = 2
}

variable "memory_mb" {
  description = "Memory allocated to the Fly.io machine in MB."
  type        = number
  default     = 2048
}

variable "cpu_kind" {
  description = "Fly.io CPU kind (shared or performance)."
  type        = string
  default     = "shared"

  validation {
    condition     = contains(["shared", "performance"], var.cpu_kind)
    error_message = "cpu_kind must be either \"shared\" or \"performance\"."
  }
}

variable "volume_size_gb" {
  description = "Size of the persistent volume mounted at /data in GB (0 disables volume creation)."
  type        = number
  default     = 1
}
