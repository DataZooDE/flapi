CREATE OR REPLACE TABLE {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS
SELECT * 
FROM bigquery_query(
    'my-gcp-project',
    'SELECT * FROM `my-gcp-project.analytics.recommendations_by_device`'
)
