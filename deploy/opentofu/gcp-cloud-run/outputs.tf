output "endpoint_url" {
  description = "Base HTTPS URL of the deployed flAPI Cloud Run service."
  value       = google_cloud_run_v2_service.flapi.uri
}

output "health_live_url" {
  description = "Liveness probe endpoint URL."
  value       = "${google_cloud_run_v2_service.flapi.uri}/health/live"
}

output "mcp_url" {
  description = "MCP endpoint URL."
  value       = "${google_cloud_run_v2_service.flapi.uri}/mcp"
}

output "service_name" {
  description = "Cloud Run v2 service name."
  value       = google_cloud_run_v2_service.flapi.name
}

output "service_account_email" {
  description = "Dedicated service account email attached to the Cloud Run service (and optional refresh job)."
  value       = google_service_account.flapi.email
}

output "config_bucket_name" {
  description = "GCS bucket holding uploaded flAPI configuration files (null when only remote_config_url is used)."
  value       = local.use_bucket ? google_storage_bucket.config[0].name : null
}

output "ducklake_refresh_job_name" {
  description = "Name of the optional Cloud Run v2 DuckLake refresh job (null when disabled)."
  value       = var.enable_ducklake_refresh_job ? google_cloud_run_v2_job.ducklake_refresh[0].name : null
}
