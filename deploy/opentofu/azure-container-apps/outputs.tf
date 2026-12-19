output "endpoint_url" {
  description = "Base HTTPS URL of the deployed flAPI Container App."
  value       = "https://${azurerm_container_app.flapi.ingress[0].fqdn}"
}

output "health_live_url" {
  description = "Liveness probe endpoint URL."
  value       = "https://${azurerm_container_app.flapi.ingress[0].fqdn}/health/live"
}

output "mcp_url" {
  description = "MCP endpoint URL."
  value       = "https://${azurerm_container_app.flapi.ingress[0].fqdn}/mcp"
}

output "container_app_name" {
  description = "Name of the Azure Container App."
  value       = azurerm_container_app.flapi.name
}

output "container_app_id" {
  description = "Resource ID of the Azure Container App."
  value       = azurerm_container_app.flapi.id
}

output "latest_revision_fqdn" {
  description = "FQDN of the latest revision of the Container App."
  value       = azurerm_container_app.flapi.latest_revision_fqdn
}

output "resource_group_name" {
  description = "Resource group name containing the deployed resources."
  value       = local.rg_name
}

output "storage_account_name" {
  description = "Storage account name holding uploaded config blobs (null when only remote_config_url is used)."
  value       = local.use_storage ? azurerm_storage_account.config[0].name : null
}

output "config_container_name" {
  description = "Blob container name holding uploaded config files (null when only remote_config_url is used)."
  value       = local.use_storage ? azurerm_storage_container.config[0].name : null
}

output "environment_id" {
  description = "Resource ID of the Container App Environment."
  value       = azurerm_container_app_environment.flapi.id
}
