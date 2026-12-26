CREATE OR REPLACE TABLE {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS
SELECT customer_id, name, email, phone, updated_at FROM customers;
