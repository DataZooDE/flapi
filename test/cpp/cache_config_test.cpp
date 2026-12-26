#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <mutex>
#include <string>
#include <vector>

#include <crow.h>

#include "../../src/include/config_manager.hpp"
#include "test_utils.hpp"

using namespace flapi;
using namespace flapi::test;
using Catch::Matchers::ContainsSubstring;

// The top-level `cache:` block (#321, #322): one place for everything about caching, with DuckLake
// as one of two backends. The top-level `ducklake:` block it replaces is refused, not translated.

namespace {

std::string project(const std::string& blocks) {
    return "project-name: cache-config\n"
           "project-description: Cache configuration test\n"
           "template:\n"
           "  path: ./sqls\n"
           "connections:\n"
           "  test:\n"
           "    properties:\n"
           "      path: ./data.parquet\n" +
           blocks;
}

const char* const kDuckLakeCache = R"(cache:
  backend: ducklake
  ducklake:
    metadata-path: ./cache.ducklake
    data-path: ./cache_data
)";

// The load error, or "" when the configuration loads.
std::string loadError(const std::string& blocks) {
    TempTestConfig temp(project(blocks), "cache_config");
    try {
        temp.createConfigManager();
    } catch (const ConfigurationError& e) {
        return e.what();
    }
    return "";
}

class WarningCapture : public crow::ILogHandler {
public:
    WarningCapture() : _previous_level(crow::logger::get_current_log_level()) {
        crow::logger::setLogLevel(crow::LogLevel::Warning);
        crow::logger::setHandler(this);
    }
    ~WarningCapture() override {
        static crow::CerrLogHandler restore;
        crow::logger::setHandler(&restore);
        crow::logger::setLogLevel(_previous_level);
    }
    void log(const std::string& message, crow::LogLevel level) override {
        if (level >= crow::LogLevel::Warning) {
            std::lock_guard<std::mutex> lock(_mutex);
            _text += message + "\n";
        }
    }
    std::string text() {
        std::lock_guard<std::mutex> lock(_mutex);
        return _text;
    }

private:
    std::mutex _mutex;
    std::string _text;
    crow::LogLevel _previous_level;
};

std::string warningsFor(const std::string& blocks) {
    TempTestConfig temp(project(blocks), "cache_config_warn");
    WarningCapture capture;
    temp.createConfigManager();
    return capture.text();
}

}  // namespace

TEST_CASE("Without a cache block the cache is native", "[config_manager][cache_config]") {
    for (const std::string blocks : {"", "cache:\n", "cache: {}\n", "cache:\n  backend: native\n"}) {
        INFO("blocks: " << blocks);
        TempTestConfig temp(project(blocks), "cache_config_default");
        const auto cm = temp.createConfigManager();
        const auto& cache = cm->getGlobalCacheConfig();
        REQUIRE(cache.backend == CacheBackend::Native);
        REQUIRE_FALSE(cm->usesDuckLake());
        REQUIRE(cache.warmup == CacheWarmupMode::Always);
        REQUIRE(cache.scheduler.enabled);
        REQUIRE_FALSE(cache.scheduler.enabled_explicit);
        REQUIRE_FALSE(cache.scheduler.scan_interval.has_value());
    }
}

TEST_CASE("warmup and scheduler apply to both backends", "[config_manager][cache_config]") {
    const std::string shared = "  warmup: if-empty\n  scheduler:\n    enabled: false\n    scan-interval: 10s\n";
    for (const auto& blocks : {"cache:\n" + shared, kDuckLakeCache + shared}) {
        INFO("blocks: " << blocks);
        TempTestConfig temp(project(blocks), "cache_config_shared");
        const auto cm = temp.createConfigManager();
        const auto& cache = cm->getGlobalCacheConfig();
        REQUIRE(cache.warmup == CacheWarmupMode::IfEmpty);
        REQUIRE_FALSE(cache.scheduler.enabled);
        REQUIRE(cache.scheduler.enabled_explicit);
        REQUIRE(cache.scheduler.scan_interval == "10s");
    }
}

TEST_CASE("backend: ducklake reads cache.ducklake", "[config_manager][cache_config]") {
    SECTION("defaults") {
        TempTestConfig temp(project(kDuckLakeCache), "cache_config_dl");
        const auto cm = temp.createConfigManager();
        REQUIRE(cm->usesDuckLake());
        const auto& ducklake = cm->getDuckLakeConfig();
        REQUIRE(ducklake.alias == "cache");
        REQUIRE(ducklake.metadata_path == temp.dirPath() + "/cache.ducklake");
        REQUIRE(ducklake.data_path == temp.dirPath() + "/cache_data");
        REQUIRE_FALSE(ducklake.read_only);
    }
    SECTION("every key") {
        TempTestConfig temp(project(R"(cache:
  backend: ducklake
  ducklake:
    alias: lake
    metadata-path: ./cache.ducklake
    data-path: ./cache_data
    override-data-path: true
    read-only: true
    data-inlining-row-limit: 10
    retention:
      keep-last-snapshots: 5
      max-snapshot-age: 7d
    compaction:
      enabled: true
      schedule: '@daily'
      delete-threshold: 0.2
)"), "cache_config_dl_all");
        const auto cm = temp.createConfigManager();
        const auto& ducklake = cm->getDuckLakeConfig();
        REQUIRE(ducklake.alias == "lake");
        REQUIRE(ducklake.override_data_path);
        REQUIRE(ducklake.read_only);
        REQUIRE(ducklake.data_inlining_row_limit == 10u);
        REQUIRE(ducklake.retention.keep_last_snapshots == 5u);
        REQUIRE(ducklake.retention.max_snapshot_age == "7d");
        REQUIRE(ducklake.compaction.enabled);
        REQUIRE(ducklake.compaction.schedule == "@daily");
        REQUIRE(ducklake.compaction.delete_threshold == 0.2);
    }
    SECTION("metadata-path and data-path are required") {
        REQUIRE_THAT(loadError("cache:\n  backend: ducklake\n"), ContainsSubstring("cache.ducklake"));
        REQUIRE_THAT(loadError("cache:\n  backend: ducklake\n  ducklake:\n    data-path: ./d\n"),
                     ContainsSubstring("cache.ducklake.metadata-path"));
        REQUIRE_THAT(loadError("cache:\n  backend: ducklake\n  ducklake:\n    metadata-path: ./m\n"),
                     ContainsSubstring("cache.ducklake.data-path"));
        // An empty value read as the text "null", and DuckLake created a catalog of that name.
        REQUIRE_THAT(loadError("cache:\n  backend: ducklake\n  ducklake:\n    metadata-path:\n    data-path: ./d\n"),
                     ContainsSubstring("cache.ducklake.metadata-path"));
        REQUIRE_THAT(loadError("cache:\n  backend: ducklake\n  ducklake:\n    metadata-path: ./m\n    data-path: ''\n"),
                     ContainsSubstring("cache.ducklake.data-path"));
    }
}

TEST_CASE("Invalid cache settings are refused and name the key", "[config_manager][cache_config]") {
    const auto backend = loadError("cache:\n  backend: postgres\n");
    REQUIRE_THAT(backend, ContainsSubstring("cache.backend"));
    REQUIRE_THAT(backend, ContainsSubstring("native"));
    REQUIRE_THAT(backend, ContainsSubstring("ducklake"));

    REQUIRE_THAT(loadError("cache:\n  warmup: sometimes\n"), ContainsSubstring("cache.warmup"));
    REQUIRE_THAT(loadError("cache:\n  scheduler:\n    scan-interval: soon\n"),
                 ContainsSubstring("cache.scheduler.scan-interval"));
    REQUIRE_THAT(loadError(std::string(kDuckLakeCache) + "    compaction:\n      schedule: '0 3 * * *'\n"),
                 ContainsSubstring("cache.ducklake.compaction.schedule"));
    REQUIRE_THAT(loadError(std::string(kDuckLakeCache) + "    compaction:\n      delete-threshold: 2\n"),
                 ContainsSubstring("cache.ducklake.compaction.delete-threshold"));
    // A scalar where a block belongs would otherwise read as "nothing set".
    REQUIRE_THAT(loadError("cache: ducklake\n"), ContainsSubstring("backend: ducklake"));
    REQUIRE_THAT(loadError("cache:\n  scheduler: false\n"), ContainsSubstring("cache.scheduler"));
    REQUIRE_THAT(loadError("cache:\n  warmup: [never]\n"), ContainsSubstring("cache.warmup"));
    REQUIRE_THAT(loadError(std::string(kDuckLakeCache) + "    retention: 5\n"),
                 ContainsSubstring("cache.ducklake.retention"));
    REQUIRE_THAT(loadError(std::string(kDuckLakeCache) + "    compaction: true\n"),
                 ContainsSubstring("cache.ducklake.compaction"));
}

TEST_CASE("A block without content is the same as no block", "[config_manager][cache_config]") {
    REQUIRE(loadError("cache:\n  scheduler:\n").empty());
    REQUIRE(loadError(std::string(kDuckLakeCache) + "    retention:\n    compaction:\n").empty());
}

TEST_CASE("Settings left under cache.ducklake stop the load", "[config_manager][cache_config]") {
    // Moving the whole old block below `cache.ducklake` is the likeliest wrong migration. Ignored,
    // `warmup: never` would run every populate query the operator had switched off.
    REQUIRE_THAT(loadError(std::string(kDuckLakeCache) + "    warmup: never\n"),
                 ContainsSubstring("`cache.warmup`"));
    REQUIRE_THAT(loadError(std::string(kDuckLakeCache) + "    scheduler:\n      enabled: false\n"),
                 ContainsSubstring("`cache.scheduler`"));
    // Harmless with the backend selected, but it says what selects it.
    REQUIRE_THAT(warningsFor(std::string(kDuckLakeCache) + "    enabled: true\n"),
                 ContainsSubstring("cache.backend: ducklake"));
    REQUIRE_THAT(warningsFor("cache:\n  enabled: true\n"), ContainsSubstring("cache.backend: ducklake"));
}

TEST_CASE("cache.ducklake without backend: ducklake is an error", "[config_manager][cache_config]") {
    // A half-finished migration must not start on the native backend: replicas would stop sharing
    // one cache, and time travel would be gone, without a word.
    const std::string settings = "  ducklake:\n    metadata-path: ./cache.ducklake\n    data-path: ./cache_data\n";
    for (const auto& blocks : {"cache:\n" + settings, "cache:\n  backend: native\n" + settings}) {
        INFO("blocks: " << blocks);
        REQUIRE_THAT(loadError(blocks), ContainsSubstring("backend: ducklake"));
    }
}

TEST_CASE("The removed top-level ducklake block stops the load", "[config_manager][cache_config]") {
    SECTION("the message maps every key the block has, and never prints a value") {
        const auto error = loadError(R"(ducklake:
  enabled: true
  alias: lake
  metadata-path: postgres:host=db user=flapi password=hunter2
  data-path: s3://secret-bucket/cache
  warmup: never
  scheduler:
    enabled: true
  retention:
    keep-last-snapshots: 3
)");
        for (const std::string expected : {
                 "cache.backend: ducklake",
                 "ducklake.alias -> cache.ducklake.alias",
                 "ducklake.metadata-path -> cache.ducklake.metadata-path",
                 "ducklake.data-path -> cache.ducklake.data-path",
                 "ducklake.retention -> cache.ducklake.retention",
                 "ducklake.warmup -> cache.warmup",
                 "ducklake.scheduler -> cache.scheduler"}) {
            REQUIRE_THAT(error, ContainsSubstring(expected));
        }
        REQUIRE_THAT(error, !ContainsSubstring("hunter2"));
        REQUIRE_THAT(error, !ContainsSubstring("secret-bucket"));
        // Keys the block does not have would only be noise.
        REQUIRE_THAT(error, !ContainsSubstring("ducklake.compaction"));
    }
    SECTION("also when it was switched off") {
        // `enabled` was off by default, so a block without it never did anything either.
        const std::string off = GENERATE("  enabled: false\n", "  enabled: no\n", "  alias: cache\n");
        const auto error = loadError("ducklake:\n" + off);
        REQUIRE_THAT(error, ContainsSubstring("Remove the block"));
        REQUIRE_THAT(error, ContainsSubstring("cache.ducklake"));
    }
    SECTION("an unreadable `enabled` gets the mapping, not the advice to delete settings") {
        const auto error = loadError("ducklake:\n  enabled: 1\n  data-path: ./cache_data\n");
        REQUIRE_THAT(error, ContainsSubstring("ducklake.data-path -> cache.ducklake.data-path"));
        REQUIRE_THAT(error, !ContainsSubstring("Remove the block"));
    }
    SECTION("before anything else that is wrong") {
        // `flapi pack --skip-validation` packs other broken configurations, so this one must be told apart.
        const std::string other = GENERATE("server:\n  port: 9000\n", "environment-whitelist: ['^X$']\n",
                                           "cors: '{{env.NOT_LISTED}}'\n");
        TempTestConfig temp(project("ducklake:\n  enabled: true\n  data-path: ./d\n" + other), "cache_config_first");
        REQUIRE_THROWS_AS(temp.createConfigManager(), RemovedDuckLakeBlockError);
    }
    SECTION("also next to the new block") {
        REQUIRE_THAT(loadError(std::string(kDuckLakeCache) + "ducklake:\n  enabled: true\n"),
                     ContainsSubstring("ducklake"));
    }
}

TEST_CASE("Unknown keys in the cache block are warned about", "[config_manager][cache_config]") {
    REQUIRE(warningsFor("").find("cache") == std::string::npos);
    REQUIRE_THAT(warningsFor("cache:\n  backnd: ducklake\n"), ContainsSubstring("cache.backnd"));
    REQUIRE_THAT(warningsFor("cache:\n  scheduler:\n    interval: 5s\n"), ContainsSubstring("cache.scheduler.interval"));
    REQUIRE_THAT(warningsFor(std::string(kDuckLakeCache) + "    read_only: true\n"),
                 ContainsSubstring("cache.ducklake.read_only"));

    // The endpoint's block has the same name, so its keys land here by mistake.
    const auto endpoint_key = warningsFor("cache:\n  schedule: 6h\n");
    REQUIRE_THAT(endpoint_key, ContainsSubstring("cache.schedule"));
    REQUIRE_THAT(endpoint_key, ContainsSubstring("endpoint"));
}

TEST_CASE("The project configuration shows the cache block", "[config_manager][cache_config]") {
    SECTION("native") {
        TempTestConfig temp(project("cache:\n  warmup: if-empty\n"), "cache_config_json");
        const auto json = crow::json::load(temp.createConfigManager()->getFlapiConfig().dump());
        REQUIRE(json["cache"]["backend"].s() == "native");
        REQUIRE(json["cache"]["warmup"].s() == "if-empty");
        REQUIRE_FALSE(json["cache"].has("ducklake"));
        REQUIRE_FALSE(json.has("ducklake"));
    }
    SECTION("DuckLake") {
        TempTestConfig temp(project(std::string(kDuckLakeCache) + "    read-only: true\n"
                                    "  scheduler:\n    scan-interval: 10s\n"), "cache_config_json_dl");
        const auto json = crow::json::load(temp.createConfigManager()->getFlapiConfig().dump());
        REQUIRE(json["cache"]["backend"].s() == "ducklake");
        REQUIRE(json["cache"]["scheduler"]["scan-interval"].s() == "10s");
        REQUIRE(json["cache"]["ducklake"]["alias"].s() == "cache");
        REQUIRE(json["cache"]["ducklake"]["read-only"].b());
        // A read-only replica never warms up, whatever is configured.
        REQUIRE(json["cache"]["warmup"].s() == "always");
        REQUIRE(json["cache"]["warmup_effective"].s() == "never");
    }
}
