output "endpoint_url" {
  description = "Base URL of the deployed flAPI server."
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

output "server_id" {
  description = "Hetzner Cloud server ID."
  value       = hcloud_server.flapi.id
}

output "ipv4_address" {
  description = "Public IPv4 address of the Hetzner Cloud server."
  value       = hcloud_server.flapi.ipv4_address
}

output "ipv6_address" {
  description = "Public IPv6 address of the Hetzner Cloud server."
  value       = hcloud_server.flapi.ipv6_address
}

output "firewall_id" {
  description = "Hetzner Cloud firewall ID."
  value       = hcloud_firewall.flapi.id
}
