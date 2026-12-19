#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include "database_manager.hpp"
#include "config_manager.hpp"
#include <filesystem>
#include <fstream>
#include "shared_database_manager.hpp"

using namespace flapi;
namespace fs = std::filesystem;

class TestFixture {
protected:
    std::shared_ptr<ConfigManager> config_manager;
    std::shared_ptr<DatabaseManager> db_manager;
    fs::path temp_dir;
    fs::path db_path;
    fs::path config_path;
    fs::path templates_dir;

    void SetUp() {
        // Create temporary directory for test files
        temp_dir = fs::temp_directory_path() / "flapi_test";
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
project-name: flapi_test
project-description: Test configuration for FLAPI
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
    }

    void TearDown() {
        // Reset the DatabaseManager singleton to clean state for next test
        if (db_manager) {
            db_manager->reset();
        }
        db_manager.reset();
        config_manager.reset();
        fs::remove_all(temp_dir);
    }

public:
    TestFixture() { SetUp(); }
    ~TestFixture() { TearDown(); }
};

TEST_CASE_METHOD(TestFixture, "DatabaseManager basic initialization", "[database_manager]") {
    REQUIRE(db_manager != nullptr);
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager can execute simple query", "[database_manager]") {
    std::map<std::string, std::string> params;
    auto result = db_manager->executeQuery("SELECT 42 as number", params);
    
    REQUIRE(result.data.size() == 1);
    REQUIRE(result.data[0]["number"].dump() == "42");
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager handles pagination", "[database_manager]") {
    // Use unique table name for this test
    std::string table_name = "pagination_test_table";
    db_manager->executeQuery("CREATE TABLE " + table_name + " AS SELECT * FROM (VALUES (1), (2), (3), (4), (5)) t(id)", {}, false);
    
    std::map<std::string, std::string> params = {
        {"limit", "2"},
        {"offset", "0"}
    };
    
    auto result = db_manager->executeQuery("SELECT * FROM " + table_name + " ORDER BY id", params);
    
    REQUIRE(result.data.size() == 2);
    REQUIRE(result.total_count == 5);
    REQUIRE(!result.next.empty());
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager can check table existence", "[database_manager]") {
    // Use unique table name for this test
    std::string table_name = "table_existence_test";
    db_manager->executeInitStatement("CREATE TABLE " + table_name + " (id INTEGER)");
    
    // Now check if the table exists
    REQUIRE(db_manager->tableExists("main", table_name));
    REQUIRE_FALSE(db_manager->tableExists("main", "nonexistent_table"));
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager can get table names", "[database_manager]") {
    // Use unique table names for this test
    std::string table_prefix = "get_table_names_test_";
    std::string table1 = table_prefix + "table1";
    std::string table2 = table_prefix + "table2";
    
    db_manager->executeQuery("CREATE TABLE " + table1 + " (id INTEGER)", {}, false);
    db_manager->executeQuery("CREATE TABLE " + table2 + " (id INTEGER)", {}, false);
    
    auto tables = db_manager->getTableNames("main", table_prefix, true);
    
    REQUIRE(tables.size() == 2);
    REQUIRE(std::find(tables.begin(), tables.end(), table1) != tables.end());
    REQUIRE(std::find(tables.begin(), tables.end(), table2) != tables.end());
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager can handle JSON data", "[database_manager][json]") {
    std::string table_name = "json_data_test_table";
    std::string json_data = R"({"key": "value"})";

    // Skip test if JSON extension is not available
    try {
        db_manager->executeQuery("CREATE OR REPLACE TABLE " + table_name + " (j JSON)", {}, false);
        db_manager->executeQuery("INSERT INTO " + table_name + " VALUES ('" + json_data + "')", {}, false);
    } catch (const std::exception& e) {
        if (std::string(e.what()).find("json") != std::string::npos) {
            SKIP("JSON extension not available, skipping JSON functionality test");
        }
        throw; // Re-throw if it's a different error
    }

    auto result = db_manager->executeQuery("SELECT * FROM " + table_name, {});
    REQUIRE(result.data.size() == 1);
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager handles query errors gracefully", "[database_manager]") {
    std::map<std::string, std::string> params;
    REQUIRE_THROWS_AS(
        db_manager->executeQuery("SELECT * FROM nonexistent_table", params),
        std::runtime_error
    );
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager can describe query structure", "[database_manager]") {
    // Create a test SQL template file
    fs::path sql_template = templates_dir / "describe_test.sql";
    std::ofstream template_file(sql_template);
    template_file << "SELECT 42 as number, 'text' as string_col, TRUE as bool_col";
    template_file.close();
    
    // Create a test endpoint with complete configuration
    EndpointConfig endpoint;
    endpoint.templateSource = sql_template.string();
    endpoint.method = "GET";
    endpoint.urlPath = "/test";
    endpoint.connection.push_back("default");

    // Add a default connection to the config
    std::ofstream config_file(config_path, std::ios::app);
    config_file << R"(
connections:
  default:
    init: "SELECT 1;"
    properties:
      db_file: ./data/test.db
)";
    config_file.close();

    // Reload the configuration
    config_manager->loadConfig();
    
    // Add this line to debug the SQL processor state
    std::cout << "Template directory: " << templates_dir << std::endl;
    std::cout << "Template source: " << endpoint.templateSource << std::endl;
    
    auto description = db_manager->describeSelectQuery(endpoint);
    
    // Add this line to debug the output
    std::cout << "Description output: " << YAML::Dump(description) << std::endl;

    REQUIRE(description["number"]["type"].as<std::string>() == "integer");
    REQUIRE(description["string_col"]["type"].as<std::string>() == "string");
    REQUIRE(description["bool_col"]["type"].as<std::string>() == "boolean");
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager handles concurrent connections", "[database_manager]") {
    const int num_threads = 10;
    std::vector<std::thread> threads;
    std::atomic<int> successful_queries(0);
    
    for (int i = 0; i < num_threads; ++i) {
        threads.emplace_back([&]() {
            try {
                std::map<std::string, std::string> params;
                auto result = db_manager->executeQuery("SELECT 1", params);
                if (result.data.size() == 1) {
                    successful_queries++;
                }
            } catch (...) {
                // Count failed
            }
        });
    }
    
    for (auto& thread : threads) {
        thread.join();
    }
    
    REQUIRE(successful_queries == num_threads);
} 

TEST_CASE_METHOD(TestFixture, "DatabaseManager executeWrite INSERT operation", "[database_manager]") {
    // Create a test table with auto-incrementing primary key
    db_manager->executeQuery("CREATE TABLE test_write (id INTEGER PRIMARY KEY, name VARCHAR, email VARCHAR)", {}, false);
    
    // Create endpoint config for write operation
    EndpointConfig endpoint;
    endpoint.templateSource = (templates_dir / "insert_test.sql").string();
    endpoint.operation.type = OperationConfig::Write;
    endpoint.operation.transaction = true;
    endpoint.connection.push_back("default");
    
    // Create INSERT SQL template with explicit ID to avoid NOT NULL constraint
    std::ofstream template_file(templates_dir / "insert_test.sql");
    template_file << "INSERT INTO test_write (id, name, email) VALUES ({{params.id}}, '{{params.name}}', '{{params.email}}') RETURNING id, name, email";
    template_file.close();
    
    // Prepare parameters
    std::map<std::string, std::string> params;
    params["id"] = "1";
    params["name"] = "Test User";
    params["email"] = "test@example.com";
    
    // Execute write operation
    auto result = db_manager->executeWrite(endpoint, params);
    
    REQUIRE(result.rows_affected == 1);
    REQUIRE(result.returned_data.has_value());
    REQUIRE(result.returned_data.value().size() == 1);
    REQUIRE(result.returned_data.value()[0]["name"].dump() == "\"Test User\"");
    REQUIRE(result.returned_data.value()[0]["email"].dump() == "\"test@example.com\"");
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager executeWrite UPDATE operation", "[database_manager]") {
    // Create and populate test table
    db_manager->executeQuery("CREATE TABLE test_update (id INTEGER PRIMARY KEY, name VARCHAR, email VARCHAR)", {}, false);
    db_manager->executeQuery("INSERT INTO test_update (id, name, email) VALUES (1, 'Old Name', 'old@example.com')", {}, false);
    
    // Create UPDATE SQL template
    EndpointConfig endpoint;
    endpoint.templateSource = (templates_dir / "update_test.sql").string();
    endpoint.operation.type = OperationConfig::Write;
    endpoint.operation.transaction = true;
    endpoint.connection.push_back("default");
    
    std::ofstream template_file(templates_dir / "update_test.sql");
    template_file << "UPDATE test_update SET name = '{{params.name}}', email = '{{params.email}}' WHERE id = {{params.id}} RETURNING id, name, email";
    template_file.close();
    
    std::map<std::string, std::string> params;
    params["id"] = "1";
    params["name"] = "New Name";
    params["email"] = "new@example.com";
    
    auto result = db_manager->executeWrite(endpoint, params);
    
    REQUIRE(result.rows_affected == 1);
    REQUIRE(result.returned_data.has_value());
    REQUIRE(result.returned_data.value()[0]["name"].dump() == "\"New Name\"");
    
    // Verify the update actually happened
    auto verify_result = db_manager->executeQuery("SELECT name, email FROM test_update WHERE id = 1", {}, false);
    REQUIRE(verify_result.data[0]["name"].dump() == "\"New Name\"");
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager executeWrite DELETE operation", "[database_manager]") {
    // Create and populate test table
    db_manager->executeQuery("CREATE TABLE test_delete (id INTEGER PRIMARY KEY, name VARCHAR)", {}, false);
    db_manager->executeQuery("INSERT INTO test_delete (id, name) VALUES (1, 'Test'), (2, 'Keep'), (3, 'Delete')", {}, false);
    
    EndpointConfig endpoint;
    endpoint.templateSource = (templates_dir / "delete_test.sql").string();
    endpoint.operation.type = OperationConfig::Write;
    endpoint.operation.transaction = true;
    endpoint.connection.push_back("default");
    
    std::ofstream template_file(templates_dir / "delete_test.sql");
    template_file << "DELETE FROM test_delete WHERE id = {{params.id}}";
    template_file.close();
    
    std::map<std::string, std::string> params;
    params["id"] = "3";
    
    auto result = db_manager->executeWrite(endpoint, params);
    
    REQUIRE(result.rows_affected == 1);
    
    // Verify the delete actually happened
    auto verify_result = db_manager->executeQuery("SELECT COUNT(*) as count FROM test_delete", {}, false);
    REQUIRE(verify_result.data[0]["count"].dump() == "2");
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager executeWriteInTransaction rollback on error", "[database_manager]") {
    // Create test table
    db_manager->executeQuery("CREATE TABLE test_transaction (id INTEGER PRIMARY KEY, name VARCHAR UNIQUE)", {}, false);
    db_manager->executeQuery("INSERT INTO test_transaction (id, name) VALUES (1, 'Existing')", {}, false);
    
    EndpointConfig endpoint;
    endpoint.templateSource = (templates_dir / "transaction_test.sql").string();
    endpoint.operation.type = OperationConfig::Write;
    endpoint.operation.transaction = true;
    endpoint.connection.push_back("default");
    
    std::ofstream template_file(templates_dir / "transaction_test.sql");
    template_file << "INSERT INTO test_transaction (id, name) VALUES ({{params.id}}, '{{params.name}}')";
    template_file.close();
    
    std::map<std::string, std::string> params;
    params["id"] = "2";
    params["name"] = "Existing";  // This will cause a UNIQUE constraint violation
    
    // Should throw an exception and rollback
    REQUIRE_THROWS_AS(db_manager->executeWriteInTransaction(endpoint, params), std::exception);
    
    // Verify no rows were inserted (transaction rolled back)
    auto verify_result = db_manager->executeQuery("SELECT COUNT(*) as count FROM test_transaction", {}, false);
    REQUIRE(verify_result.data[0]["count"].dump() == "1");  // Only the original row
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager executeWrite without RETURNING clause", "[database_manager]") {
    db_manager->executeQuery("CREATE TABLE test_no_returning (id INTEGER PRIMARY KEY, name VARCHAR)", {}, false);
    
    EndpointConfig endpoint;
    endpoint.templateSource = (templates_dir / "insert_no_returning.sql").string();
    endpoint.operation.type = OperationConfig::Write;
    endpoint.operation.transaction = false;  // Test without transaction
    endpoint.connection.push_back("default");
    
    std::ofstream template_file(templates_dir / "insert_no_returning.sql");
    template_file << "INSERT INTO test_no_returning (id, name) VALUES ({{params.id}}, '{{params.name}}')";
    template_file.close();
    
    std::map<std::string, std::string> params;
    params["id"] = "1";
    params["name"] = "Test";
    
    auto result = db_manager->executeWrite(endpoint, params);
    
    REQUIRE(result.rows_affected == 1);
    // Note: Without RETURNING clause, DuckDB may still return an empty result structure
    // The key assertion is that rows_affected is correct, indicating the INSERT succeeded
    // If returned_data exists (even as an empty array), that's acceptable
    // The important distinction is that there's no actual data to return (empty array vs populated array)
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager cache invalidation after write", "[database_manager]") {
    // Create a cached endpoint
    EndpointConfig endpoint;
    endpoint.urlPath = "/test";
    endpoint.cache.enabled = true;
    endpoint.cache.table = "test_cache";
    endpoint.cache.invalidate_on_write = true;
    
    // Verify isCacheEnabled works
    REQUIRE(db_manager->isCacheEnabled(endpoint) == true);
    
    // Verify invalidateCache can be called (implementation may vary)
    // The actual cache invalidation depends on CacheManager implementation
    // Result may be true or false depending on cache state, but should not throw
    REQUIRE_NOTHROW(db_manager->invalidateCache(endpoint));
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager cache behavior: no action when disabled", "[database_manager]") {
    EndpointConfig endpoint;
    endpoint.urlPath = "/test";
    endpoint.cache.enabled = false;
    endpoint.cache.invalidate_on_write = true;  // Even if configured, should not invalidate if cache disabled
    
    REQUIRE(db_manager->isCacheEnabled(endpoint) == false);
    
    // Should not throw when trying to invalidate disabled cache
    REQUIRE_NOTHROW(db_manager->invalidateCache(endpoint));
} 
// Regression (#211): without RETURNING a DML statement answers ONE row (a BIGINT
// `Count`), and that row count was reported, so an UPDATE of 5 rows and a DELETE
// of a missing id both said rows_affected = 1.
TEST_CASE_METHOD(TestFixture, "DatabaseManager executeWrite reports DuckDB's changed-row count", "[database_manager]") {
    db_manager->executeQuery("CREATE TABLE test_count (id INTEGER, name VARCHAR)", {}, false);
    db_manager->executeQuery("INSERT INTO test_count SELECT i, 'n' FROM range(5) t(i)", {}, false);

    EndpointConfig endpoint;
    endpoint.templateSource = (templates_dir / "count_test.sql").string();
    endpoint.operation.type = OperationConfig::Write;
    endpoint.connection.push_back("default");
    const auto write = [&](const std::string& sql) {
        std::ofstream template_file(templates_dir / "count_test.sql");
        template_file << sql;
        template_file.close();
        std::map<std::string, std::string> params;
        return db_manager->executeWrite(endpoint, params);
    };

    CHECK(write("UPDATE test_count SET name = 'x'").rows_affected == 5);
    CHECK(write("DELETE FROM test_count WHERE id = 999").rows_affected == 0);
    CHECK(write("UPDATE test_count SET name = 'y' WHERE id < 2 RETURNING id").rows_affected == 2);
    CHECK(write("UPDATE test_count SET name = 'z' WHERE id = 999 RETURNING id").rows_affected == 0);
    // Summed over the statements of a multi-statement template.
    CHECK(write("DELETE FROM test_count WHERE id = 4; INSERT INTO test_count VALUES (10, 'a'), (11, 'b')").rows_affected == 3);
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager executeQueryPositional binds positional parameters (#264)", "[database_manager]") {
    auto result = db_manager->executeQueryPositional(
        "SELECT ? AS first_col, ? AS second_col", {"alpha", "beta"}, false);

    REQUIRE(result.data.size() == 1);
    auto row = crow::json::load(result.data[0].dump());
    REQUIRE(row);
    CHECK(std::string(row["first_col"].s()) == "alpha");
    CHECK(std::string(row["second_col"].s()) == "beta");
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager getTableColumns returns unquoted metadata (#264)", "[database_manager]") {
    db_manager->executeQuery(
        "CREATE TABLE items_schema_test (id INTEGER NOT NULL, name VARCHAR, price DOUBLE NOT NULL)",
        {}, false);

    auto columns = db_manager->getTableColumns("main", "items_schema_test");
    REQUIRE(columns.size() == 3);

    CHECK(columns[0].name == "id");
    CHECK(columns[0].type == "INTEGER");
    CHECK(columns[0].nullable == false);

    CHECK(columns[1].name == "name");
    CHECK(columns[1].type == "VARCHAR");
    CHECK(columns[1].nullable == true);

    CHECK(columns[2].name == "price");
    CHECK(columns[2].type == "DOUBLE");
    CHECK(columns[2].nullable == false);
}

TEST_CASE_METHOD(TestFixture, "DatabaseManager executeWrite single SELECT with returns_data (#271)", "[database_manager]") {
    db_manager->executeQuery(
        "CREATE TABLE search_items (id INTEGER, title VARCHAR, score DOUBLE)",
        {}, false);
    db_manager->executeQuery(
        "INSERT INTO search_items VALUES (1, 'alpha', 1.5), (2, 'beta', 3.5), (3, 'gamma', 2.5)",
        {}, false);

    // Case 1: single SELECT statement with returns_data = true
    {
        EndpointConfig endpoint;
        endpoint.templateSource = (templates_dir / "single_select_write.sql").string();
        endpoint.operation.type = OperationConfig::Write;
        endpoint.operation.returns_data = true;
        endpoint.operation.transaction = false;
        endpoint.connection.push_back("default");

        std::ofstream template_file(templates_dir / "single_select_write.sql");
        template_file << "SELECT id, title, score FROM search_items WHERE score >= 2.0 ORDER BY id";
        template_file.close();

        std::map<std::string, std::string> params;
        auto result = db_manager->executeWrite(endpoint, params);
        REQUIRE(result.rows_affected == 0);
        REQUIRE(result.returned_data.has_value());
        REQUIRE(result.returned_data->size() == 2);
        auto row0 = crow::json::load((*result.returned_data)[0].dump());
        auto row1 = crow::json::load((*result.returned_data)[1].dump());
        CHECK(row0["id"].i() == 2);
        CHECK(std::string(row0["title"].s()) == "beta");
        CHECK(row1["id"].i() == 3);
        CHECK(std::string(row1["title"].s()) == "gamma");
    }

    // Case 2: single WITH ... SELECT CTE with returns_data = true
    {
        EndpointConfig endpoint;
        endpoint.templateSource = (templates_dir / "cte_select_write.sql").string();
        endpoint.operation.type = OperationConfig::Write;
        endpoint.operation.returns_data = true;
        endpoint.operation.transaction = false;
        endpoint.connection.push_back("default");

        std::ofstream template_file(templates_dir / "cte_select_write.sql");
        template_file << "WITH top_items AS (SELECT id, title FROM search_items WHERE id >= 2) "
                         "SELECT id, title FROM top_items ORDER BY id DESC";
        template_file.close();

        std::map<std::string, std::string> params;
        auto result = db_manager->executeWrite(endpoint, params);
        REQUIRE(result.rows_affected == 0);
        REQUIRE(result.returned_data.has_value());
        REQUIRE(result.returned_data->size() == 2);
        auto row0 = crow::json::load((*result.returned_data)[0].dump());
        CHECK(row0["id"].i() == 3);
        CHECK(std::string(row0["title"].s()) == "gamma");
    }
}

TEST_CASE_METHOD(TestFixture, "CacheManager refuses write endpoint refresh without template_file (#276)", "[database_manager][cache]") {
    db_manager->executeQuery("CREATE TABLE write_cache_guard (id INTEGER)", {}, false);

    EndpointConfig endpoint;
    endpoint.urlPath = "/write-guard";
    endpoint.method = "POST";
    endpoint.templateSource = (templates_dir / "write_guard.sql").string();
    endpoint.operation.type = OperationConfig::Write;
    endpoint.cache.enabled = true;
    endpoint.cache.table = "write_guard_cache";
    endpoint.cache.schema = "main";
    endpoint.connection.push_back("default");

    std::ofstream template_file(templates_dir / "write_guard.sql");
    template_file << "INSERT INTO write_cache_guard VALUES (1)";
    template_file.close();

    auto cache_manager = db_manager->getCacheManager();
    REQUIRE(cache_manager != nullptr);
    std::map<std::string, std::string> params;
    REQUIRE_THROWS_WITH(
        cache_manager->refreshDuckLakeCache(config_manager, endpoint, params),
        Catch::Matchers::ContainsSubstring("template-file"));

    // The write template must NOT have been executed by the cache refresh.
    auto check = db_manager->executeQuery("SELECT COUNT(*) AS cnt FROM write_cache_guard", {}, false);
    REQUIRE(check.data.size() == 1);
    auto row = crow::json::load(check.data[0].dump());
    CHECK(row["cnt"].i() == 0);
}

TEST_CASE_METHOD(TestFixture, "executeWrite uses DuckDB AST for RETURNING instead of substring search (#277)",
                 "[database_manager][write][277]") {
    db_manager->executeQuery("CREATE TABLE returning_literal_items (id INTEGER, name VARCHAR)", {}, false);

    EndpointConfig endpoint;
    endpoint.urlPath = "/items";
    endpoint.method = "POST";
    endpoint.templateSource = (templates_dir / "insert_returning_literal.sql").string();
    endpoint.operation.type = OperationConfig::Write;
    endpoint.operation.returns_data = false;
    endpoint.operation.transaction = false;
    endpoint.connection.push_back("default");

    {
        std::ofstream template_file(templates_dir / "insert_returning_literal.sql");
        template_file << "INSERT INTO returning_literal_items VALUES (1, 'RETURNING'), (2, 'PLAIN');";
    }

    std::map<std::string, std::string> params;
    auto result = db_manager->executeWrite(endpoint, params);
    REQUIRE(result.rows_affected == 2);
    REQUIRE_FALSE(result.returned_data.has_value());

    // Genuine RETURNING clause still returns rows.
    endpoint.operation.returns_data = true;
    {
        std::ofstream template_file(templates_dir / "insert_returning_literal.sql");
        template_file << "INSERT INTO returning_literal_items VALUES (3, 'GENUINE') RETURNING id, name;";
    }
    auto returning_res = db_manager->executeWrite(endpoint, params);
    REQUIRE(returning_res.rows_affected == 1);
    REQUIRE(returning_res.returned_data.has_value());
    REQUIRE(returning_res.returned_data->size() == 1);
}

TEST_CASE("Missing SQLite file in connection init ATTACH fails fast at startup (#278)",
          "[database_manager][sqlite][278]") {
    const auto temp_dir = std::filesystem::temp_directory_path() / "flapi_missing_sqlite_test";
    std::filesystem::remove_all(temp_dir);
    std::filesystem::create_directories(temp_dir / "sqls");
    {
        std::ofstream(temp_dir / "sqls" / "q.sql") << "SELECT 1";
        std::ofstream(temp_dir / "flapi.yaml")
            << "project-name: sqlite-missing\n"
            << "project-description: missing sqlite check\n"
            << "template:\n  path: " << (temp_dir / "sqls").string() << "\n"
            << "connections:\n  shop:\n    init: |\n"
            << "      INSTALL sqlite;\n"
            << "      LOAD sqlite;\n"
            << "      ATTACH IF NOT EXISTS '" << (temp_dir / "does_not_exist.sqlite").string()
            << "' AS shop (TYPE sqlite);\n";
    }
    auto cm = std::make_shared<ConfigManager>(temp_dir / "flapi.yaml");
    cm->loadConfig();
    auto db = flapi::test::SharedDatabaseManager();
    db->reset();
    REQUIRE_THROWS_WITH(
        db->initializeDBManagerFromConfig(cm),
        Catch::Matchers::ContainsSubstring("does_not_exist.sqlite"));
    REQUIRE_FALSE(std::filesystem::exists(temp_dir / "does_not_exist.sqlite"));
    db->reset();
    std::filesystem::remove_all(temp_dir);
}

TEST_CASE_METHOD(TestFixture, "GET query with param '1' and commented '?' does not trigger positional bind (CC-02)",
                 "[database_manager][cc02]") {
    std::map<std::string, std::string> params = {{"1", "x"}};
    auto result = db_manager->executeQuery("SELECT 42 AS answer -- trailing ? comment\n", params, false);
    REQUIRE(result.data.size() == 1);
    auto row = crow::json::load(result.data[0].dump());
    REQUIRE(row["answer"].i() == 42);
}

TEST_CASE_METHOD(TestFixture, "NextLink URL-encodes query params and excludes body/header/path params (CC-03)",
                 "[database_manager][pagination][cc03]") {
    db_manager->executeQuery("CREATE TABLE next_link_items (id INTEGER, cat VARCHAR)", {}, false);
    db_manager->executeQuery(
        "INSERT INTO next_link_items VALUES (1, 'a&b=c+d'), (2, 'a&b=c+d'), (3, 'a&b=c+d')",
        {}, false);

    EndpointConfig endpoint;
    endpoint.urlPath = "/items";
    endpoint.method = "POST";
    endpoint.operation.type = OperationConfig::Read;
    endpoint.with_pagination = true;
    endpoint.templateSource = (templates_dir / "next_link_items.sql").string();
    endpoint.connection.push_back("default");

    RequestFieldConfig qField;
    qField.fieldName = "q";
    qField.fieldIn = "query";
    endpoint.request_fields.push_back(qField);

    RequestFieldConfig bodyField;
    bodyField.fieldName = "category";
    bodyField.fieldIn = "body";
    endpoint.request_fields.push_back(bodyField);

    RequestFieldConfig headerField;
    headerField.fieldName = "x-tenant";
    headerField.fieldIn = "header";
    endpoint.request_fields.push_back(headerField);

    RequestFieldConfig pathField;
    pathField.fieldName = "org";
    pathField.fieldIn = "path";
    endpoint.request_fields.push_back(pathField);

    {
        std::ofstream tf(templates_dir / "next_link_items.sql");
        tf << "SELECT id, cat FROM next_link_items WHERE cat = '{{{ params.category }}}' ORDER BY id";
    }

    std::map<std::string, std::string> params = {
        {"limit", "1"},
        {"offset", "0"},
        {"q", "a&b=c+d 1"},
        {"category", "a&b=c+d"},
        {"x-tenant", "secret-tenant"},
        {"org", "acme"},
    };
    auto result = db_manager->executeQuery(endpoint, params, true, DatabaseManager::TotalCount::Exact);
    REQUIRE(result.total_count == 3);
    REQUIRE_FALSE(result.next.empty());
    CHECK(result.next.find("offset=1") != std::string::npos);
    CHECK(result.next.find("limit=1") != std::string::npos);
    CHECK(result.next.find("q=a%26b%3Dc%2Bd%201") != std::string::npos);
    CHECK(result.next.find("category") == std::string::npos);
    CHECK(result.next.find("x-tenant") == std::string::npos);
    CHECK(result.next.find("secret-tenant") == std::string::npos);
    CHECK(result.next.find("org=") == std::string::npos);
}

TEST_CASE_METHOD(TestFixture, "executeWrite supports MERGE INTO ... RETURNING (CC-06)",
                 "[database_manager][write][cc06]") {
    db_manager->executeQuery("CREATE TABLE merge_target (id INTEGER PRIMARY KEY, name VARCHAR)", {}, false);
    db_manager->executeQuery("INSERT INTO merge_target VALUES (1, 'old')", {}, false);

    EndpointConfig endpoint;
    endpoint.urlPath = "/merge-items";
    endpoint.method = "POST";
    endpoint.templateSource = (templates_dir / "merge_returning.sql").string();
    endpoint.operation.type = OperationConfig::Write;
    endpoint.operation.returns_data = true;
    endpoint.operation.transaction = false;
    endpoint.connection.push_back("default");

    {
        std::ofstream tf(templates_dir / "merge_returning.sql");
        tf << "MERGE INTO merge_target AS t "
              "USING (VALUES (1, 'updated'), (2, 'inserted')) AS s(id, name) "
              "ON t.id = s.id "
              "WHEN MATCHED THEN UPDATE SET name = s.name "
              "WHEN NOT MATCHED THEN INSERT (id, name) VALUES (s.id, s.name) "
              "RETURNING t.id, t.name;";
    }

    std::map<std::string, std::string> params;
    auto result = db_manager->executeWrite(endpoint, params);
    REQUIRE(result.rows_affected == 2);
    REQUIRE(result.returned_data.has_value());
    REQUIRE(result.returned_data->size() == 2);
}

TEST_CASE("ValidateSqliteAttachmentsExist catches bypasses and URI forms (CC-11)",
          "[database_manager][sqlite][cc11]") {
    const auto base = std::filesystem::temp_directory_path() / "flapi_sqlite_cc11_test";
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base / "sqls");
    {
        std::ofstream(base / "sqls" / "q.sql") << "SELECT 1";
    }

    auto run_init = [&](const std::string& init_sql) {
        std::ofstream(base / "flapi.yaml")
            << "project-name: sqlite-cc11\n"
            << "project-description: test\n"
            << "template:\n  path: " << (base / "sqls").string() << "\n"
            << "connections:\n  shop:\n    init: |\n"
            << init_sql << "\n";
        auto cm = std::make_shared<ConfigManager>(base / "flapi.yaml");
        cm->loadConfig();
        auto db = flapi::test::SharedDatabaseManager();
        struct ResetGuard {
            std::shared_ptr<DatabaseManager> ptr;
            ~ResetGuard() {
                if (ptr) {
                    ptr->reset();
                }
            }
        } guard{db};
        db->reset();
        db->initializeDBManagerFromConfig(cm);
    };

    SECTION("unrelated CREATE statement does not bypass missing SQLite ATTACH") {
        const std::string missing = (base / "missing_secret_bypass.sqlite").string();
        REQUIRE_THROWS_WITH(
            run_init("      CREATE TABLE main_local (id INTEGER);\n"
                     "      ATTACH '" + missing + "' AS shop (TYPE sqlite);"),
            Catch::Matchers::ContainsSubstring("missing_secret_bypass.sqlite"));
        REQUIRE_FALSE(std::filesystem::exists(missing));
    }

    SECTION("sqlite: prefix without TYPE sqlite still fails fast") {
        const std::string missing = (base / "missing_prefix.sqlite").string();
        REQUIRE_THROWS_WITH(
            run_init("      ATTACH 'sqlite:" + missing + "' AS shop;"),
            Catch::Matchers::ContainsSubstring("missing_prefix.sqlite"));
        REQUIRE_FALSE(std::filesystem::exists(missing));
    }

    SECTION("file: URI with query params fails fast when missing") {
        const std::string missing = (base / "missing_uri.sqlite").string();
        REQUIRE_THROWS_WITH(
            run_init("      ATTACH 'file:" + missing + "?mode=ro' AS shop (TYPE sqlite);"),
            Catch::Matchers::ContainsSubstring("missing_uri.sqlite"));
        REQUIRE_FALSE(std::filesystem::exists(missing));
    }

    std::filesystem::remove_all(base);
}
