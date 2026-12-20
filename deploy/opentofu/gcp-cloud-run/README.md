# flAPI on GCP Cloud Run (OpenTofu / Terraform)

Deploys **flAPI** to Google Cloud Run v2 with:

- A GCS config bucket with optional recursive upload of `config_dir` mounted read-only via GCS FUSE at `/config` (requires Gen2 execution environment, enabled automatically).
- A dedicated Service Account with least-privilege `roles/storage.objectViewer` on the config bucket.
- Startup and liveness probes targeting `/health/live` on port `8080`.
- `FLAPI_EXTENSIONS_OFFLINE=1` and `FLAPI_EXTERNAL_ACCESS_FLOOR=restricted` by default.
- Optional `--config-service` support and optional Cloud Run v2 Job + Cloud Scheduler trigger for `flapi cache refresh --all`.

## Usage

```hcl
module "flapi" {
  source = "github.com/DataZooDE/flapi//deploy/opentofu/gcp-cloud-run?ref=main"

  project_id = "my-gcp-project"
  region     = "europe-west1"
  name       = "flapi"
  config_dir = "${path.module}/flapi-config"

  # For BigQuery, use the :v<version>-runtime image tag.
  flapi_image = "ghcr.io/datazoode/flapi:latest"

  # Set true when exporting OTLP traces so background batching is not throttled.
  always_allocate_cpu = false

  # Optional scheduled DuckLake cache refresh job
  enable_ducklake_refresh_job = false
  ducklake_refresh_schedule   = "0 */6 * * *"
}
```

## Notes

- **Required APIs:** Enabled automatically when `enable_apis = true` (default) for `run.googleapis.com` and (when `enable_ducklake_refresh_job = true`) `cloudscheduler.googleapis.com`. Set `enable_apis = false` if APIs are managed centrally.
- **IAM propagation:** `iam_propagation_wait` (default `"30s"`) waits once after initial Service Account creation before launching Cloud Run so GCSFuse mounts succeed on the very first `tofu apply`.
- **BigQuery:** Switch `flapi_image` to a `:v<version>-runtime` tag so the `bigquery` DuckDB extension is already bundled with `FLAPI_EXTENSIONS_OFFLINE=1`.
- **Testing locally:**

```bash
tofu init -backend=false
tofu validate
tofu test
```
