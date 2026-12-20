data "aws_caller_identity" "current" {}

locals {
  use_bucket   = var.config_dir != null || var.remote_config_url == null
  config_path  = var.remote_config_url != null ? var.remote_config_url : "s3://${aws_s3_bucket.config[0].bucket}/flapi.yaml"
  config_files = var.config_dir != null ? fileset(var.config_dir, "**") : toset([])
  alb_subnets  = var.public_subnet_ids != null ? var.public_subnet_ids : var.subnet_ids
  bucket_name  = substr(lower(replace("${var.name}-${data.aws_caller_identity.current.account_id}-${var.region}-config", "/[^a-z0-9-]/", "-")), 0, 63)

  container_command = concat(
    [
      "-c", local.config_path,
      "--port", "8080",
      "--host", "0.0.0.0",
    ],
    var.enable_config_service ? ["--config-service"] : [],
  )

  container_env = merge(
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

  alb_protocol = var.acm_certificate_arn != null ? "https" : "http"
}

resource "aws_s3_bucket" "config" {
  count = local.use_bucket ? 1 : 0

  bucket = local.bucket_name
}

resource "aws_s3_bucket_public_access_block" "config" {
  count = local.use_bucket ? 1 : 0

  bucket = aws_s3_bucket.config[0].id

  block_public_acls       = true
  block_public_policy     = true
  ignore_public_acls      = true
  restrict_public_buckets = true
}

resource "aws_s3_object" "config_files" {
  for_each = local.config_files

  bucket = aws_s3_bucket.config[0].id
  key    = each.value
  source = "${var.config_dir}/${each.value}"
  etag   = filemd5("${var.config_dir}/${each.value}")
}

resource "aws_iam_role" "execution" {
  name = "${var.name}-ecs-execution-role"
  assume_role_policy = jsonencode({
    Version = "2012-10-17"
    Statement = [
      {
        Action = "sts:AssumeRole"
        Effect = "Allow"
        Principal = {
          Service = "ecs-tasks.amazonaws.com"
        }
      }
    ]
  })
}

resource "aws_iam_role_policy_attachment" "execution_default" {
  role       = aws_iam_role.execution.name
  policy_arn = "arn:aws:iam::aws:policy/service-role/AmazonECSTaskExecutionRolePolicy"
}

resource "aws_iam_role" "task" {
  name = "${var.name}-ecs-task-role"
  assume_role_policy = jsonencode({
    Version = "2012-10-17"
    Statement = [
      {
        Action = "sts:AssumeRole"
        Effect = "Allow"
        Principal = {
          Service = "ecs-tasks.amazonaws.com"
        }
      }
    ]
  })
}

resource "aws_iam_role_policy" "task_s3_read" {
  count = local.use_bucket ? 1 : 0

  name = "${var.name}-s3-read"
  role = aws_iam_role.task.id
  policy = jsonencode({
    Version = "2012-10-17"
    Statement = [
      {
        Sid      = "ListConfigBucket"
        Effect   = "Allow"
        Action   = ["s3:ListBucket"]
        Resource = [aws_s3_bucket.config[0].arn]
      },
      {
        Sid      = "ReadConfigObjects"
        Effect   = "Allow"
        Action   = ["s3:GetObject"]
        Resource = ["${aws_s3_bucket.config[0].arn}/*"]
      }
    ]
  })
}

resource "aws_cloudwatch_log_group" "flapi" {
  name              = "/ecs/${var.name}"
  retention_in_days = 30
}

resource "aws_security_group" "alb" {
  name        = "${var.name}-alb-sg"
  description = "Allow inbound HTTP/HTTPS traffic to the flAPI ALB."
  vpc_id      = var.vpc_id

  ingress {
    description = "HTTP"
    from_port   = 80
    to_port     = 80
    protocol    = "tcp"
    cidr_blocks = ["0.0.0.0/0"]
  }

  dynamic "ingress" {
    for_each = var.acm_certificate_arn != null ? [1] : []
    content {
      description = "HTTPS"
      from_port   = 443
      to_port     = 443
      protocol    = "tcp"
      cidr_blocks = ["0.0.0.0/0"]
    }
  }

  egress {
    from_port   = 0
    to_port     = 0
    protocol    = "-1"
    cidr_blocks = ["0.0.0.0/0"]
  }
}

resource "aws_security_group" "ecs" {
  name        = "${var.name}-ecs-sg"
  description = "Allow inbound traffic on port 8080 from the flAPI ALB."
  vpc_id      = var.vpc_id

  ingress {
    description     = "flAPI HTTP from ALB"
    from_port       = 8080
    to_port         = 8080
    protocol        = "tcp"
    security_groups = [aws_security_group.alb.id]
  }

  egress {
    from_port   = 0
    to_port     = 0
    protocol    = "-1"
    cidr_blocks = ["0.0.0.0/0"]
  }
}

resource "aws_lb" "flapi" {
  name               = substr("${var.name}-alb", 0, 32)
  internal           = false
  load_balancer_type = "application"
  security_groups    = [aws_security_group.alb.id]
  subnets            = local.alb_subnets
}

resource "aws_lb_target_group" "flapi" {
  name        = substr("${var.name}-tg", 0, 32)
  port        = 8080
  protocol    = "HTTP"
  target_type = "ip"
  vpc_id      = var.vpc_id

  health_check {
    enabled             = true
    path                = "/health/live"
    port                = "8080"
    protocol            = "HTTP"
    matcher             = "200"
    interval            = 30
    timeout             = 5
    healthy_threshold   = 2
    unhealthy_threshold = 3
  }
}

resource "aws_lb_listener" "http" {
  load_balancer_arn = aws_lb.flapi.arn
  port              = 80
  protocol          = "HTTP"

  dynamic "default_action" {
    for_each = var.acm_certificate_arn == null ? [1] : []
    content {
      type             = "forward"
      target_group_arn = aws_lb_target_group.flapi.arn
    }
  }

  dynamic "default_action" {
    for_each = var.acm_certificate_arn != null ? [1] : []
    content {
      type = "redirect"
      redirect {
        port        = "443"
        protocol    = "HTTPS"
        status_code = "HTTP_301"
      }
    }
  }
}

resource "aws_lb_listener" "https" {
  count = var.acm_certificate_arn != null ? 1 : 0

  load_balancer_arn = aws_lb.flapi.arn
  port              = 443
  protocol          = "HTTPS"
  ssl_policy        = "ELBSecurityPolicy-TLS13-1-2-2021-06"
  certificate_arn   = var.acm_certificate_arn

  default_action {
    type             = "forward"
    target_group_arn = aws_lb_target_group.flapi.arn
  }
}

resource "aws_ecs_cluster" "flapi" {
  name = "${var.name}-cluster"
}

resource "aws_ecs_task_definition" "flapi" {
  family                   = var.name
  requires_compatibilities = ["FARGATE"]
  network_mode             = "awsvpc"
  cpu                      = tostring(var.cpu)
  memory                   = tostring(var.memory)
  execution_role_arn       = aws_iam_role.execution.arn
  task_role_arn            = aws_iam_role.task.arn

  container_definitions = jsonencode([
    {
      name      = var.name
      image     = var.flapi_image
      essential = true
      command   = local.container_command

      portMappings = [
        {
          containerPort = 8080
          hostPort      = 8080
          protocol      = "tcp"
        }
      ]

      environment = [
        for key, value in local.container_env : {
          name  = key
          value = value
        }
      ]

      logConfiguration = {
        logDriver = "awslogs"
        options = {
          awslogs-group         = aws_cloudwatch_log_group.flapi.name
          awslogs-region        = var.region
          awslogs-stream-prefix = "flapi"
        }
      }
    }
  ])
}

resource "aws_ecs_service" "flapi" {
  name            = var.name
  cluster         = aws_ecs_cluster.flapi.id
  task_definition = aws_ecs_task_definition.flapi.arn
  desired_count   = var.min_replicas
  launch_type     = "FARGATE"

  network_configuration {
    subnets          = var.subnet_ids
    security_groups  = [aws_security_group.ecs.id]
    assign_public_ip = var.public_subnet_ids == null
  }

  load_balancer {
    target_group_arn = aws_lb_target_group.flapi.arn
    container_name   = var.name
    container_port   = 8080
  }

  depends_on = [
    aws_lb_listener.http,
  ]
}

resource "aws_appautoscaling_target" "flapi" {
  count = var.max_replicas > var.min_replicas ? 1 : 0

  max_capacity       = var.max_replicas
  min_capacity       = var.min_replicas
  resource_id        = "service/${aws_ecs_cluster.flapi.name}/${aws_ecs_service.flapi.name}"
  scalable_dimension = "ecs:service:DesiredCount"
  service_namespace  = "ecs"
}

resource "aws_appautoscaling_policy" "cpu" {
  count = var.max_replicas > var.min_replicas ? 1 : 0

  name               = "${var.name}-cpu-scaling"
  policy_type        = "TargetTrackingScaling"
  resource_id        = aws_appautoscaling_target.flapi[0].resource_id
  scalable_dimension = aws_appautoscaling_target.flapi[0].scalable_dimension
  service_namespace  = aws_appautoscaling_target.flapi[0].service_namespace

  target_tracking_scaling_policy_configuration {
    target_value = 70.0

    predefined_metric_specification {
      predefined_metric_type = "ECSServiceAverageCPUUtilization"
    }
  }
}
