-- Update Customer SQL Template
-- This template updates an existing customer record and returns the updated data

UPDATE customers
SET
  {{#params.name}}name = '{{{ params.name }}}',{{/params.name}}
  {{#params.email}}email = '{{{ params.email }}}',{{/params.email}}
  {{#params.phone}}phone = '{{{ params.phone }}}',{{/params.phone}}
  updated_at = CURRENT_TIMESTAMP
WHERE customer_id = {{ params.customer_id }}
RETURNING customer_id, name, email, phone, created_at, updated_at

