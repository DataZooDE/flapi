# Northwind Database Examples

Complete flapi read/write examples for the Northwind SQLite database.

## Database Connection

The database is configured in `examples/flapi.yaml` as `northwind-sqlite` connection:
- Database file: `./examples/data/northwind.sqlite`
- Attached schema: `nw`

## Endpoints

### Customers (Read-Only)

**GET** `/northwind/customers/`
- List customers with optional filtering by:
  - `customer_id` (string, e.g., "ALFKI")
  - `company_name` (partial match)
  - `country`
  - `city`
- Supports pagination
- Files: `customers.sql`, `customers.yaml`

### Products (Full CRUD)

**GET** `/northwind/products/`
- List products with optional filtering by:
  - `product_name` (partial match)
  - `category_id`
  - `supplier_id`
  - `discontinued` (0 or 1)
- Supports pagination
- Files: `products.sql`, `products-list.yaml`

**GET** `/northwind/products/:product_id`
- Get single product by ID
- Files: `products.sql`, `products-get.yaml`

**POST** `/northwind/products/`
- Create new product
- Required fields: `product_name`, `supplier_id`, `category_id`
- Optional fields: `quantity_per_unit`, `unit_price`, `units_in_stock`, `units_on_order`, `reorder_level`, `discontinued`
- Returns the created product via a follow-up `SELECT` statement
- Files: `products-create.sql`, `products-create.yaml`

**PUT** `/northwind/products/:product_id`
- Update existing product
- All fields optional (partial update)
- Returns the updated product via a follow-up `SELECT` statement
- Files: `products-update.sql`, `products-update.yaml`

**DELETE** `/northwind/products/:product_id`
- Delete product by ID
- Files: `products-delete.sql`, `products-delete.yaml`

**POST** `/northwind/products/search` *(Read Operation + Prepared-Statement Binding)*
- Search products using a JSON request body on the read path (`operation: {type: read}`)
- Body parameters: `min_price` (double, default `0`), `category_id` (int), `name_contains` (string), `in_stock_only` (boolean, default `false`)
- Unquoted `{{ params.min_price }}` and `{{ params.in_stock_only }}` outside Mustache sections are bound as DuckDB `?` prepared parameters
- Supports pagination via `?limit=&offset=`
- Files: `products-search.sql`, `products-search.yaml`

### Products Catalog MCP Tool

**MCP Tool** `northwind_products_catalog`
- Showcases modern MCP tool controls: `response.max-rows: 25`, `response.redact-columns: [supplier_id]`, `response.sample: true`, per-tool `rate-limit` (`30` calls / `60s`), and `async-after-ms: 5000`
- Parameters: `min_price` (double, default `0`), `category_id` (int)
- Files: `products-catalog-mcp.sql`, `products-catalog-mcp.yaml`

### Orders with Order Details (Read-Only)

**GET** `/northwind/orders/`
- List orders with associated order details joined
- Each order includes an array of order details (ProductID, UnitPrice, Quantity, Discount)
- Optional filtering by:
  - `order_id`
  - `customer_id` (string, e.g., "ALFKI")
  - `order_date` (YYYY-MM-DD)
  - `shipped_date` (YYYY-MM-DD)
- Supports pagination
- Files: `orders.sql`, `orders.yaml`

## Usage Examples

### Get Customers
```bash
curl http://localhost:8080/northwind/customers/
curl http://localhost:8080/northwind/customers/?country=USA
curl http://localhost:8080/northwind/customers/?customer_id=ALFKI
```

### Products CRUD
```bash
# List products
curl http://localhost:8080/northwind/products/

# Get product by ID
curl http://localhost:8080/northwind/products/1

# Create product
curl -X POST http://localhost:8080/northwind/products/ \
  -H "Content-Type: application/json" \
  -d '{
    "product_name": "New Product",
    "supplier_id": 1,
    "category_id": 1,
    "unit_price": "19.99",
    "units_in_stock": 100
  }'

# Update product
curl -X PUT http://localhost:8080/northwind/products/1 \
  -H "Content-Type: application/json" \
  -d '{
    "product_name": "Updated Product Name",
    "unit_price": "24.99"
  }'

# Delete product
curl -X DELETE http://localhost:8080/northwind/products/1

# Search products via POST read endpoint (JSON body + query pagination)
curl -X POST "http://localhost:8080/northwind/products/search?limit=5&offset=0" \
  -H "Content-Type: application/json" \
  -d '{
    "min_price": 20.0,
    "category_id": 1,
    "in_stock_only": true
  }'
```

### Call Products Catalog MCP Tool
```bash
curl -X POST http://localhost:8080/mcp \
  -H "Content-Type: application/json" \
  -d '{
    "jsonrpc": "2.0",
    "id": 1,
    "method": "tools/call",
    "params": {
      "name": "northwind_products_catalog",
      "arguments": {
        "min_price": 15.0,
        "category_id": 1
      }
    }
  }'
```

### Get Orders
```bash
curl http://localhost:8080/northwind/orders/
curl http://localhost:8080/northwind/orders/?customer_id=ALFKI
curl http://localhost:8080/northwind/orders/?order_id=10248
```

## Database Schema

Based on the Northwind database structure:
- **Customers**: CustomerID (PK, string), CompanyName, ContactName, ContactTitle, Address, City, Region, PostalCode, Country, Phone, Fax
- **Products**: ProductID (PK, int), ProductName, SupplierID, CategoryID, QuantityPerUnit, UnitPrice, UnitsInStock, UnitsOnOrder, ReorderLevel, Discontinued
- **Orders**: OrderID (PK, int), CustomerID, EmployeeID, OrderDate, RequiredDate, ShippedDate, ShipVia, Freight, ShipName, ShipAddress, ShipCity, ShipRegion, ShipPostalCode, ShipCountry
- **Order Details**: OrderID (PK/FK), ProductID (PK/FK), UnitPrice, Quantity, Discount

## Notes

- All write operations (POST, PUT, DELETE) use transactions by default
- Products create/update templates (`products-create.sql`, `products-update.sql`) follow the `INSERT`/`UPDATE` with a second `SELECT` statement to return the created/updated record under `data`
- Orders query uses `LIST()` aggregation to combine Order Details into a JSON array per order
- These templates use triple braces `{{{ }}}` (which disables Mustache HTML-entity escaping, **not** SQL escaping) inside conditional sections and single-quoted string literals; SQL injection defense comes from `RequestValidator` (typed fields, regex/range checks) and DuckDB prepared-statement parameter binding (`{{ params.x }}` — or plain value sites — outside sections)

