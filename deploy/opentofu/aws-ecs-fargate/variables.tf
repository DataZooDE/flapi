variable "region" {
  description = "AWS region where resources will be created."
  type        = string
  default     = "eu-central-1"
}

variable "vpc_id" {
  description = "VPC ID for the ALB, target group, and security groups."
  type        = string
}

variable "subnet_ids" {
  description = "Subnet IDs for the ECS Fargate tasks (and ALB fallback when public_subnet_ids is null)."
  type        = list(string)
}

variable "public_subnet_ids" {
  description = "Optional public subnet IDs for the ALB. Falls back to subnet_ids when null."
  type        = list(string)
  default     = null
}

variable "acm_certificate_arn" {
  description = "Optional ACM certificate ARN to enable an HTTPS (443) listener on the ALB."
  type        = string
  default     = null
}

variable "name" {
  description = "Resource, ECS cluster, and service name prefix."
  type        = string
  default     = "flapi"
}

variable "flapi_image" {
  description = "Container image for flAPI (pulls directly from GHCR without requiring ECR mirroring)."
  type        = string
  default     = "ghcr.io/datazoode/flapi:latest"
}

variable "config_dir" {
  description = "Local directory containing flapi.yaml and sqls/ to upload to S3."
  type        = string
  default     = null
}

variable "remote_config_url" {
  description = "Optional remote s3:// URL to flapi.yaml."
  type        = string
  default     = null
}

variable "cpu" {
  description = "Fargate task CPU units (for example 256, 512, 1024 for 1 vCPU, 2048 for 2 vCPU)."
  type        = number
  default     = 1024
}

variable "memory" {
  description = "Fargate task memory in MiB (for example 2048 for 2 GiB)."
  type        = number
  default     = 2048
}

variable "min_replicas" {
  description = "Desired and minimum number of ECS Fargate tasks."
  type        = number
  default     = 1
}

variable "max_replicas" {
  description = "Maximum number of ECS Fargate tasks for auto-scaling."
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
