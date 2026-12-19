variable "name" {
  description = "Resource name prefix for the Hetzner server and firewall."
  type        = string
  default     = "flapi"
}

variable "flapi_image" {
  description = "flAPI container image to deploy (override with :v<ver>-runtime for BigQuery)."
  type        = string
  default     = "ghcr.io/datazoode/flapi:latest"
}

variable "config_dir" {
  description = "Local path to a flAPI configuration directory (flapi.yaml, sqls/, data/) embedded via cloud-init."
  type        = string
  default     = null
}

variable "remote_config_url" {
  description = "Optional remote URL (s3://, gs://, az://) for flapi.yaml when not uploading config_dir."
  type        = string
  default     = null
}

variable "env_vars" {
  description = "Additional environment variables passed to the flAPI container."
  type        = map(string)
  default     = {}
}

variable "enable_config_service" {
  description = "Enable the runtime configuration REST API and MCP tools (--config-service)."
  type        = bool
  default     = false
}

variable "config_service_token" {
  description = "Bearer token for --config-service (passed via FLAPI_CONFIG_SERVICE_TOKEN)."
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

variable "location" {
  description = "Hetzner Cloud datacenter location (e.g. nbg1, fsn1, hel1, ash, hil)."
  type        = string
  default     = "nbg1"
}

variable "server_type" {
  description = "Hetzner Cloud server type."
  type        = string
  default     = "cx22"
}

variable "ssh_keys" {
  description = "List of Hetzner Cloud SSH key names or IDs attached to the server."
  type        = list(string)
  default     = []
}

variable "ssh_allowed_cidrs" {
  description = "CIDR blocks allowed to reach SSH (TCP 22)."
  type        = list(string)
  default     = ["0.0.0.0/0", "::/0"]
}

variable "domain" {
  description = "Optional DNS domain pointing at this server. When set, Caddy terminates automatic Let's Encrypt TLS on ports 80/443."
  type        = string
  default     = null
}
