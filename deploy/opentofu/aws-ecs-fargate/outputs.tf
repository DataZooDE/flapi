output "endpoint_url" {
  description = "Base URL of the deployed flAPI Application Load Balancer."
  value       = "${local.alb_protocol}://${aws_lb.flapi.dns_name}"
}

output "health_live_url" {
  description = "Liveness probe endpoint URL."
  value       = "${local.alb_protocol}://${aws_lb.flapi.dns_name}/health/live"
}

output "mcp_url" {
  description = "MCP endpoint URL."
  value       = "${local.alb_protocol}://${aws_lb.flapi.dns_name}/mcp"
}

output "alb_dns_name" {
  description = "DNS name of the Application Load Balancer."
  value       = aws_lb.flapi.dns_name
}

output "cluster_name" {
  description = "Name of the ECS cluster."
  value       = aws_ecs_cluster.flapi.name
}

output "service_name" {
  description = "Name of the ECS Fargate service."
  value       = aws_ecs_service.flapi.name
}

output "config_bucket_name" {
  description = "Name of the S3 config bucket (null when only remote_config_url is used)."
  value       = local.use_bucket ? aws_s3_bucket.config[0].bucket : null
}

output "task_role_arn" {
  description = "IAM task role ARN granted read-only access to the config bucket."
  value       = aws_iam_role.task.arn
}

output "execution_role_arn" {
  description = "IAM execution role ARN used by ECS to pull images and ship logs."
  value       = aws_iam_role.execution.arn
}
