-- @title Customer Account & Segment Overview
-- @var segment string default='ALL' options=['ALL','AUTOMOBILE','BUILDING','FURNITURE','HOUSEHOLD','MACHINERY']
-- @var min_balance number default=0

-- Setup view loaded once per isolated dashboard execution
CREATE OR REPLACE TEMP VIEW customers_src AS
SELECT
    c_custkey,
    c_name,
    c_nationkey,
    c_phone,
    c_acctbal,
    c_mktsegment
FROM read_parquet('../data/customers.parquet');

-- @tab overview "Segment Overview"
-- @panel segment_summary kind=bar title="Balance by Market Segment" subtitle="Customer count and total account balance filtered by minimum balance"
-- @roles segment=dimension customer_count=measure total_balance=measure avg_balance=measure
SELECT
    c_mktsegment AS segment,
    COUNT(*) AS customer_count,
    ROUND(SUM(c_acctbal), 2) AS total_balance,
    ROUND(AVG(c_acctbal), 2) AS avg_balance
FROM customers_src
WHERE c_acctbal >= getvariable('min_balance')
  AND (getvariable('segment') = 'ALL' OR c_mktsegment = getvariable('segment'))
GROUP BY c_mktsegment
ORDER BY total_balance DESC;

-- @panel balance_by_nation kind=bar title="Balance by Nation" subtitle="Top nations by total account balance for the active filter"
-- @roles nation_key=dimension customer_count=measure total_balance=measure
SELECT
    c_nationkey AS nation_key,
    COUNT(*) AS customer_count,
    ROUND(SUM(c_acctbal), 2) AS total_balance
FROM customers_src
WHERE c_acctbal >= getvariable('min_balance')
  AND (getvariable('segment') = 'ALL' OR c_mktsegment = getvariable('segment'))
GROUP BY c_nationkey
ORDER BY total_balance DESC
LIMIT 10;

-- @tab accounts "Top Accounts"
-- @panel top_customers_table kind=table title="Top Customer Accounts" subtitle="Highest-balance customers matching the current segment and balance threshold"
-- @roles type=table customer_id=dimension customer_name=dimension segment=dimension nation_key=dimension account_balance=measure phone=dimension
SELECT
    c_custkey AS customer_id,
    c_name AS customer_name,
    c_mktsegment AS segment,
    c_nationkey AS nation_key,
    ROUND(c_acctbal, 2) AS account_balance,
    c_phone AS phone
FROM customers_src
WHERE c_acctbal >= getvariable('min_balance')
  AND (getvariable('segment') = 'ALL' OR c_mktsegment = getvariable('segment'))
ORDER BY c_acctbal DESC;
