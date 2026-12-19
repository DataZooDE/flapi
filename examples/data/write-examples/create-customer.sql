-- Create Customer SQL Template
-- This template inserts a new customer record and returns the created data

INSERT INTO customers (name, email, phone, created_at, updated_at)
VALUES (
  '{{{ params.name }}}',
  '{{{ params.email }}}',
  {{#params.phone}}'{{{ params.phone }}}'{{/params.phone}}{{^params.phone}}NULL{{/params.phone}},
  CURRENT_TIMESTAMP,
  CURRENT_TIMESTAMP
)
RETURNING customer_id, name, email, phone, created_at, updated_at

