-- Northwind Products Search (POST Read + Prepared-Statement Binding)
--
-- Unquoted double-brace params outside Mustache sections and string literals
-- are rewritten to DuckDB `?` placeholders and bound as typed DOUBLE / BOOLEAN
-- prepared parameters. Optional clauses inside Mustache sections use raw
-- triple-brace interpolation guarded by RequestValidator rules.
-- No LIMIT clause: pagination (`with-pagination: true`) manages limit/offset.

SELECT
    ProductID,
    ProductName,
    SupplierID,
    CategoryID,
    QuantityPerUnit,
    UnitPrice,
    UnitsInStock,
    Discontinued
FROM nw.Products
WHERE UnitPrice >= {{ params.min_price }}
  AND (NOT {{ params.in_stock_only }} OR UnitsInStock > 0)
{{#params.category_id}}
  AND CategoryID = {{{ params.category_id }}}
{{/params.category_id}}
{{#params.name_contains}}
  AND ProductName LIKE '%{{{ params.name_contains }}}%'
{{/params.name_contains}}
ORDER BY UnitPrice ASC, ProductName ASC
