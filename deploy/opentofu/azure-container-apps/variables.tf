variable "location" {
  description = "Azure region for all resources."
  type        = string
  default     = "westeurope"
}

variable "resource_group_name" {
  description = "Name of the Azure resource group to create or reuse."
  type        = string
}

variable "create_resource_group" {
  description = "Create the resource group when true, or look up an existing one when false."
  type        = bool
  default     = true
}

variable "name" {
  description = "Resource and Container App name prefix."
  type        = string
  default     = "flapi"
}

variable "flapi_image" {
  description = "Container image for flAPI (override with :v<version>-runtime for BigQuery)."
  type        = string
  default     = "ghcr.io/datazoode/flapi:latest"
}

variable "config_dir" {
  description = "Local directory containing flapi.yaml and sqls/ to upload to Azure Blob Storage."
  type        = string
  default     = null
}

variable "remote_config_url" {
  description = "Optional remote az:// URL to flapi.yaml."
  type        = string
  default     = null
}

variable "cpu" {
  description = "Allocated vCPUs for the Container App (for example 0.5, 1, 2)."
  type        = number
  default     = 1
}

variable "memory" {
  description = "Allocated memory for the Container App (for example \"2Gi\")."
  type        = string
  default     = "2Gi"
}

variable "min_replicas" {
  description = "Minimum number of Container App replicas."
  type        = number
  default     = 0
}

variable "max_replicas" {
  description = "Maximum number of Container App replicas."
  type        = number
  default     = 5
}

variable "env_vars" {
  description = "Additional environment variables passed to the flAPI container."
  type        = map(string)
  default     = {}
}

variable "enable_config_service" {
  description = "Enable the runtime configuration service API (--config-service)."
  type        = bool
  default     = false
}

variable "config_service_token" {
  description = "Authentication token for the configuration service API (FLAPI_CONFIG_SERVICE_TOKEN)."
  type        = string
  default     = null
  sensitive   = true
}

variable "external_access_floor" {
  description = "Minimum external-access policy floor enforced via FLAPI_EXTERNAL_ACCESS_FLOOR."
  type        = string
  default     = "restricted"

  validation {
    condition     = contains(["full", "restricted"], var.external_access_floor)
    error_message = "external_access_floor must be either \"full\" or \"restricted\"."
  }
}

variable "extensions_offline" {
  description = "Prevent runtime DuckDB extension downloads (sets FLAPI_EXTENSIONS_OFFLINE=1)."
  type        = bool
  default     = true
}
