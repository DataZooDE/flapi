output "endpoint_url" {
  description = "Base URL of the deployed flAPI Service or Ingress."
  value       = local.endpoint_url
}

output "health_live_url" {
  description = "Liveness probe URL (/health/live)."
  value       = "${local.endpoint_url}/health/live"
}

output "mcp_url" {
  description = "MCP JSON-RPC endpoint URL (/mcp)."
  value       = "${local.endpoint_url}/mcp"
}

output "namespace" {
  description = "Kubernetes namespace containing flAPI resources."
  value       = local.namespace
}

output "deployment_name" {
  description = "Name of the Kubernetes Deployment."
  value       = kubernetes_deployment_v1.flapi.metadata[0].name
}

output "service_name" {
  description = "Name of the Kubernetes Service."
  value       = kubernetes_service_v1.flapi.metadata[0].name
}

output "config_map_name" {
  description = "Name of the ConfigMap holding flAPI configuration (null when using remote_config_url)."
  value       = local.mount_config_map ? kubernetes_config_map_v1.config[0].metadata[0].name : null
}

output "ingress_name" {
  description = "Name of the Kubernetes Ingress (null when ingress_host is not set)."
  value       = var.ingress_host != null ? kubernetes_ingress_v1.flapi[0].metadata[0].name : null
}
