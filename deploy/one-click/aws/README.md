# Deploy flAPI on AWS ECS Fargate (CloudFormation)

AWS App Runner requires mirroring images into a private Amazon ECR repository.
This CloudFormation template deploys **ECS Fargate + ALB**, which pulls
`ghcr.io/datazoode/flapi:latest` directly with zero ECR setup and loads config
from an S3 bucket via a least-privilege IAM task role.

## 1-Command Deploy (AWS CloudShell or local CLI)

```bash
VPC_ID=$(aws ec2 describe-vpcs --filters Name=is-default,Values=true --query 'Vpcs[0].VpcId' --output text)
SUBNET_IDS=$(aws ec2 describe-subnets --filters Name=vpc-id,Values=$VPC_ID --query 'Subnets[*].SubnetId' --output text | tr '\t' ',')

aws cloudformation deploy \
  --stack-name flapi \
  --template-file deploy/one-click/aws/cloudformation-ecs.yaml \
  --capabilities CAPABILITY_IAM \
  --parameter-overrides \
    Name=flapi \
    VpcId=$VPC_ID \
    SubnetIds=$SUBNET_IDS
```

## Upload Config & Restart Task

```bash
BUCKET=$(aws cloudformation describe-stacks --stack-name flapi \
  --query 'Stacks[0].Outputs[?OutputKey==`ConfigBucketName`].OutputValue' --output text)

aws s3 sync deploy/starter-config/ "s3://${BUCKET}/"

aws ecs update-service \
  --cluster flapi-cluster \
  --service flapi \
  --force-new-deployment
```

Check the ALB endpoint from stack outputs:

```bash
aws cloudformation describe-stacks --stack-name flapi \
  --query 'Stacks[0].Outputs' --output table
```

For HTTPS listener support and automated `config_dir` uploads via OpenTofu or
Terraform, use [`deploy/opentofu/aws-ecs-fargate/`](../../opentofu/aws-ecs-fargate/).
