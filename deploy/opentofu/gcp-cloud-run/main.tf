locals {
  use_bucket  = var.config_dir != null || var.remote_config_url == null
  config_path = var.remote_config_url != null ? var.remote_config_url : "/config/flapi.yaml"

  service_account_id = format("%s-sa", substr(lower(replace(var.name, "/[^a-z0-9-]/", "-")), 0, 27))
  config_bucket_name = lower(replace("${var.project_id}-${var.name}-config", "/[^a-z0-9-]/", "-"))

  config_files = var.config_dir != null ? fileset(var.config_dir, "**") : toset([])

  container_args = concat(
    [
      "-c", local.config_path,
      "--port", "8080",
      "--host", "0.0.0.0",
    ],
    var.enable_config_service ? ["--config-service"] : [],
  )

  base_env = merge(
    {
      FLAPI_CONFIG                = local.config_path
      FLAPI_EXTENSIONS_OFFLINE    = var.extensions_offline ? "1" : "0"
      FLAPI_EXTERNAL_ACCESS_FLOOR = var.external_access_floor
    },
    var.enable_config_service && var.config_service_token != null ? {
      FLAPI_CONFIG_SERVICE_TOKEN = var.config_service_token
    } : {},
    var.env_vars,
  )

  job_env = merge(
    {
      FLAPI_CONFIG                = local.config_path
      FLAPI_EXTENSIONS_OFFLINE    = var.extensions_offline ? "1" : "0"
      FLAPI_EXTERNAL_ACCESS_FLOOR = var.external_access_floor
    },
    var.env_vars,
  )
}

resource "google_project_service" "run" {
  count = var.enable_apis ? 1 : 0

  project            = var.project_id
  service            = "run.googleapis.com"
  disable_on_destroy = false
}

resource "google_project_service" "scheduler" {
  count = var.enable_apis && var.enable_ducklake_refresh_job ? 1 : 0

  project            = var.project_id
  service            = "cloudscheduler.googleapis.com"
  disable_on_destroy = false
}

resource "google_storage_bucket" "config" {
  count = local.use_bucket ? 1 : 0

  name                        = local.config_bucket_name
  project                     = var.project_id
  location                    = var.region
  uniform_bucket_level_access = true
  public_access_prevention    = "enforced"
}

resource "google_storage_bucket_object" "config_files" {
  for_each = local.config_files

  name   = each.value
  bucket = google_storage_bucket.config[0].name
  source = "${var.config_dir}/${each.value}"
}

resource "google_service_account" "flapi" {
  project      = var.project_id
  account_id   = local.service_account_id
  display_name = "${var.name} Cloud Run service account"
}

resource "google_storage_bucket_iam_member" "config_viewer" {
  count = local.use_bucket ? 1 : 0

  bucket = google_storage_bucket.config[0].name
  role   = "roles/storage.objectViewer"
  member = "serviceAccount:${google_service_account.flapi.email}"
}

resource "time_sleep" "iam_propagation" {
  create_duration = var.iam_propagation_wait

  depends_on = [
    google_project_service.run,
    google_service_account.flapi,
    google_storage_bucket_iam_member.config_viewer,
    google_storage_bucket_object.config_files,
  ]
}

resource "google_cloud_run_v2_service" "flapi" {
  name                = var.name
  project             = var.project_id
  location            = var.region
  ingress             = "INGRESS_TRAFFIC_ALL"
  deletion_protection = false

  template {
    service_account       = google_service_account.flapi.email
    execution_environment = local.use_bucket ? "EXECUTION_ENVIRONMENT_GEN2" : null

    scaling {
      min_instance_count = var.min_replicas
      max_instance_count = var.max_replicas
    }

    containers {
      image = var.flapi_image
      args  = local.container_args

      ports {
        container_port = 8080
      }

      resources {
        limits = {
          cpu    = var.cpu
          memory = var.memory
        }
        cpu_idle = !var.always_allocate_cpu
      }

      dynamic "env" {
        for_each = local.base_env
        content {
          name  = env.key
          value = env.value
        }
      }

      dynamic "volume_mounts" {
        for_each = local.use_bucket ? [1] : []
        content {
          name       = "config"
          mount_path = "/config"
        }
      }

      startup_probe {
        initial_delay_seconds = 5
        period_seconds        = 10
        timeout_seconds       = 3
        failure_threshold     = 3

        http_get {
          path = "/health/live"
          port = 8080
        }
      }

      liveness_probe {
        period_seconds    = 30
        timeout_seconds   = 3
        failure_threshold = 3

        http_get {
          path = "/health/live"
          port = 8080
        }
      }
    }

    dynamic "volumes" {
      for_each = local.use_bucket ? [1] : []
      content {
        name = "config"
        gcs {
          bucket    = google_storage_bucket.config[0].name
          read_only = true
        }
      }
    }
  }

  depends_on = [
    time_sleep.iam_propagation,
  ]
}

resource "google_cloud_run_v2_service_iam_member" "public" {
  count = var.allow_unauthenticated ? 1 : 0

  project  = google_cloud_run_v2_service.flapi.project
  location = google_cloud_run_v2_service.flapi.location
  name     = google_cloud_run_v2_service.flapi.name
  role     = "roles/run.invoker"
  member   = "allUsers"
}

resource "google_cloud_run_v2_job" "ducklake_refresh" {
  count = var.enable_ducklake_refresh_job ? 1 : 0

  name                = "${var.name}-cache-refresh"
  project             = var.project_id
  location            = var.region
  deletion_protection = false

  template {
    template {
      service_account       = google_service_account.flapi.email
      execution_environment = local.use_bucket ? "EXECUTION_ENVIRONMENT_GEN2" : null

      containers {
        image = var.flapi_image
        args  = ["cache", "refresh", "-c", local.config_path, "--all"]

        resources {
          limits = {
            cpu    = var.cpu
            memory = var.memory
          }
        }

        dynamic "env" {
          for_each = local.job_env
          content {
            name  = env.key
            value = env.value
          }
        }

        dynamic "volume_mounts" {
          for_each = local.use_bucket ? [1] : []
          content {
            name       = "config"
            mount_path = "/config"
          }
        }
      }

      dynamic "volumes" {
        for_each = local.use_bucket ? [1] : []
        content {
          name = "config"
          gcs {
            bucket    = google_storage_bucket.config[0].name
            read_only = true
          }
        }
      }
    }
  }

  depends_on = [
    time_sleep.iam_propagation,
  ]
}

resource "google_cloud_run_v2_job_iam_member" "refresh_invoker" {
  count = var.enable_ducklake_refresh_job ? 1 : 0

  project  = google_cloud_run_v2_job.ducklake_refresh[0].project
  location = google_cloud_run_v2_job.ducklake_refresh[0].location
  name     = google_cloud_run_v2_job.ducklake_refresh[0].name
  role     = "roles/run.invoker"
  member   = "serviceAccount:${google_service_account.flapi.email}"
}

resource "google_cloud_scheduler_job" "ducklake_refresh" {
  count = var.enable_ducklake_refresh_job ? 1 : 0

  name     = "${var.name}-cache-refresh"
  project  = var.project_id
  region   = var.region
  schedule = var.ducklake_refresh_schedule

  http_target {
    http_method = "POST"
    uri         = "https://${var.region}-run.googleapis.com/apis/run.googleapis.com/v1/namespaces/${var.project_id}/jobs/${google_cloud_run_v2_job.ducklake_refresh[0].name}:run"

    oauth_token {
      service_account_email = google_service_account.flapi.email
    }
  }

  depends_on = [
    google_project_service.scheduler,
    google_cloud_run_v2_job_iam_member.refresh_invoker,
  ]
}
