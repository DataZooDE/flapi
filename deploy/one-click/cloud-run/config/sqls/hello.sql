-- Sample flAPI SQL template reading the bundled CSV dataset.
-- No LIMIT clause: pagination is enabled on /hello and owns limit/offset.
SELECT
  id,
  name,
  country,
  region,
  population_k,
  tagline
FROM read_csv_auto('{{{ conn.path }}}', header = true)
WHERE 1=1
{{#params.region}}
  AND region = '{{{ params.region }}}'
{{/params.region}}
{{#params.name}}
  AND lower(name) LIKE '%' || lower('{{{ params.name }}}') || '%'
{{/params.name}}
ORDER BY id ASC
