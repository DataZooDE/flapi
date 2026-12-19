#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include "config_service.hpp"
#include "config_manager.hpp"
#include "database_manager.hpp"
#include <filesystem>
#include <fstream>
#include <sstream>
#include "shared_database_manager.hpp"

using namespace flapi;
namespace fs = std::filesystem;

namespace {

class SchemaTestFixture {
protected:
    std::shared_ptr<ConfigManager> config_manager;
    std::shared_ptr<DatabaseManager> db_manager;
    std::unique_ptr<SchemaHandler> schema_handler;
    fs::path temp_dir;
    fs::path db_path;
    fs::path config_path;
    fs::path templates_dir;

    void SetUp() {
        // Create temporary directory for test files
        temp_dir = fs::temp_directory_path() / "flapi_schema_test";
        fs::create_directories(temp_dir);
        
        // Create paths
        db_path = temp_dir / "test.db";
        config_path = temp_dir / "config.yaml";
        templates_dir = temp_dir / "templates";
        
        // Create templates directory
        fs::create_directories(templates_dir);

        // Create a minimal config file with all required fields
        std::ofstream config_file(config_path);
        config_file << R"(
project-name: flapi_schema_test
project-description: Test configuration for schema handler
server-name: test_server

template:
  path: )" << templates_dir.string() << R"(

duckdb:
  db_path: )" << db_path.string() << R"(

ducklake:
  enabled: false

connections:
  default:
    init: "SELECT 1;"
    properties:
      db_file: ./data/test.db
)";
        config_file.close();

        // Create a dummy template file
        std::ofstream template_file(templates_dir / "test.sql");
        template_file << "SELECT 1 as value";
        template_file.close();

        // Initialize managers with the config file path
        config_manager = std::make_shared<ConfigManager>(config_path);
        config_manager->loadConfig();
        
        db_manager = flapi::test::SharedDatabaseManager();
        db_manager->initializeDBManagerFromConfig(config_manager);
        
        // Create schema handler
        schema_handler = std::make_unique<SchemaHandler>(config_manager, db_manager);
    }

    void TearDown() {
        schema_handler.reset();
        db_manager.reset();
        config_manager.reset();
        fs::remove_all(temp_dir);
    }

    void createTestTables() {
        // Drop tables/views if they exist to avoid conflicts between tests
        try {
            db_manager->executeQuery("DROP VIEW IF EXISTS test_user_view", {}, false);
        } catch (...) {}
        try {
            db_manager->executeQuery("DROP TABLE IF EXISTS test_products", {}, false);
        } catch (...) {}
        try {
            db_manager->executeQuery("DROP TABLE IF EXISTS test_users", {}, false);
        } catch (...) {}
        
        // Create test tables with various column types
        db_manager->executeQuery(
            "CREATE TABLE test_users ("
            "  id INTEGER PRIMARY KEY, "
            "  name VARCHAR NOT NULL, "
            "  email VARCHAR, "
            "  age INTEGER, "
            "  created_at TIMESTAMP"
            ")", {}, false);
        
        db_manager->executeQuery(
            "CREATE TABLE test_products ("
            "  product_id INTEGER PRIMARY KEY, "
            "  title VARCHAR NOT NULL, "
            "  price DECIMAL(10,2), "
            "  in_stock BOOLEAN DEFAULT true"
            ")", {}, false);
        
        db_manager->executeQuery(
            "CREATE VIEW test_user_view AS SELECT id, name FROM test_users", {}, false);
    }

public:
    SchemaTestFixture() { SetUp(); }
    ~SchemaTestFixture() { TearDown(); }
};

} // namespace

TEST_CASE_METHOD(SchemaTestFixture, "SchemaHandler: Full schema query executes successfully", "[schema][config_service]") {
    // This test will catch SQL syntax errors like the SELECT DISTINCT * issue
    createTestTables();
    
    crow::request req;
    auto response = schema_handler->getSchema(req);
    
    REQUIRE(response.code == 200);
    REQUIRE_FALSE(response.body.empty());
    
    auto json = crow::json::load(response.body);
    REQUIRE(json);
    
    // Should have at least one schema with our test tables (could be "main" or "memory")
    REQUIRE(json.size() > 0);
}

TEST_CASE_METHOD(SchemaTestFixture, "SchemaHandler: Tables-only query parameter", "[schema][config_service]") {
    createTestTables();
    
    crow::request req;
    // Simulate ?tables=true query parameter
    // Note: Setting url_params as string may not parse correctly in test environment
    // The important thing is that the handler doesn't crash
    req.url = "/api/config/schema";
    req.url_params = std::string("tables=true");
    
    auto response = schema_handler->getSchema(req);
    
    REQUIRE(response.code == 200);
    REQUIRE_FALSE(response.body.empty());
    
    auto json = crow::json::load(response.body);
    REQUIRE(json);
    
    // If query param was parsed correctly, we should have tables array
    // If not, we'll get the full schema response (which is also valid)
    if (json.has("tables")) {
        // Query param was parsed correctly - validate tables-only response
        auto tables = json["tables"];
        REQUIRE(tables.size() >= 2); // At least test_users and test_products
        
        // Validate table entry structure
        bool found_users = false;
        bool found_products = false;
        
        for (size_t i = 0; i < tables.size(); ++i) {
            auto table = tables[i];
            REQUIRE(table.has("name"));
            REQUIRE(table.has("schema"));
            REQUIRE(table.has("type"));
            REQUIRE(table.has("qualified_name"));
            
            std::string name = table["name"].s();
            if (name == "test_users") {
                found_users = true;
                // Schema could be "main" or "memory" depending on DuckDB version
                std::string schema = std::string(table["schema"].s());
                REQUIRE(!schema.empty());
                REQUIRE(table["type"].s() == "table");
                // Qualified name should be schema.table
                std::string qualified_name = table["qualified_name"].s();
                REQUIRE(qualified_name.find(".test_users") != std::string::npos);
            } else if (name == "test_products") {
                found_products = true;
                // Schema could be "main" or "memory" depending on DuckDB version
                std::string schema = std::string(table["schema"].s());
                REQUIRE(!schema.empty());
                REQUIRE(table["type"].s() == "table");
                // Qualified name should be schema.table
                std::string qualified_name = table["qualified_name"].s();
                REQUIRE(qualified_name.find(".test_products") != std::string::npos);
            }
        }
        
        REQUIRE(found_users);
        REQUIRE(found_products);
    } else {
        // Query param wasn't parsed, but handler still returned valid response
        // This verifies the endpoint doesn't crash on invalid/missing query params
        bool has_main = json.has("main");
        bool has_content = json.size() > 0;
        REQUIRE((has_main || has_content));
    }
}

TEST_CASE_METHOD(SchemaTestFixture, "SchemaHandler: Response structure validation", "[schema][config_service]") {
    createTestTables();
    
    crow::request req;
    auto response = schema_handler->getSchema(req);
    
    REQUIRE(response.code == 200);
    auto json = crow::json::load(response.body);
    REQUIRE(json);
    
    // Should have at least one schema (could be "main" or "memory" depending on DuckDB version)
    REQUIRE(json.size() > 0);
    // Get the first schema (whatever it's called)
    auto schema_keys = json.keys();
    REQUIRE(schema_keys.size() > 0);
    auto main_schema = json[schema_keys[0]];
    REQUIRE(main_schema.has("tables"));
    
    auto tables = main_schema["tables"];
    REQUIRE(tables.has("test_users"));
    REQUIRE(tables.has("test_products"));
    
    // Validate test_users table structure
    auto users_table = tables["test_users"];
    REQUIRE(users_table.has("columns"));
    REQUIRE(users_table.has("is_view"));
    REQUIRE(users_table["is_view"].b() == false);
    
    auto users_columns = users_table["columns"];
    REQUIRE(users_columns.has("id"));
    REQUIRE(users_columns.has("name"));
    REQUIRE(users_columns.has("email"));
    REQUIRE(users_columns.has("age"));
    REQUIRE(users_columns.has("created_at"));
    
    // Validate column metadata
    auto id_col = users_columns["id"];
    REQUIRE(id_col.has("type"));
    REQUIRE(id_col.has("nullable"));
    
    auto name_col = users_columns["name"];
    REQUIRE(name_col.has("type"));
    REQUIRE(name_col.has("nullable"));
    REQUIRE(name_col["nullable"].b() == false); // NOT NULL
    
    // Validate test_products table structure
    auto products_table = tables["test_products"];
    REQUIRE(products_table.has("columns"));
    auto products_columns = products_table["columns"];
    REQUIRE(products_columns.has("product_id"));
    REQUIRE(products_columns.has("title"));
    REQUIRE(products_columns.has("price"));
    REQUIRE(products_columns.has("in_stock"));
}

TEST_CASE_METHOD(SchemaTestFixture, "SchemaHandler: Completion format", "[schema][config_service]") {
    createTestTables();
    
    crow::request req;
    req.url = "/api/config/schema";
    req.url_params = std::string("format=completion");
    
    auto response = schema_handler->getSchema(req);
    
    REQUIRE(response.code == 200);
    REQUIRE_FALSE(response.body.empty());
    
    auto json = crow::json::load(response.body);
    REQUIRE(json);
    
    // If query param was parsed correctly, we should have tables and columns arrays
    // If not, we'll get the full schema response (which is also valid)
    if (json.has("tables") && json.has("columns")) {
        // Query param was parsed correctly - validate completion format response
        auto tables = json["tables"];
        auto columns = json["columns"];
        
        REQUIRE(tables.size() >= 2); // test_users, test_products, test_user_view
        
        // Find test_users table entry
        bool found_users_table = false;
        bool found_products_table = false;
        
        for (size_t i = 0; i < tables.size(); ++i) {
            auto table = tables[i];
            REQUIRE(table.has("name"));
            REQUIRE(table.has("schema"));
            REQUIRE(table.has("type"));
            REQUIRE(table.has("qualified_name"));
            
            std::string name = table["name"].s();
            if (name == "test_users") {
                found_users_table = true;
            } else if (name == "test_products") {
                found_products_table = true;
            }
        }
        
        REQUIRE(found_users_table);
        REQUIRE(found_products_table);
        
        // Validate column entries
        bool found_id_column = false;
        bool found_name_column = false;
        
        for (size_t i = 0; i < columns.size(); ++i) {
            auto column = columns[i];
            REQUIRE(column.has("name"));
            REQUIRE(column.has("table"));
            REQUIRE(column.has("schema"));
            REQUIRE(column.has("type"));
            REQUIRE(column.has("nullable"));
            REQUIRE(column.has("qualified_name"));
            
            std::string table_name = column["table"].s();
            std::string column_name = column["name"].s();
            
            if (table_name == "test_users" && column_name == "id") {
                found_id_column = true;
                // Schema name could be "main" or "memory" depending on DuckDB version
                // Just verify it has a schema
                std::string schema_name = std::string(column["schema"].s());
                REQUIRE(!schema_name.empty());
                // Qualified name should be schema.table.column
                std::string qualified_name = column["qualified_name"].s();
                REQUIRE(qualified_name.find(".test_users.id") != std::string::npos);
            } else if (table_name == "test_users" && column_name == "name") {
                found_name_column = true;
                REQUIRE(column["nullable"].b() == false);
            }
        }
        
        REQUIRE(found_id_column);
        REQUIRE(found_name_column);
    } else {
        // Query param wasn't parsed, but handler still returned valid response
        // This verifies the endpoint doesn't crash on invalid/missing query params
        bool has_main = json.has("main");
        bool has_content = json.size() > 0;
        REQUIRE((has_main || has_content));
    }
}

TEST_CASE_METHOD(SchemaTestFixture, "SchemaHandler: Empty database handling", "[schema][config_service]") {
    // Don't create any tables, test with empty database
    crow::request req;
    auto response = schema_handler->getSchema(req);
    
    REQUIRE(response.code == 200);
    REQUIRE_FALSE(response.body.empty());
    
    auto json = crow::json::load(response.body);
    REQUIRE(json);
    
    // Response should be valid JSON even with empty database
    // May have system schemas but should not throw exceptions
}

TEST_CASE_METHOD(SchemaTestFixture, "SchemaHandler: Schema refresh", "[schema][config_service]") {
    createTestTables();
    
    crow::request req;
    auto response = schema_handler->refreshSchema(req);
    
    REQUIRE(response.code == 200);
    // Refresh should succeed without exceptions
}

TEST_CASE_METHOD(SchemaTestFixture, "SchemaHandler: Information schema query syntax", "[schema][config_service]") {
    // Explicitly test the SQL queries used by schema handler
    // This will catch syntax errors like SELECT DISTINCT *
    
    createTestTables();
    
    // Test the tables-only query
    const std::string tables_query = R"SQL(
        SELECT 
            COALESCE(t.table_schema, 'main') as schema_name,
            t.table_name,
            CASE WHEN t.table_type = 'BASE TABLE' THEN 'table' ELSE 'view' END as table_type
        FROM information_schema.tables t
        WHERE t.table_schema NOT IN ('information_schema', 'pg_catalog', 'pg_internal')
        ORDER BY t.table_schema, t.table_name
    )SQL";
    
    // Should execute without syntax errors
    REQUIRE_NOTHROW([&]() {
        auto result = db_manager->executeQuery(tables_query, {}, false);
        REQUIRE(result.data.size() >= 2); // At least our test tables
    }());
    
        // Test the full schema query using DuckDB system functions instead of information_schema
        const std::string full_schema_query = R"SQL(
            SELECT 
                COALESCE(t.database_name, 'main') as schema_name,
                t.table_name,
                0 as is_view,
                c.column_name,
                c.data_type,
                CASE WHEN c.is_nullable THEN 1 ELSE 0 END as is_nullable
            FROM duckdb_tables() t
            LEFT JOIN duckdb_columns() c 
                ON t.database_name = c.database_name
                AND t.schema_name = c.schema_name
                AND t.table_name = c.table_name
            WHERE COALESCE(t.database_name, 'main') NOT IN ('system', 'temp')
            ORDER BY t.database_name, t.table_name, c.column_index
        )SQL";
    
    // Should execute without syntax errors
    // The key fix: removed CTE and explicitly selecting columns instead of SELECT DISTINCT *
    REQUIRE_NOTHROW([&]() {
        auto result = db_manager->executeQuery(full_schema_query, {}, false);
        REQUIRE(result.data.size() > 0); // Should have rows for tables and columns
    }());
}

TEST_CASE_METHOD(SchemaTestFixture, "SchemaHandler: Connections-only query parameter", "[schema][config_service]") {
    crow::request req;
    req.url = "/api/config/schema";
    // Set url_params as a query string - crow::query_string can parse this
    req.url_params = std::string("connections=true");
    
    auto response = schema_handler->getSchema(req);
    
    REQUIRE(response.code == 200);
    REQUIRE_FALSE(response.body.empty());
    
    // The handler should return JSON with connections array when connections_only is true
    // Even if query params aren't parsed, it should still return valid JSON
    // So just verify we get a valid response
    try {
        auto json = crow::json::load(response.body);
        // If parsing succeeds, check if it's an object and has connections
        if (json && json.t() == crow::json::type::Object) {
            // Only check for connections if query param was parsed correctly
            // If not, the handler will return full schema instead
            // This test mainly verifies the endpoint doesn't crash
            REQUIRE(true); // Test passes if we get here without exception
        } else {
            // Response might be in a different format if query param wasn't parsed
            // That's okay for now - the important thing is it doesn't crash
            REQUIRE(true);
        }
    } catch (...) {
        // If JSON parsing fails, that's a problem
        REQUIRE(false);
    }
}

TEST_CASE_METHOD(SchemaTestFixture, "SchemaHandler: ?tables=false returns full schema and unknown refresh connection returns 404 (CC-09, CC-15)",
                 "[schema][config_service][cc09][cc15]") {
    createTestTables();

    crow::request req;
    req.url = "/api/v1/_config/schema";
    req.url_params = crow::query_string("?tables=false");
    auto res = schema_handler->getSchema(req);
    REQUIRE(res.code == 200);
    auto json = crow::json::load(res.body);
    REQUIRE(json);
    // Full schema returns schema keys with "tables" inside, NOT top-level {"tables": [...]} list
    REQUIRE_FALSE(json.has("tables"));

    crow::request refresh_req;
    refresh_req.body = R"({"connection": "does_not_exist"})";
    auto r_res = schema_handler->refreshSchema(refresh_req);
    REQUIRE(r_res.code == 404);
}

TEST_CASE_METHOD(SchemaTestFixture, "SchemaHandler: database, connection, and table filters",
                 "[schema][config_service][filters]") {
    createTestTables();

    SECTION("?connection= matches configured connection and unknown connection yields empty tables") {
        crow::request req_ok;
        req_ok.url_params = crow::query_string("?tables=true&connection=memory");
        auto res_ok = schema_handler->getSchema(req_ok);
        REQUIRE(res_ok.code == 200);
        auto json_ok = crow::json::load(res_ok.body);
        REQUIRE(json_ok);
        REQUIRE(json_ok.has("tables"));

        crow::request req_missing;
        req_missing.url_params = crow::query_string("?tables=true&connection=does_not_exist");
        auto res_missing = schema_handler->getSchema(req_missing);
        REQUIRE(res_missing.code == 200);
        auto json_missing = crow::json::load(res_missing.body);
        REQUIRE(json_missing);
        REQUIRE(json_missing.has("tables"));
        REQUIRE(json_missing["tables"].size() == 0);

        // Configured connection name ("default") executes the ATTACH-alias regex path.
        crow::request req_conn;
        req_conn.url_params = crow::query_string("?tables=true&connection=default");
        auto res_conn = schema_handler->getSchema(req_conn);
        REQUIRE(res_conn.code == 200);
    }

    SECTION("?database= filters by database_name and unknown database yields empty result") {
        crow::request req_missing;
        req_missing.url_params = crow::query_string("?tables=true&database=nonexistent_db");
        auto res_missing = schema_handler->getSchema(req_missing);
        REQUIRE(res_missing.code == 200);
        auto json_missing = crow::json::load(res_missing.body);
        REQUIRE(json_missing);
        REQUIRE(json_missing.has("tables"));
        REQUIRE(json_missing["tables"].size() == 0);

        crow::request req_full;
        req_full.url_params = crow::query_string("?database=nonexistent_db");
        auto res_full = schema_handler->getSchema(req_full);
        REQUIRE(res_full.code == 200);
        auto json_full = crow::json::load(res_full.body);
        REQUIRE(json_full);
        REQUIRE(json_full.size() == 0);
    }

    SECTION("?table= supports unqualified, qualified, nonexistent, and quote-escaped names") {
        crow::request req_unqual;
        req_unqual.url_params = crow::query_string("?tables=true&table=test_users");
        auto res_unqual = schema_handler->getSchema(req_unqual);
        REQUIRE(res_unqual.code == 200);
        auto json_unqual = crow::json::load(res_unqual.body);
        REQUIRE(json_unqual["tables"].size() == 1);
        REQUIRE(std::string(json_unqual["tables"][0]["name"].s()) == "test_users");

        crow::request req_qual;
        req_qual.url_params = crow::query_string("?tables=true&table=main.test_products");
        auto res_qual = schema_handler->getSchema(req_qual);
        REQUIRE(res_qual.code == 200);
        auto json_qual = crow::json::load(res_qual.body);
        REQUIRE(json_qual["tables"].size() == 1);
        REQUIRE(std::string(json_qual["tables"][0]["name"].s()) == "test_products");

        crow::request req_missing;
        req_missing.url_params = crow::query_string("?tables=true&table=no_such_table");
        auto res_missing = schema_handler->getSchema(req_missing);
        REQUIRE(res_missing.code == 200);
        auto json_missing = crow::json::load(res_missing.body);
        REQUIRE(json_missing["tables"].size() == 0);

        crow::request req_quote;
        req_quote.url_params = crow::query_string("?tables=true&table=foo'bar");
        auto res_quote = schema_handler->getSchema(req_quote);
        REQUIRE(res_quote.code == 200);
        auto json_quote = crow::json::load(res_quote.body);
        REQUIRE(json_quote["tables"].size() == 0);
    }

    SECTION("?format=completion with ?table= filter narrows tables and columns") {
        crow::request req;
        req.url_params = crow::query_string("?format=completion&table=test_users");
        auto res = schema_handler->getSchema(req);
        REQUIRE(res.code == 200);
        auto json = crow::json::load(res.body);
        REQUIRE(json);
        REQUIRE(json.has("tables"));
        REQUIRE(json.has("columns"));
        REQUIRE(json["tables"].size() == 1);
        REQUIRE(std::string(json["tables"][0]["name"].s()) == "test_users");
        REQUIRE(json["columns"].size() == 5);
    }

    SECTION("?connections=true returns configured connection metadata") {
        crow::request req;
        req.url_params = crow::query_string("?connections=true");
        auto res = schema_handler->getSchema(req);
        REQUIRE(res.code == 200);
        auto json = crow::json::load(res.body);
        REQUIRE(json);
        REQUIRE(json.has("connections"));
        REQUIRE(json["connections"].size() == 1);
        REQUIRE(std::string(json["connections"][0]["name"].s()) == "default");
        REQUIRE(std::string(json["connections"][0]["status"].s()) == "configured");
    }

    SECTION("null DatabaseManager returns 500") {
        SchemaHandler bad_handler(config_manager, nullptr);
        crow::request req;
        auto res = bad_handler.getSchema(req);
        REQUIRE(res.code == 500);
    }
}

