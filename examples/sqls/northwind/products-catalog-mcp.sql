-- Northwind Product Catalog MCP Tool Query
-- Column aliases match `mcp-tool.response.redact-columns` (`supplier_id`).

SELECT
    ProductID AS product_id,
    ProductName AS product_name,
    SupplierID AS supplier_id,
    CategoryID AS category_id,
    QuantityPerUnit AS quantity_per_unit,
    UnitPrice AS unit_price,
    UnitsInStock AS units_in_stock,
    Discontinued AS discontinued
FROM nw.Products
WHERE UnitPrice >= {{ params.min_price }}
{{#params.category_id}}
  AND CategoryID = {{{ params.category_id }}}
{{/params.category_id}}
ORDER BY ProductName ASC
