-- Hardened Customer Summary Query
-- The unquoted `min_balance` parameter binds as a DuckDB DOUBLE prepared parameter (`?`).
-- `c_phone` is redacted to `<redacted>` on MCP responses via `mcp-tool.response.redact-columns`.

SELECT
    c_custkey,
    c_name,
    c_mktsegment,
    c_nationkey,
    c_acctbal,
    c_phone
FROM read_parquet('{{{ conn.path }}}')
WHERE c_acctbal >= {{ params.min_balance }}
{{#params.segment}}
  AND c_mktsegment = '{{{ params.segment }}}'
{{/params.segment}}
ORDER BY c_acctbal DESC
