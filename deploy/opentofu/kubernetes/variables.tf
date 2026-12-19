variable "name" {
  description = "Resource name prefix for the Kubernetes Deployment, Service, ConfigMap, HPA, and Ingress."
  type        = string
  default     = "flapi"
}

variable "flapi_image" {
  description = "flAPI container image to deploy (override with :v<ver>-runtime for BigQuery)."
  type        = string
  default     = "ghcr.io/datazoode/flapi:latest"
}

variable "config_dir" {
  description = "Local path to a flAPI configuration directory (flapi.yaml, sqls/, data/) loaded into a ConfigMap."
  type        = string
  default     = null
}

variable "remote_config_url" {
  description = "Optional remote URL (s3://, gs://, az://) for flapi.yaml when not mounting a ConfigMap."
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
  description = "Bearer token for --config-service (stored in a Kubernetes Secret and injected via FLAPI_CONFIG_SERVICE_TOKEN)."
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

variable "namespace" {
  description = "Target Kubernetes namespace."
  type        = string
  default     = "flapi"
}

variable "create_namespace" {
  description = "Whether to create the target namespace."
  type        = bool
  default     = true
}

variable "replicas" {
  description = "Initial Deployment replica count (ignored by HPA once active)."
  type        = number
  default     = 2
}

variable "min_replicas" {
  description = "Minimum replica count for the HorizontalPodAutoscaler."
  type        = number
  default     = 2
}

variable "max_replicas" {
  description = "Maximum replica count for the HorizontalPodAutoscaler."
  type        = number
  default     = 10
}

variable "enable_hpa" {
  description = "Create a HorizontalPodAutoscaler (autoscaling/v2)."
  type        = bool
  default     = true
}

variable "cpu_request" {
  description = "Container CPU request."
  type        = string
  default     = "500m"
}

variable "cpu_limit" {
  description = "Container CPU limit."
  type        = string
  default     = "2"
}

variable "memory_request" {
  description = "Container memory request."
  type        = string
  default     = "1Gi"
}

variable "memory_limit" {
  description = "Container memory limit."
  type        = string
  default     = "2Gi"
}

variable "ingress_host" {
  description = "Optional hostname to expose via an Ingress v1 resource."
  type        = string
  default     = null
}

variable "ingress_class_name" {
  description = "IngressClass name for the Ingress resource."
  type        = string
  default     = "nginx"
}

variable "tls_secret_name" {
  description = "Optional TLS Secret name for HTTPS termination on the Ingress."
  type        = string
  default     = null
}
