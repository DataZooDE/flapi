variable "project_id" {
  description = "GCP project ID where resources will be created."
  type        = string
}

variable "region" {
  description = "GCP region for the Cloud Run service, GCS bucket, and optional scheduler job."
  type        = string
  default     = "europe-west1"
}

variable "name" {
  description = "Resource and Cloud Run service name prefix."
  type        = string
  default     = "flapi"
}

variable "flapi_image" {
  description = "Container image for flAPI (override with :v<version>-runtime for BigQuery)."
  type        = string
  default     = "ghcr.io/datazoode/flapi:latest"
}

variable "config_dir" {
  description = "Local directory containing flapi.yaml and sqls/ to upload to GCS and mount at /config."
  type        = string
  default     = null
}

variable "remote_config_url" {
  description = "Optional remote gs:// URL to flapi.yaml (skips creating a local-upload config bucket when config_dir is null)."
  type        = string
  default     = null
}

variable "cpu" {
  description = "CPU limit for the Cloud Run container (for example \"1\" or \"2\")."
  type        = string
  default     = "1"
}

variable "memory" {
  description = "Memory limit for the Cloud Run container (for example \"2Gi\")."
  type        = string
  default     = "2Gi"
}

variable "min_replicas" {
  description = "Minimum number of Cloud Run instances."
  type        = number
  default     = 0
}

variable "max_replicas" {
  description = "Maximum number of Cloud Run instances."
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

variable "allow_unauthenticated" {
  description = "Grant roles/run.invoker to allUsers for public HTTP access."
  type        = bool
  default     = true
}

variable "always_allocate_cpu" {
  description = "Keep CPU allocated outside requests (recommended when exporting OTLP traces)."
  type        = bool
  default     = false
}

variable "enable_ducklake_refresh_job" {
  description = "Create a Cloud Run v2 Job and Cloud Scheduler trigger running `flapi cache refresh --all`."
  type        = bool
  default     = false
}

variable "ducklake_refresh_schedule" {
  description = "Cron schedule for the optional DuckLake refresh Cloud Scheduler job."
  type        = string
  default     = "0 */6 * * *"
}

variable "enable_apis" {
  description = "Enable required GCP APIs (run.googleapis.com, and cloudscheduler.googleapis.com when refresh job is enabled)."
  type        = bool
  default     = true
}

variable "iam_propagation_wait" {
  description = "Wait duration after creating the service account and IAM bindings before launching Cloud Run (avoids first-apply GCS FUSE 403)."
  type        = string
  default     = "30s"
}
