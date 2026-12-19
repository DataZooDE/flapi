output "endpoint_url" {
  description = "Public HTTPS URL of the Fly.io app."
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

output "app_id" {
  description = "Fly.io application ID."
  value       = fly_app.flapi.id
}

output "app_name" {
  description = "Fly.io application name."
  value       = fly_app.flapi.name
}

output "machine_id" {
  description = "Fly.io machine ID."
  value       = fly_machine.flapi.id
}

output "volume_id" {
  description = "Fly.io persistent volume ID (null when volume_size_gb = 0)."
  value       = var.volume_size_gb > 0 ? fly_volume.data[0].id : null
}
