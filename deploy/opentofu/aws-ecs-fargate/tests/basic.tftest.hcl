mock_provider "aws" {
  mock_resource "aws_lb" {
    defaults = {
      arn = "arn:aws:elasticloadbalancing:eu-central-1:123456789012:loadbalancer/app/flapi/1234567890abcdef"
    }
  }

  mock_resource "aws_lb_target_group" {
    defaults = {
      arn = "arn:aws:elasticloadbalancing:eu-central-1:123456789012:targetgroup/flapi/1234567890abcdef"
    }
  }

  mock_resource "aws_s3_bucket" {
    defaults = {
      arn = "arn:aws:s3:::flapi-123456789012-eu-central-1-config"
    }
  }

  mock_resource "aws_iam_role" {
    defaults = {
      arn = "arn:aws:iam::123456789012:role/flapi-role"
    }
  }

  mock_resource "aws_ecs_task_definition" {
    defaults = {
      arn = "arn:aws:ecs:eu-central-1:123456789012:task-definition/flapi:1"
    }
  }
}

variables {
  vpc_id     = "vpc-12345678"
  subnet_ids = ["subnet-11111111", "subnet-22222222"]
}

run "defaults_and_health_check" {
  command = plan

  assert {
    condition     = jsondecode(aws_ecs_task_definition.flapi.container_definitions)[0].image == "ghcr.io/datazoode/flapi:latest"
    error_message = "Expected default flapi image ghcr.io/datazoode/flapi:latest"
  }

  assert {
    condition     = contains([for e in jsondecode(aws_ecs_task_definition.flapi.container_definitions)[0].environment : "${e.name}=${e.value}"], "FLAPI_EXTENSIONS_OFFLINE=1")
    error_message = "Expected FLAPI_EXTENSIONS_OFFLINE=1 in container environment"
  }

  assert {
    condition     = contains([for e in jsondecode(aws_ecs_task_definition.flapi.container_definitions)[0].environment : "${e.name}=${e.value}"], "FLAPI_EXTERNAL_ACCESS_FLOOR=restricted")
    error_message = "Expected FLAPI_EXTERNAL_ACCESS_FLOOR=restricted in container environment"
  }

  assert {
    condition     = aws_lb_target_group.flapi.health_check[0].path == "/health/live"
    error_message = "Expected ALB target group health check path to be /health/live"
  }

  assert {
    condition     = aws_lb_target_group.flapi.port == 8080
    error_message = "Expected ALB target group port to be 8080"
  }

  assert {
    condition     = length(aws_lb_listener.https) == 0
    error_message = "Expected HTTPS listener to be omitted when acm_certificate_arn is null"
  }
}

run "custom_image_config_service_env_and_https" {
  command = plan

  variables {
    name                  = "analytics-api"
    flapi_image           = "ghcr.io/datazoode/flapi:v1.2.3-runtime"
    enable_config_service = true
    config_service_token  = "super-secret-token"
    acm_certificate_arn   = "arn:aws:acm:eu-central-1:123456789012:certificate/abcdef"
    remote_config_url     = "s3://my-bucket/flapi.yaml"
    env_vars = {
      DB_SCHEMA = "prod"
      LOG_LEVEL = "debug"
    }
  }

  assert {
    condition     = jsondecode(aws_ecs_task_definition.flapi.container_definitions)[0].image == "ghcr.io/datazoode/flapi:v1.2.3-runtime"
    error_message = "Expected custom flapi_image to propagate"
  }

  assert {
    condition     = contains(jsondecode(aws_ecs_task_definition.flapi.container_definitions)[0].command, "--config-service")
    error_message = "Expected --config-service command flag when enable_config_service = true"
  }

  assert {
    condition     = contains([for e in jsondecode(aws_ecs_task_definition.flapi.container_definitions)[0].environment : "${e.name}=${e.value}"], "FLAPI_CONFIG_SERVICE_TOKEN=super-secret-token")
    error_message = "Expected FLAPI_CONFIG_SERVICE_TOKEN env var when token is provided"
  }

  assert {
    condition     = contains([for e in jsondecode(aws_ecs_task_definition.flapi.container_definitions)[0].environment : "${e.name}=${e.value}"], "DB_SCHEMA=prod")
    error_message = "Expected custom env_vars to propagate"
  }

  assert {
    condition     = contains([for e in jsondecode(aws_ecs_task_definition.flapi.container_definitions)[0].environment : "${e.name}=${e.value}"], "FLAPI_CONFIG=s3://my-bucket/flapi.yaml")
    error_message = "Expected remote_config_url to set FLAPI_CONFIG"
  }

  assert {
    condition     = length(aws_lb_listener.https) == 1
    error_message = "Expected HTTPS listener when acm_certificate_arn is set"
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
