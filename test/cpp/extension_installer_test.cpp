#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "config_manager.hpp"
#include "database_manager.hpp"
#include "extension_installer.hpp"
#include "test_utils.hpp"
#include "shared_database_manager.hpp"

#ifdef _WIN32
#define setenv(name, value, overwrite) _putenv_s(name, value)
#define unsetenv(name) _putenv((std::string(name) + "=").c_str())
#endif

using namespace flapi;
using namespace flapi::test;
namespace fs = std::filesystem;

namespace {

// Sets an environment variable for the lifetime of the guard and restores it after.
class EnvGuard {
public:
    EnvGuard(const char* name, const std::optional<std::string>& value) : _name(name) {
        if (const char* old = std::getenv(name)) {
            _old = old;
        }
        if (value) {
            setenv(name, value->c_str(), 1);
        } else {
            unsetenv(name);
        }
    }
    ~EnvGuard() {
        if (_old) {
            setenv(_name.c_str(), _old->c_str(), 1);
        } else {
            unsetenv(_name.c_str());
        }
    }

private:
    std::string _name;
    std::optional<std::string> _old;
};

std::string baseConfig(const std::string& duckdb_block, const std::string& connections_block = "") {
    return R"(
project-name: ext-test
project-description: Extension test
http-port: 8080
template:
  path: ./sqls
)" + duckdb_block + R"(
connections:
  test:
    properties:
      path: ./data.parquet
)" + connections_block;
}

}  // namespace

TEST_CASE("duckdb.default-extensions keeps today's list when absent", "[extensions]") {
    EnvGuard dir("FLAPI_EXTENSION_DIRECTORY", std::nullopt);
    TempTestConfig temp(baseConfig(""), "ext_default");
    auto cm = temp.createConfigManager();
    const auto& ext = cm->getDuckDBConfig().default_extensions;
    REQUIRE(ext == std::vector<std::string>{"httpfs", "ducklake", "fts", "json", "postgres", "sqlite", "parquet"});
}

TEST_CASE("duckdb.default-extensions is configurable, and not passed to DuckDB as a setting", "[extensions]") {
    SECTION("a list") {
        TempTestConfig temp(baseConfig("duckdb:\n  default-extensions: [json, parquet]\n  threads: 2\n"), "ext_list");
        auto cm = temp.createConfigManager();
        REQUIRE(cm->getDuckDBConfig().default_extensions == std::vector<std::string>{"json", "parquet"});
        REQUIRE(cm->getDuckDBConfig().settings.count("default-extensions") == 0);
        REQUIRE(cm->getDuckDBConfig().settings.at("threads") == "2");
    }
    SECTION("an empty list") {
        TempTestConfig temp(baseConfig("duckdb:\n  default-extensions: []\n"), "ext_empty");
        auto cm = temp.createConfigManager();
        REQUIRE(cm->getDuckDBConfig().default_extensions.empty());
    }
    SECTION("a scalar is refused") {
        TempTestConfig temp(baseConfig("duckdb:\n  default-extensions: json\n"), "ext_scalar");
        REQUIRE_THROWS(temp.createConfigManager());
    }
}

TEST_CASE("FLAPI_EXTENSION_DIRECTORY sets extension_directory unless the config does", "[extensions]") {
    EnvGuard dir("FLAPI_EXTENSION_DIRECTORY", std::string("/opt/flapi/extensions"));
    SECTION("env fills the gap") {
        TempTestConfig temp(baseConfig(""), "ext_env_dir");
        auto cm = temp.createConfigManager();
        REQUIRE(cm->getDuckDBConfig().settings.at("extension_directory") == "/opt/flapi/extensions");
    }
    SECTION("the config wins") {
        TempTestConfig temp(baseConfig("duckdb:\n  extension_directory: /custom\n"), "ext_cfg_dir");
        auto cm = temp.createConfigManager();
        REQUIRE(cm->getDuckDBConfig().settings.at("extension_directory") == "/custom");
    }
}

TEST_CASE("FLAPI_EXTENSIONS_OFFLINE turns on offline extensions", "[extensions]") {
    {
        EnvGuard off("FLAPI_EXTENSIONS_OFFLINE", std::nullopt);
        TempTestConfig temp(baseConfig(""), "ext_online");
        REQUIRE_FALSE(temp.createConfigManager()->getDuckDBConfig().offline_extensions);
    }
    for (const std::string value : {"1", "true", "yes"}) {
        EnvGuard off("FLAPI_EXTENSIONS_OFFLINE", value);
        TempTestConfig temp(baseConfig(""), "ext_offline");
        REQUIRE(temp.createConfigManager()->getDuckDBConfig().offline_extensions);
    }
}

TEST_CASE("ParseExtensionSpec reads name[@repository]", "[extensions]") {
    auto core = ParseExtensionSpec("httpfs");
    REQUIRE(core.has_value());
    REQUIRE(core->name == "httpfs");
    REQUIRE(core->repository.empty());

    auto community = ParseExtensionSpec("bigquery@community");
    REQUIRE(community.has_value());
    REQUIRE(community->name == "bigquery");
    REQUIRE(community->repository == "community");

    // Names are interpolated into SQL: anything but identifiers is refused.
    REQUIRE_FALSE(ParseExtensionSpec("").has_value());
    REQUIRE_FALSE(ParseExtensionSpec("json; DROP TABLE x").has_value());
    REQUIRE_FALSE(ParseExtensionSpec("json@").has_value());
    REQUIRE_FALSE(ParseExtensionSpec("json@comm'unity").has_value());
}

TEST_CASE("BuildInstallStatement quotes the name and names the repository", "[extensions]") {
    REQUIRE(BuildInstallStatement({"httpfs", ""}) == "INSTALL \"httpfs\";");
    REQUIRE(BuildInstallStatement({"bigquery", "community"}) == "INSTALL \"bigquery\" FROM community;");
}

TEST_CASE("ExtractInstallSpecs finds INSTALL statements in connection init SQL", "[extensions]") {
    const std::string init = R"(
        INSTALL 'bigquery' FROM community;
        LOAD 'bigquery';
        install postgres;
        FORCE INSTALL "spatial";
        SELECT 'INSTALL nothing';
    )";
    auto specs = ExtractInstallSpecs(init);
    REQUIRE(specs.size() == 3);
    REQUIRE(specs[0].name == "bigquery");
    REQUIRE(specs[0].repository == "community");
    REQUIRE(specs[1].name == "postgres");
    REQUIRE(specs[1].repository.empty());
    REQUIRE(specs[2].name == "spatial");
}

TEST_CASE("CollectExtensionSpecs merges defaults and connection inits without duplicates", "[extensions]") {
    TempTestConfig temp(baseConfig("duckdb:\n  default-extensions: [json, postgres]\n",
                                   "  bq:\n    init: |\n      INSTALL 'bigquery' FROM community;\n      INSTALL postgres;\n"),
                        "ext_collect");
    auto cm = temp.createConfigManager();
    auto specs = CollectExtensionSpecs(*cm);
    std::vector<std::string> names;
    for (const auto& spec : specs) {
        names.push_back(spec.repository.empty() ? spec.name : spec.name + "@" + spec.repository);
    }
    // core_functions stays first: every query needs it. DuckDB 2.0 builds it (with parquet, json
    // and icu) into flAPI, so this is a no-op load on a host without an extension directory.
    REQUIRE(names == std::vector<std::string>{"core_functions", "json", "postgres", "bigquery@community"});
}

TEST_CASE("CollectExtensionSpecs always includes the extensions flAPI itself needs", "[extensions]") {
    TempTestConfig temp(baseConfig("duckdb:\n  default-extensions: []\n"), "ext_collect_implicit");
    auto cm = temp.createConfigManager();
    auto specs = CollectExtensionSpecs(*cm);
    REQUIRE(specs.size() == 1);
    REQUIRE(specs.front().name == "core_functions");
}

TEST_CASE("Offline mode fails fast on a missing extension and names the fix", "[extensions][database_manager]") {
    // An empty extension directory: nothing may be found in ~/.duckdb from earlier tests.
    TempDirectory empty_dir("ext_offline_empty_dir");
    EnvGuard dir("FLAPI_EXTENSION_DIRECTORY", empty_dir.path());
    TempTestConfig temp(baseConfig("duckdb:\n  default-extensions: [flapi_test_missing_ext]\n"), "ext_offline_missing");
    EnvGuard off("FLAPI_EXTENSIONS_OFFLINE", std::string("1"));
    auto cm = temp.createConfigManager();
    auto db = flapi::test::SharedDatabaseManager();
    db->reset();
    try {
        db->initializeDBManagerFromConfig(cm);
        db->reset();
        FAIL("offline start with a missing extension must throw");
    } catch (const std::exception& ex) {
        const std::string what = ex.what();
        INFO(what);
        REQUIRE(what.find("flapi_test_missing_ext") != std::string::npos);
        // core_functions is linked in (DuckDB 2.0): only the genuinely missing extension is listed.
        REQUIRE(what.find("core_functions") == std::string::npos);
        REQUIRE(what.find("flapi extensions install") != std::string::npos);
    }
    db->reset();
}

TEST_CASE("Online mode still only warns about an extension it cannot load", "[extensions][database_manager]") {
    EnvGuard off("FLAPI_EXTENSIONS_OFFLINE", std::nullopt);
    TempTestConfig temp(baseConfig("duckdb:\n  default-extensions: [flapi_test_missing_ext]\n"), "ext_online_missing");
    auto cm = temp.createConfigManager();
    auto db = flapi::test::SharedDatabaseManager();
    db->reset();
    REQUIRE_NOTHROW(db->initializeDBManagerFromConfig(cm));
    db->reset();
}

TEST_CASE("InstallExtensions reports an extension it cannot install", "[extensions]") {
    // An unknown extension is a reported failure, not an exception, so a build step can print
    // every problem at once.
    TempDirectory dir("ext_install_unknown");
    std::ostringstream log;
    const int failures = InstallExtensions({{"flapi_test_missing_ext", ""}}, dir.path(), log);
    REQUIRE(failures == 1);
    REQUIRE(log.str().find("flapi_test_missing_ext") != std::string::npos);
}

namespace {
void touch(const fs::path& file) {
    fs::create_directories(file.parent_path());
    std::ofstream(file) << "x";
}
}  // namespace

TEST_CASE("FindShippedExtensions: the extensions/ directory next to the executable", "[extensions][shipped]") {
    TempDirectory dir("ext_shipped_find");
    const fs::path exe = fs::path(dir.path()) / "flapi";
    touch(exe);

    SECTION("no directory: nothing, and nothing worth logging") {
        const auto found = FindShippedExtensions(exe, "v2.0.1", "linux_amd64");
        REQUIRE_FALSE(found.root);
        REQUIRE(found.ignored.empty());
    }
    SECTION("this version and platform: used") {
        touch(fs::path(dir.path()) / "extensions" / "v2.0.1" / "linux_amd64" / "httpfs.duckdb_extension");
        const auto found = FindShippedExtensions(exe, "v2.0.1", "linux_amd64");
        REQUIRE(found.root);
        REQUIRE(*found.root == fs::path(dir.path()) / "extensions");
    }
    SECTION("another version or platform: ignored, and the reason names what is there") {
        touch(fs::path(dir.path()) / "extensions" / "v1.5.5" / "linux_amd64" / "httpfs.duckdb_extension");
        touch(fs::path(dir.path()) / "extensions" / "v2.0.1" / "osx_arm64" / "httpfs.duckdb_extension");
        const auto found = FindShippedExtensions(exe, "v2.0.1", "linux_amd64");
        REQUIRE_FALSE(found.root);
        REQUIRE(found.ignored.find("v1.5.5/linux_amd64") != std::string::npos);
        REQUIRE(found.ignored.find("v2.0.1/osx_arm64") != std::string::npos);
        REQUIRE(found.ignored.find("needs v2.0.1/linux_amd64") != std::string::npos);
    }
    SECTION("an empty platform directory does not count") {
        fs::create_directories(fs::path(dir.path()) / "extensions" / "v2.0.1" / "linux_amd64");
        const auto found = FindShippedExtensions(exe, "v2.0.1", "linux_amd64");
        REQUIRE_FALSE(found.root);
        REQUIRE(found.ignored.find("holds none") != std::string::npos);
    }
}

TEST_CASE("ExtensionDirectoriesStatement quotes every path as a SQL literal", "[extensions][shipped]") {
    REQUIRE(ExtensionDirectoriesStatement({"~/.duckdb/extensions", "/opt/it's here", "C:\\flapi\\extensions"}) ==
            "SET GLOBAL extension_directories = ['~/.duckdb/extensions', '/opt/it''s here', "
            "'C:\\flapi\\extensions']");
    // ... and DuckDB accepts it, backslashes and quotes intact.
    duckdb_database db = nullptr;
    REQUIRE(duckdb_open(nullptr, &db) == DuckDBSuccess);
    duckdb_connection con = nullptr;
    REQUIRE(duckdb_connect(db, &con) == DuckDBSuccess);
    duckdb_result result;
    REQUIRE(duckdb_query(con, ExtensionDirectoriesStatement({"/a/it's", "C:\\b"}).c_str(), &result) == DuckDBSuccess);
    duckdb_destroy_result(&result);
    REQUIRE(duckdb_query(con, "SELECT unnest(current_setting('extension_directories'))", &result) ==
            DuckDBSuccess);
    std::vector<std::string> values;
    for (idx_t row = 0; row < duckdb_row_count(&result); ++row) {
        char* value = duckdb_value_varchar(&result, 0, row);
        values.emplace_back(value);
        duckdb_free(value);
    }
    duckdb_destroy_result(&result);
    REQUIRE(values == std::vector<std::string>{"/a/it's", "C:\\b"});
    duckdb_disconnect(&con);
    duckdb_close(&db);
}

TEST_CASE("DefaultExtensions is what duckdb.default-extensions defaults to", "[extensions][shipped]") {
    TempTestConfig temp(baseConfig(""), "ext_defaults");
    auto cm = temp.createConfigManager();
    REQUIRE(cm->getDuckDBConfig().default_extensions == DefaultExtensions());
}

TEST_CASE("Extension URL repositories are parsed, extracted, and formatted (#278)", "[extensions][278]") {
    SECTION("ParseExtensionSpec accepts http/https URLs and refuses malformed specs") {
        auto http_spec = ParseExtensionSpec("erpl@http://get.erpl.io");
        REQUIRE(http_spec.has_value());
        REQUIRE(http_spec->name == "erpl");
        REQUIRE(http_spec->repository == "http://get.erpl.io");

        auto https_spec = ParseExtensionSpec("erpl@https://repo.example.com/duckdb/ext");
        REQUIRE(https_spec.has_value());
        REQUIRE(https_spec->name == "erpl");
        REQUIRE(https_spec->repository == "https://repo.example.com/duckdb/ext");

        REQUIRE_FALSE(ParseExtensionSpec("erpl@http://bad url").has_value());
        REQUIRE_FALSE(ParseExtensionSpec("erpl@http://").has_value());
        REQUIRE_FALSE(ParseExtensionSpec("erpl@ftp://unsupported.example.com").has_value());
    }

    SECTION("BuildInstallStatement quotes URL repositories as SQL literals") {
        REQUIRE(BuildInstallStatement({"erpl", "http://get.erpl.io"}) ==
                "INSTALL \"erpl\" FROM 'http://get.erpl.io';");
        REQUIRE(BuildInstallStatement({"bigquery", "community"}) ==
                "INSTALL \"bigquery\" FROM community;");
    }

    SECTION("ExtractInstallSpecs extracts quoted and unquoted URL repositories") {
        const std::string init = R"(
            INSTALL 'erpl' FROM 'http://get.erpl.io';
            INSTALL foo FROM 'https://ext.example.com/v1';
        )";
        auto specs = ExtractInstallSpecs(init);
        REQUIRE(specs.size() == 2);
        REQUIRE(specs[0].name == "erpl");
        REQUIRE(specs[0].repository == "http://get.erpl.io");
        REQUIRE(specs[1].name == "foo");
        REQUIRE(specs[1].repository == "https://ext.example.com/v1");
    }
}

TEST_CASE("duckdb.allow-unsigned-extensions controls DuckDB config (#278)", "[extensions][278]") {
    TempTestConfig temp(baseConfig("duckdb:\n  allow-unsigned-extensions: false\n"), "ext_unsigned_false");
    auto cm = temp.createConfigManager();
    auto db = flapi::test::SharedDatabaseManager();
    db->reset();
    REQUIRE_NOTHROW(db->initializeDBManagerFromConfig(cm));
    auto res = db->executeQuery("SELECT current_setting('allow_unsigned_extensions') AS v", {}, false);
    REQUIRE(res.data.size() == 1);
    auto row = crow::json::load(res.data[0].dump());
    REQUIRE(row["v"].b() == false);
    db->reset();
}
