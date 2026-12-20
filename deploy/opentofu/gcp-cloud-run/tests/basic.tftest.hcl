mock_provider "google" {}
mock_provider "time" {}

variables {
  project_id = "test-flapi-project"
}

run "defaults_and_health_probe" {
  command = plan

  assert {
    condition     = google_cloud_run_v2_service.flapi.template[0].containers[0].image == "ghcr.io/datazoode/flapi:latest"
    error_message = "Expected default flapi image ghcr.io/datazoode/flapi:latest"
  }

  assert {
    condition     = contains([for e in google_cloud_run_v2_service.flapi.template[0].containers[0].env : "${e.name}=${e.value}"], "FLAPI_EXTENSIONS_OFFLINE=1")
    error_message = "Expected FLAPI_EXTENSIONS_OFFLINE=1 in container env"
  }

  assert {
    condition     = contains([for e in google_cloud_run_v2_service.flapi.template[0].containers[0].env : "${e.name}=${e.value}"], "FLAPI_EXTERNAL_ACCESS_FLOOR=restricted")
    error_message = "Expected FLAPI_EXTERNAL_ACCESS_FLOOR=restricted in container env"
  }

  assert {
    condition     = google_cloud_run_v2_service.flapi.template[0].containers[0].startup_probe[0].http_get[0].path == "/health/live"
    error_message = "Expected startup_probe http_get path to be /health/live"
  }

  assert {
    condition     = google_cloud_run_v2_service.flapi.template[0].containers[0].liveness_probe[0].http_get[0].path == "/health/live"
    error_message = "Expected liveness_probe http_get path to be /health/live"
  }

  assert {
    condition     = length(google_cloud_run_v2_job.ducklake_refresh) == 0
    error_message = "Expected DuckLake refresh job to be disabled by default"
  }

  assert {
    condition     = length(google_cloud_run_v2_service_iam_member.public) == 1
    error_message = "Expected unauthenticated IAM binding to be enabled by default"
  }

  assert {
    condition     = length(google_project_service.run) == 1
    error_message = "Expected run.googleapis.com to be enabled by default"
  }

  assert {
    condition     = time_sleep.iam_propagation.create_duration == "30s"
    error_message = "Expected 30s IAM propagation wait before launching Cloud Run"
  }
}

run "custom_image_config_service_env_and_refresh_job" {
  command = plan

  variables {
    name                        = "analytics-api"
    flapi_image                 = "ghcr.io/datazoode/flapi:v1.2.3-runtime"
    enable_config_service       = true
    config_service_token        = "super-secret-token"
    always_allocate_cpu         = true
    allow_unauthenticated       = false
    enable_ducklake_refresh_job = true
    env_vars = {
      DB_SCHEMA = "prod"
      LOG_LEVEL = "debug"
    }
    remote_config_url = "gs://my-bucket/flapi.yaml"
  }

  assert {
    condition     = google_cloud_run_v2_service.flapi.template[0].containers[0].image == "ghcr.io/datazoode/flapi:v1.2.3-runtime"
    error_message = "Expected custom flapi_image to propagate"
  }

  assert {
    condition     = contains(google_cloud_run_v2_service.flapi.template[0].containers[0].args, "--config-service")
    error_message = "Expected --config-service arg when enable_config_service = true"
  }

  assert {
    condition     = contains([for e in google_cloud_run_v2_service.flapi.template[0].containers[0].env : "${e.name}=${e.value}"], "FLAPI_CONFIG_SERVICE_TOKEN=super-secret-token")
    error_message = "Expected FLAPI_CONFIG_SERVICE_TOKEN env var when token is provided"
  }

  assert {
    condition     = contains([for e in google_cloud_run_v2_service.flapi.template[0].containers[0].env : "${e.name}=${e.value}"], "DB_SCHEMA=prod")
    error_message = "Expected custom env_vars to propagate"
  }

  assert {
    condition     = contains([for e in google_cloud_run_v2_service.flapi.template[0].containers[0].env : "${e.name}=${e.value}"], "FLAPI_CONFIG=gs://my-bucket/flapi.yaml")
    error_message = "Expected remote_config_url to set FLAPI_CONFIG"
  }

  assert {
    condition     = google_cloud_run_v2_service.flapi.template[0].containers[0].resources[0].cpu_idle == false
    error_message = "Expected cpu_idle = false when always_allocate_cpu = true"
  }

  assert {
    condition     = length(google_cloud_run_v2_service_iam_member.public) == 0
    error_message = "Expected public IAM binding to be omitted when allow_unauthenticated = false"
  }

  assert {
    condition     = length(google_cloud_run_v2_job.ducklake_refresh) == 1
    error_message = "Expected DuckLake refresh job when enable_ducklake_refresh_job = true"
  }

  assert {
    condition     = google_cloud_run_v2_job.ducklake_refresh[0].template[0].template[0].containers[0].args == tolist(["cache", "refresh", "-c", "gs://my-bucket/flapi.yaml", "--all"])
    error_message = "Expected refresh job args to run flapi cache refresh --all"
  }

  assert {
    condition     = length(google_cloud_scheduler_job.ducklake_refresh) == 1
    error_message = "Expected Cloud Scheduler job when enable_ducklake_refresh_job = true"
  }
}

run "invalid_external_access_floor_rejected" {
  command = plan

  variables {
    external_access_floor = "invalid"
  }

  expect_failures = [
    var.external_access_floor,
  ]
}
