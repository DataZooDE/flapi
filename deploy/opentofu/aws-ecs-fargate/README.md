# flAPI on AWS ECS Fargate (OpenTofu / Terraform)

Deploys **flAPI** on AWS ECS Fargate behind an Application Load Balancer, pulling `ghcr.io/datazoode/flapi:latest` directly with no ECR mirror required:

- Private S3 config bucket with optional recursive upload of `config_dir` and least-privilege IAM task role (`s3:ListBucket`, `s3:GetObject`).
- ECS execution role and CloudWatch log group (`/ecs/<name>`).
- Application Load Balancer targeting `/health/live` on port `8080` (HTTP listener, plus optional HTTPS listener redirecting port 80 → 443 when `acm_certificate_arn` is set).
- `FLAPI_EXTENSIONS_OFFLINE=1` and `FLAPI_EXTERNAL_ACCESS_FLOOR=restricted` by default.
- CPU target-tracking auto-scaling between `min_replicas` and `max_replicas`.

> **Why ECS Fargate instead of App Runner?** AWS App Runner cannot pull directly from public `ghcr.io/datazoode/flapi:latest` without mirroring the image into Amazon ECR first. ECS Fargate works out of the box with a single `tofu apply`.

## Usage

```hcl
module "flapi" {
  source = "github.com/DataZooDE/flapi//deploy/opentofu/aws-ecs-fargate?ref=main"

  region     = "eu-central-1"
  vpc_id     = "vpc-0123456789abcdef0"
  subnet_ids = ["subnet-11111111", "subnet-22222222"]
  name       = "flapi"
  config_dir = "${path.module}/flapi-config"

  cpu    = 1024 # Fargate CPU units (1024 = 1 vCPU)
  memory = 2048 # MiB

  # Optional: terminate TLS on the ALB
  # acm_certificate_arn = "arn:aws:acm:eu-central-1:123456789012:certificate/..."
}
```

## Notes

- **Networking:** When `public_subnet_ids` is omitted, the ALB uses `subnet_ids` and ECS tasks receive public IPs so they can pull from GHCR without a NAT gateway. When deploying tasks into private subnets, pass `public_subnet_ids` for the ALB and ensure the private subnets have NAT egress.
- **Health checks:** The slim flAPI image does not bundle `curl`; health checks run from the ALB target group directly against `GET /health/live` on port `8080`.
- **Testing locally:**

```bash
tofu init -backend=false
tofu validate
tofu test
```
