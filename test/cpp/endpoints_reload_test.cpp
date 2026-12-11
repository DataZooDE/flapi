// Live reload of the endpoint set: ConfigManager::reloadEndpoints() and
// flapi::Embedder::reloadEndpoints().
//
// A host that embeds flAPI (erpl-gateway) installs and removes tool packs in
// the directory flAPI serves and switches the RUNNING server to the new set:
// nothing may change unless the whole new set is valid, two files may not
// claim one tool name, and a request in flight must never see a mix of the old
// and the new set - nor touch an endpoint the swap freed. The last tests run a
// real server and reload it under concurrent MCP traffic; run them under ASan
// (the Debug build) and TSan locally.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "config_manager.hpp"
#include "duckdb.hpp"
#include "embedder.hpp"
#include "http_client.hpp"
#include "test_utils.hpp"

using namespace flapi;
using flapi::test::TempTestConfig;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::EndsWith;

namespace {

std::string toolFile(const std::string& name, const std::string& url_path = "", const std::string& sql = "",
                     const std::string& connection = "test") {
    std::string yaml;
    if (!url_path.empty()) {
        yaml += "url-path: " + url_path + "\nmethod: GET\n";
    }
    yaml += "mcp-tool:\n  name: " + name + "\n  description: Tool " + name + "\n";
    yaml += "template-source: " + (sql.empty() ? name + ".sql" : sql) + "\n";
    yaml += "connection:\n  - " + connection + "\n";
    return yaml;
}

void writeTool(TempTestConfig& config, const std::string& file_stem, const std::string& name,
               const std::string& url_path = "") {
    config.writeEndpoint(file_stem + ".yaml", toolFile(name, url_path, file_stem + ".sql"));
    config.writeSqlTemplate(file_stem + ".sql", "SELECT 1 AS one");
}

std::set<std::string> toolNames(const ConfigManager& cm) {
    std::set<std::string> names;
    const auto endpoints = cm.getEndpoints();
    for (const auto& ep : *endpoints) {
        names.insert(ep.isMCPTool() ? ep.mcp_tool->name : ep.getName());
    }
    return names;
}

bool hasProblem(const EndpointsReloadResult& result, const std::string& file_suffix, const std::string& text) {
    return std::any_of(result.errors.begin(), result.errors.end(), [&](const EndpointLoadProblem& p) {
        return p.file.size() >= file_suffix.size() &&
               p.file.compare(p.file.size() - file_suffix.size(), file_suffix.size(), file_suffix) == 0 &&
               p.message.find(text) != std::string::npos;
    });
}

std::string describe(const EndpointsReloadResult& result) {
    std::string text = result.ok ? "ok" : "refused";
    for (const auto& e : result.errors) {
        text += "\n  error [" + e.file + "] " + e.message;
    }
    return text;
}

}  // namespace

TEST_CASE("a reload adds and removes endpoint files", "[endpoints][reload]") {
    TempTestConfig config("flapi_reload_add");
    writeTool(config, "alpha", "alpha", "/alpha");
    auto cm = config.createConfigManager();
    REQUIRE(toolNames(*cm) == std::set<std::string>{"alpha"});

    writeTool(config, "beta", "beta");
    std::filesystem::remove(std::filesystem::path(config.sqlsPath()) / "alpha.yaml");

    const auto result = cm->reloadEndpoints();
    INFO(describe(result));
    REQUIRE(result.ok);
    CHECK(result.outcome == EndpointsReloadResult::Outcome::Published);
    CHECK(result.errors.empty());
    CHECK(result.added == std::vector<std::string>{"beta"});
    CHECK(result.removed == std::vector<std::string>{"GET /alpha"});
    CHECK(result.endpoint_count == 1);
    CHECK(toolNames(*cm) == std::set<std::string>{"beta"});
    CHECK(!cm->getEndpointForPathAndMethod("/alpha", "GET"));
}

TEST_CASE("a reload with nothing changed keeps every endpoint", "[endpoints][reload]") {
    TempTestConfig config("flapi_reload_same");
    writeTool(config, "alpha", "alpha", "/alpha");
    writeTool(config, "beta", "beta");
    auto cm = config.createConfigManager();

    const auto result = cm->reloadEndpoints();
    INFO(describe(result));
    REQUIRE(result.ok);
    CHECK(result.added.empty());
    CHECK(result.removed.empty());
    CHECK(result.endpoint_count == 2);
    CHECK(toolNames(*cm) == std::set<std::string>{"alpha", "beta"});
}

TEST_CASE("an invalid endpoint set changes nothing and names every problem", "[endpoints][reload]") {
    TempTestConfig config("flapi_reload_invalid");
    writeTool(config, "alpha", "alpha", "/alpha");
    auto cm = config.createConfigManager();
    const auto before = cm->endpointsSnapshot();

    // A good new file next to three broken ones: it must not be published either.
    writeTool(config, "good", "good");
    config.writeEndpoint("broken.yaml", "mcp-tool:\n  name: [unclosed\n");
    config.writeEndpoint("no_template.yaml", toolFile("no_template", "", "does_not_exist.sql"));
    config.writeEndpoint("bad_connection.yaml", toolFile("bad_connection", "", "alpha.sql", "no_such_connection"));

    const auto result = cm->reloadEndpoints();
    INFO(describe(result));
    REQUIRE_FALSE(result.ok);
    CHECK(result.outcome == EndpointsReloadResult::Outcome::Invalid);
    CHECK(hasProblem(result, "broken.yaml", ""));
    CHECK(hasProblem(result, "no_template.yaml", "does_not_exist.sql"));
    CHECK(hasProblem(result, "bad_connection.yaml", "no_such_connection"));
    CHECK(result.errors.size() == 3);
    CHECK(result.added.empty());
    CHECK(result.removed.empty());
    CHECK(result.endpoint_count == 1);

    // Not a new table that happens to be equal: the very same one.
    CHECK(cm->endpointsSnapshot() == before);
    CHECK(toolNames(*cm) == std::set<std::string>{"alpha"});
}

TEST_CASE("a reload refuses two files with one MCP tool name", "[endpoints][reload]") {
    TempTestConfig config("flapi_reload_dup_tool");
    writeTool(config, "alpha", "alpha");
    auto cm = config.createConfigManager();
    const auto before = cm->endpointsSnapshot();

    config.writeEndpoint("pack_a.yaml", toolFile("shared_name", "", "alpha.sql"));
    config.writeEndpoint("pack_b.yaml", toolFile("shared_name", "", "alpha.sql"));

    const auto result = cm->reloadEndpoints();
    INFO(describe(result));
    REQUIRE_FALSE(result.ok);
    REQUIRE(result.errors.size() == 1);
    CHECK_THAT(result.errors[0].message, ContainsSubstring("Duplicate MCP tool name 'shared_name'"));
    CHECK_THAT(result.errors[0].message, ContainsSubstring("pack_a.yaml"));
    CHECK_THAT(result.errors[0].message, ContainsSubstring("pack_b.yaml"));
    CHECK_THAT(result.errors[0].file, EndsWith("pack_b.yaml"));
    CHECK(result.errors[0].relative_file == "pack_b.yaml");
    CHECK(cm->endpointsSnapshot() == before);
}

TEST_CASE("a refused file is named relative to template.path", "[endpoints][reload]") {
    // Review F8: packs in subdirectories often share file names; the bare
    // file name "tools.yaml" does not say which pack is wrong.
    TempTestConfig config("flapi_reload_relative");
    writeTool(config, "alpha", "alpha");
    auto cm = config.createConfigManager();

    const auto sqls = std::filesystem::path(config.sqlsPath());
    std::filesystem::create_directories(sqls / "pack_a");
    std::filesystem::create_directories(sqls / "pack_b");
    for (const auto* pack : {"pack_a", "pack_b"}) {
        config.writeSqlTemplate(std::string(pack) + "/shared.sql", "SELECT 1 AS one");
        config.writeEndpoint(std::string(pack) + "/tools.yaml", toolFile("shared_name", "", "shared.sql"));
    }

    const auto result = cm->reloadEndpoints();
    INFO(describe(result));
    REQUIRE(result.outcome == EndpointsReloadResult::Outcome::Invalid);
    REQUIRE(result.errors.size() == 1);
    CHECK(result.errors[0].relative_file == "pack_b/tools.yaml");
    CHECK_THAT(result.errors[0].file, EndsWith("pack_b/tools.yaml"));
}

TEST_CASE("a reload refuses two files with one REST route", "[endpoints][reload]") {
    TempTestConfig config("flapi_reload_dup_route");
    writeTool(config, "alpha", "alpha");
    auto cm = config.createConfigManager();
    const auto before = cm->endpointsSnapshot();

    writeTool(config, "one", "one", "/orders/:id");
    writeTool(config, "two", "two", "/orders/:order_id");

    const auto result = cm->reloadEndpoints();
    INFO(describe(result));
    REQUIRE_FALSE(result.ok);
    REQUIRE(result.errors.size() == 1);
    CHECK_THAT(result.errors[0].message, ContainsSubstring("Duplicate endpoint GET"));
    CHECK_THAT(result.errors[0].file, EndsWith("two.yaml"));
    CHECK(cm->endpointsSnapshot() == before);
}

TEST_CASE("a reload refuses a set the host's admission check rejects", "[endpoints][reload]") {
    TempTestConfig config("flapi_reload_check");
    writeTool(config, "alpha", "alpha");
    auto cm = config.createConfigManager();
    const auto before = cm->endpointsSnapshot();

    writeTool(config, "rest", "rest", "/rest");
    const auto result = cm->reloadEndpoints([](const EndpointConfig& ep) {
        return ep.isRESTEndpoint() ? std::string("REST is not served here") : std::string();
    });
    INFO(describe(result));
    REQUIRE_FALSE(result.ok);
    REQUIRE(result.errors.size() == 1);
    CHECK_THAT(result.errors[0].file, EndsWith("rest.yaml"));
    CHECK(result.errors[0].message == "REST is not served here");
    CHECK(cm->endpointsSnapshot() == before);
}

TEST_CASE("a write that lands during a reload is not lost", "[endpoints][reload]") {
    // The admission check runs while the reload builds its new table aside;
    // a config-service write landing in that window (here: from another
    // thread, inside the check) must not be overwritten by the stale table.
    TempTestConfig config("flapi_reload_race");
    writeTool(config, "alpha", "alpha");
    auto cm = config.createConfigManager();
    writeTool(config, "beta", "beta");

    bool wrote = false;
    const auto result = cm->reloadEndpoints([&](const EndpointConfig&) {
        if (!wrote) {
            wrote = true;
            std::thread([&] {
                EndpointConfig created;
                created.urlPath = "/created-at-runtime";
                created.method = "GET";
                created.templateSource = "alpha.sql";
                cm->addEndpoint(created);
            }).join();
        }
        return std::string();
    });
    INFO(describe(result));
    REQUIRE(wrote);
    REQUIRE_FALSE(result.ok);
    CHECK(result.outcome == EndpointsReloadResult::Outcome::Conflict);
    REQUIRE(result.errors.size() == 1);
    CHECK_THAT(result.errors[0].message, ContainsSubstring("changed while"));
    // Review F4: the retry the message suggests reverts that write; say so.
    CHECK_THAT(result.errors[0].message, ContainsSubstring("a retry replaces that change"));
    CHECK(result.errors[0].relative_file.empty());
    // The write survived, and the reload published nothing.
    CHECK(cm->getEndpointForPathAndMethod("/created-at-runtime", "GET"));
    CHECK(toolNames(*cm).count("beta") == 0);

    // Retried with nothing racing it, the reload goes through - and reverts
    // the in-memory write, as the message said.
    const auto retried = cm->reloadEndpoints();
    INFO(describe(retried));
    CHECK(retried.ok);
    CHECK(toolNames(*cm).count("beta") == 1);
    CHECK_FALSE(cm->getEndpointForPathAndMethod("/created-at-runtime", "GET"));
}

TEST_CASE("a reload refuses an endpoint on the MCP path", "[endpoints][reload]") {
    TempTestConfig config("flapi_reload_mcp_path");
    writeTool(config, "alpha", "alpha");
    auto cm = config.createConfigManager();
    const auto before = cm->endpointsSnapshot();

    writeTool(config, "hides_mcp", "hides_mcp", "/mcp");
    const auto result = cm->reloadEndpoints();
    INFO(describe(result));
    REQUIRE_FALSE(result.ok);
    CHECK(hasProblem(result, "hides_mcp.yaml", "/mcp"));
    CHECK(cm->endpointsSnapshot() == before);
}

TEST_CASE("a reload of a missing template directory changes nothing", "[endpoints][reload]") {
    TempTestConfig config("flapi_reload_no_dir");
    writeTool(config, "alpha", "alpha");
    auto cm = config.createConfigManager();
    const auto before = cm->endpointsSnapshot();

    std::filesystem::remove_all(config.sqlsPath());
    const auto result = cm->reloadEndpoints();
    INFO(describe(result));
    REQUIRE_FALSE(result.ok);
    CHECK(result.outcome == EndpointsReloadResult::Outcome::Invalid);
    REQUIRE(result.errors.size() == 1);
    CHECK_THAT(result.errors[0].message, ContainsSubstring("does not exist"));
    CHECK(cm->endpointsSnapshot() == before);
}

// A reload on another thread: the pinned thread's own writes move its pin.
bool reloadElsewhere(ConfigManager& cm) {
    bool ok = false;
    std::thread([&] { ok = cm.reloadEndpoints().ok; }).join();
    return ok;
}

TEST_CASE("an endpoint table pin keeps one thread's view across a reload", "[endpoints][reload][pin]") {
    TempTestConfig config("flapi_reload_pin");
    writeTool(config, "alpha", "alpha");
    auto cm = config.createConfigManager();

    SECTION("lookups under the pin answer from the pinned table") {
        ConfigManager::EndpointTablePin pin(*cm);
        const EndpointConfig* alpha = nullptr;
        {
            const auto endpoints = cm->getEndpoints();
            alpha = &endpoints->front();
        }
        writeTool(config, "beta", "beta");
        std::filesystem::remove(std::filesystem::path(config.sqlsPath()) / "alpha.yaml");
        REQUIRE(reloadElsewhere(*cm));

        // This thread still sees the table it pinned, and the pointer into it lives.
        CHECK(toolNames(*cm) == std::set<std::string>{"alpha"});
        CHECK(alpha->getName() == "alpha");

        // Another thread sees the new one.
        std::set<std::string> elsewhere;
        std::thread([&] { elsewhere = toolNames(*cm); }).join();
        CHECK(elsewhere == std::set<std::string>{"beta"});
    }

    SECTION("the pin ends with its scope") {
        {
            ConfigManager::EndpointTablePin pin(*cm);
            writeTool(config, "beta", "beta");
            REQUIRE(reloadElsewhere(*cm));
            CHECK(toolNames(*cm) == std::set<std::string>{"alpha"});
        }
        CHECK(toolNames(*cm) == std::set<std::string>{"alpha", "beta"});
    }

    SECTION("a thread reads its own reload under a pin") {
        ConfigManager::EndpointTablePin pin(*cm);
        writeTool(config, "beta", "beta");
        REQUIRE(cm->reloadEndpoints().ok);
        CHECK(toolNames(*cm) == std::set<std::string>{"alpha", "beta"});
    }

    SECTION("a thread reads its own writes under a pin") {
        ConfigManager::EndpointTablePin pin(*cm);
        EndpointConfig added;
        added.urlPath = "/added";
        added.method = "GET";
        added.templateSource = "alpha.sql";
        cm->addEndpoint(added);
        CHECK(cm->getEndpointForPathAndMethod("/added", "GET"));
    }

    SECTION("a writer's duplicate check sees the live table, not its pin") {
        // Crew R2-1: a config tool running inside a pinned MCP message must not
        // create a tool a reload just published - the duplicate would then
        // block every later reload.
        ConfigManager::EndpointTablePin pin(*cm);
        writeTool(config, "beta", "beta");
        REQUIRE(reloadElsewhere(*cm));
        EndpointConfig again;
        again.mcp_tool = EndpointConfig::MCPToolInfo{};
        again.mcp_tool->name = "beta";
        again.templateSource = "beta.sql";
        again.config_file_path = (std::filesystem::path(config.sqlsPath()) / "created.yaml").string();
        CHECK_THAT(cm->DuplicateEndpointProblem(again), ContainsSubstring("Duplicate MCP tool name 'beta'"));
    }

    SECTION("a write survives the end of an inner pin on the same ConfigManager") {
        // Crew R2-5: the inner pin's end must not take the outer scope back to
        // the table from before this thread's own write.
        ConfigManager::EndpointTablePin outer(*cm);
        {
            ConfigManager::EndpointTablePin inner(*cm);
            EndpointConfig added;
            added.urlPath = "/added-inside";
            added.method = "GET";
            added.templateSource = "alpha.sql";
            cm->addEndpoint(added);
        }
        CHECK(cm->getEndpointForPathAndMethod("/added-inside", "GET"));
    }

    SECTION("a pin on one ConfigManager leaves another alone") {
        TempTestConfig other_config("flapi_reload_pin_other");
        writeTool(other_config, "gamma", "gamma");
        auto other = other_config.createConfigManager();
        ConfigManager::EndpointTablePin pin(*cm);
        writeTool(other_config, "delta", "delta");
        REQUIRE(other->reloadEndpoints().ok);
        CHECK(toolNames(*other) == std::set<std::string>{"delta", "gamma"});
    }
}

TEST_CASE("a pointer taken under a pin outlives this thread's own writes", "[endpoints][reload][pin]") {
    // Review F1: a write on the pinned thread moves the pin to the new table
    // (read your own writes). The table the pin held before must not be freed
    // then: a `const EndpointConfig*` taken from it (McpCall::endpoint, say)
    // is promised to live until the pin ends. Run under ASan (Debug build).
    TempTestConfig config("flapi_reload_pin_retain");
    writeTool(config, "alpha", "alpha");
    auto cm = config.createConfigManager();
    EndpointConfig added;
    added.urlPath = "/added";
    added.method = "GET";
    added.templateSource = "alpha.sql";

    // Only the pin owns the table the pointer points into: the shared_ptr
    // getEndpoints() returned is gone at the end of the statement.
    const auto alphaUnderPin = [&] { return &cm->getEndpoints()->front(); };

    SECTION("a write under the pin") {
        ConfigManager::EndpointTablePin pin(*cm);
        const EndpointConfig* alpha = alphaUnderPin();
        cm->addEndpoint(added);
        REQUIRE(cm->getEndpointForPathAndMethod("/added", "GET"));
        CHECK(alpha->mcp_tool->name == "alpha");
    }

    SECTION("a reload under the pin") {
        ConfigManager::EndpointTablePin pin(*cm);
        const EndpointConfig* alpha = alphaUnderPin();
        writeTool(config, "beta", "beta");
        REQUIRE(cm->reloadEndpoints().ok);
        CHECK(alpha->mcp_tool->name == "alpha");
    }

    SECTION("two writes under the pin") {
        ConfigManager::EndpointTablePin pin(*cm);
        const EndpointConfig* alpha = alphaUnderPin();
        cm->addEndpoint(added);
        // A raw pointer that only the pin keeps alive (an EndpointRef would
        // hold its own snapshot).
        const EndpointConfig* in_second = nullptr;
        {
            const auto endpoints = cm->getEndpoints();
            for (const auto& ep : *endpoints) {
                if (ep.urlPath == "/added") {
                    in_second = &ep;
                }
            }
        }
        REQUIRE(in_second);
        writeTool(config, "beta", "beta");
        REQUIRE(cm->reloadEndpoints().ok);
        CHECK(alpha->mcp_tool->name == "alpha");
        CHECK(in_second->urlPath == "/added");
    }

    SECTION("a write under an inner pin, read after the inner pin ended") {
        ConfigManager::EndpointTablePin outer(*cm);
        const EndpointConfig* alpha = alphaUnderPin();
        {
            ConfigManager::EndpointTablePin inner(*cm);
            cm->addEndpoint(added);
        }
        REQUIRE(cm->getEndpointForPathAndMethod("/added", "GET"));
        CHECK(alpha->mcp_tool->name == "alpha");
    }

    SECTION("a pointer taken under an inner pin lives on in the outer pin") {
        ConfigManager::EndpointTablePin outer(*cm);
        const EndpointConfig* alpha = nullptr;
        {
            ConfigManager::EndpointTablePin inner(*cm);
            alpha = alphaUnderPin();
            cm->addEndpoint(added);
        }
        cm->removeEndpoint(*cm->getEndpointForPathAndMethod("/added", "GET"));
        CHECK(alpha->mcp_tool->name == "alpha");
    }

    SECTION("the retained tables go when the outermost pin ends") {
        std::weak_ptr<const std::vector<EndpointConfig>> first;
        {
            ConfigManager::EndpointTablePin pin(*cm);
            first = cm->endpointsSnapshot();
            cm->addEndpoint(added);
            CHECK_FALSE(first.expired());
        }
        CHECK(first.expired());
    }
}

TEST_CASE("a whole-set reload may parse beside single-file reloads and validations", "[endpoints][reload][concurrency]") {
    // Review F2: every parse used to go through the one ExtendedYamlParser
    // the ConfigManager owns, whose {{env.X}} substitution clears and fills a
    // map. A whole-set reload on a host thread and a config-service reload or
    // validation of one file then wrote that map at once. Run under TSan.
    ::setenv("FLAPI_RELOAD_PARSE_DESC", "described by the environment", 1);
    TempTestConfig config(R"(
project-name: reload-parse-race
template:
  path: ./sqls
  environment-whitelist:
    - "FLAPI_RELOAD_PARSE_.*"
connections:
  test:
    properties:
      path: ./data.parquet
)",
                          "flapi_reload_parse_race");
    const auto envTool = [&](const std::string& name) {
        config.writeEndpoint(name + ".yaml", "mcp-tool:\n  name: " + name +
                                                 "\n  description: \"{{env.FLAPI_RELOAD_PARSE_DESC}}\"\n"
                                                 "template-source: " + name + ".sql\nconnection:\n  - test\n");
        config.writeSqlTemplate(name + ".sql", "SELECT 1 AS one");
    };
    for (const auto* name : {"env_a", "env_b", "env_c", "env_d"}) {
        envTool(name);
    }
    auto cm = config.createConfigManager();
    const auto single = std::filesystem::path(config.sqlsPath()) / "env_a.yaml";

    std::atomic<bool> done{false};
    std::atomic<int> bad{0};
    std::atomic<int> single_runs{0};
    std::thread single_file([&] {
        while (!done.load()) {
            const auto validation = cm->validateEndpointConfigFile(single);
            const auto reloaded = cm->reloadEndpointFile(single);
            if (!validation.valid || !reloaded.ok) {
                bad.fetch_add(1);
            }
            single_runs.fetch_add(1);
        }
    });
    int published = 0;
    for (int i = 0; i < 60; ++i) {
        const auto result = cm->reloadEndpoints();
        // A single-file reload landing meanwhile refuses the swap (Conflict);
        // anything else is a parse that went wrong.
        if (result.ok) {
            ++published;
        } else if (result.outcome != EndpointsReloadResult::Outcome::Conflict) {
            bad.fetch_add(1);
        }
    }
    done.store(true);
    single_file.join();
    CHECK(bad.load() == 0);
    CHECK(single_runs.load() > 0);
    CHECK(published + single_runs.load() > 0);
    const auto endpoints = cm->getEndpoints();
    for (const auto& ep : *endpoints) {
        CHECK(ep.mcp_tool->description == "described by the environment");
    }
    ::unsetenv("FLAPI_RELOAD_PARSE_DESC");
}

TEST_CASE("concurrent lookups survive a stream of reloads", "[endpoints][reload][concurrency]") {
    TempTestConfig config("flapi_reload_stress");
    writeTool(config, "stable", "stable");
    auto cm = config.createConfigManager();

    std::atomic<bool> done{false};
    std::atomic<int> lookups{0};
    std::atomic<int> missing{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&] {
            while (!done.load()) {
                ConfigManager::EndpointTablePin pin(*cm);
                const EndpointConfig* stable = nullptr;
                const auto endpoints = cm->getEndpoints();
                for (const auto& ep : *endpoints) {
                    if (ep.getName() == "stable") {
                        stable = &ep;
                    }
                }
                std::this_thread::yield();
                if (stable == nullptr || stable->getName() != "stable" || stable->config_file_path.empty()) {
                    missing.fetch_add(1);
                }
                lookups.fetch_add(1);
            }
        });
    }
    const auto extra = std::filesystem::path(config.sqlsPath()) / "extra.yaml";
    for (int i = 0; i < 40; ++i) {
        if (i % 2 == 0) {
            writeTool(config, "extra", "extra");
        } else {
            std::filesystem::remove(extra);
        }
        const auto result = cm->reloadEndpoints();
        INFO(describe(result));
        CHECK(result.ok);   // not REQUIRE: the readers must be joined first
        if (!result.ok) {
            break;
        }
    }
    done.store(true);
    for (auto& t : readers) {
        t.join();
    }
    CHECK(lookups.load() > 0);
    CHECK(missing.load() == 0);
}

// ---------------------------------------------------------------------------
// flapi::Embedder::reloadEndpoints() on a real server, over real HTTP.

namespace {

int freePort() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    const int port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

const char* kEmbedConfig = R"(
project-name: embed-reload-test
template:
  path: ./sqls
connections:
  host:
    properties: {}
duckdb:
  default-extensions: []
mcp:
  enabled: true
)";

std::string embedTool(const std::string& name, const std::string& url_path = "") {
    return toolFile(name, url_path, "rows.sql", "host");
}

struct ServedEmbedder {
    duckdb::DuckDB db{nullptr};
    std::unique_ptr<Embedder> embedder;
    std::thread server;
    std::string base;

    ServedEmbedder(const std::string& config_file, Embedder::Options options) {
        options.config_file = config_file;
        options.port = freePort();
        options.host = "127.0.0.1";
        options.persist_mcp_tasks = false;
        options.load_cloud_credentials = false;
        base = "http://127.0.0.1:" + std::to_string(options.port);
        embedder = std::make_unique<Embedder>(db, options);
        server = std::thread([this] { embedder->serve(); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (std::chrono::steady_clock::now() < deadline) {
            // /mcp/health is a service route, off with service_routes = false.
            if (auto r = HTTPClient::post_json(base + "/mcp/jsonrpc", R"({"jsonrpc":"2.0","id":0,"method":"ping"})");
                r && r->status_code == 200) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        FAIL("the embedded server did not come up");
    }

    ~ServedEmbedder() {
        embedder->stop();
        server.join();
        embedder.reset();
    }

    crow::json::rvalue rpc(const std::string& method, const std::string& params_json) const {
        const auto r = HTTPClient::post_json(
            base + "/mcp/jsonrpc", R"({"jsonrpc":"2.0","id":1,"method":")" + method + R"(","params":)" + params_json + "}");
        REQUIRE(r);
        REQUIRE(r->status_code == 200);
        auto body = crow::json::load(r->body);
        REQUIRE(body);
        return body;
    }

    std::set<std::string> tools() const {
        std::set<std::string> names;
        const auto body = rpc("tools/list", "{}");
        for (const auto& tool : body["result"]["tools"]) {
            const std::string name = tool["name"].s();
            if (name.rfind("flapi_", 0) != 0) {   // the config-service tools, when enabled
                names.insert(name);
            }
        }
        return names;
    }
};

struct EmbedFixture {
    TempTestConfig config{kEmbedConfig, "flapi_embed_reload"};
    EmbedFixture() {
        config.writeSqlTemplate("rows.sql", "SELECT 42 AS answer");
        config.writeEndpoint("stable.yaml", embedTool("stable"));
    }
    std::filesystem::path sqls() const { return config.sqlsPath(); }
};

}  // namespace

TEST_CASE("Embedder::reloadEndpoints switches the served MCP tools", "[embedder][reload]") {
    EmbedFixture fx;
    ServedEmbedder served(fx.config.configPath(), {});
    REQUIRE(served.tools() == std::set<std::string>{"stable"});

    SECTION("a tool added to the directory is listed and callable after the reload") {
        fx.config.writeEndpoint("added.yaml", embedTool("added"));
        CHECK(served.tools() == std::set<std::string>{"stable"});   // not before

        const auto result = served.embedder->reloadEndpoints();
        INFO(describe(result));
        REQUIRE(result.ok);
        CHECK(result.added == std::vector<std::string>{"added"});
        CHECK(served.tools() == std::set<std::string>{"added", "stable"});
        const auto call = served.rpc("tools/call", R"({"name":"added","arguments":{}})");
        CHECK_FALSE(call.has("error"));
        CHECK_FALSE((call["result"].has("isError") && call["result"]["isError"].b()));
    }

    SECTION("a removed tool is gone after the reload") {
        fx.config.writeEndpoint("added.yaml", embedTool("added"));
        REQUIRE(served.embedder->reloadEndpoints().ok);
        std::filesystem::remove(fx.sqls() / "added.yaml");

        const auto result = served.embedder->reloadEndpoints();
        INFO(describe(result));
        REQUIRE(result.ok);
        CHECK(result.removed == std::vector<std::string>{"added"});
        CHECK(served.tools() == std::set<std::string>{"stable"});
        const auto call = served.rpc("tools/call", R"({"name":"added","arguments":{}})");
        CHECK((call.has("error") || (call["result"].has("isError") && call["result"]["isError"].b())));
    }

    SECTION("an invalid set leaves the served tools as they were") {
        fx.config.writeEndpoint("added.yaml", embedTool("added"));
        fx.config.writeEndpoint("dup.yaml", embedTool("stable"));
        const auto result = served.embedder->reloadEndpoints();
        INFO(describe(result));
        REQUIRE_FALSE(result.ok);
        CHECK(hasProblem(result, "stable.yaml", "Duplicate MCP tool name 'stable'"));
        CHECK(served.tools() == std::set<std::string>{"stable"});
    }
}

TEST_CASE("Embedder::reloadEndpoints applies mcp_only to the new set", "[embedder][reload]") {
    EmbedFixture fx;
    Embedder::Options options;
    options.mcp_only = true;
    options.service_routes = false;
    ServedEmbedder served(fx.config.configPath(), options);

    fx.config.writeEndpoint("rest.yaml", embedTool("rest_tool", "/rest"));
    const auto result = served.embedder->reloadEndpoints();
    INFO(describe(result));
    REQUIRE_FALSE(result.ok);
    CHECK(hasProblem(result, "rest.yaml", "MCP only"));
    CHECK(served.tools() == std::set<std::string>{"stable"});
    CHECK(HTTPClient::get(served.base + "/rest")->status_code == 404);
}

TEST_CASE("MCP calls running across reloads see one set and a live endpoint", "[embedder][reload][concurrency]") {
    EmbedFixture fx;
    // The authorizer holds McpCall::endpoint across a reload: if the endpoint
    // were not pinned for the call, the reload would free it under the host.
    std::atomic<int> asked{0};
    std::atomic<int> bad_endpoint{0};
    Embedder::Options options;
    options.authorize_mcp_call = [&](const McpCall& call) -> std::optional<McpCallRefusal> {
        asked.fetch_add(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (call.method == "tools/call" && call.name == "stable" &&
            (call.endpoint == nullptr || call.endpoint->getName() != "stable" ||
             call.endpoint->config_file_path.find("stable.yaml") == std::string::npos)) {
            bad_endpoint.fetch_add(1);
        }
        return std::nullopt;
    };
    ServedEmbedder served(fx.config.configPath(), options);

    std::atomic<bool> done{false};
    std::atomic<int> calls{0};
    std::mutex failures_mutex;
    std::vector<std::string> failures;
    std::vector<std::thread> clients;
    for (int t = 0; t < 4; ++t) {
        clients.emplace_back([&, t] {
            while (!done.load()) {
                if (t == 0) {
                    // tools/list sees the old set or the new one, never a mix.
                    const auto r = HTTPClient::post_json(served.base + "/mcp/jsonrpc",
                                                         R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
                    auto body = r ? crow::json::load(r->body) : crow::json::rvalue();
                    if (!r || r->status_code != 200 || !body || !body.has("result")) {
                        std::lock_guard<std::mutex> lock(failures_mutex);
                        failures.push_back("tools/list: " + (r ? r->body : std::string("no response")));
                        continue;
                    }
                    std::set<std::string> names;
                    for (const auto& tool : body["result"]["tools"]) {
                        names.insert(std::string(tool["name"].s()));
                    }
                    names.erase(names.lower_bound("flapi_"), names.lower_bound("flapi`"));
                    const bool old_set = names == std::set<std::string>{"stable"};
                    const bool new_set = names == std::set<std::string>{"extra_a", "extra_b", "stable"};
                    if (!old_set && !new_set) {
                        std::lock_guard<std::mutex> lock(failures_mutex);
                        failures.push_back("tools/list mixed: " + r->body);
                    }
                } else {
                    const auto r = HTTPClient::post_json(
                        served.base + "/mcp/jsonrpc",
                        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"stable","arguments":{}}})");
                    auto body = r ? crow::json::load(r->body) : crow::json::rvalue();
                    const bool ok = r && r->status_code == 200 && body && body.has("result") &&
                                    !(body["result"].has("isError") && body["result"]["isError"].b());
                    if (!ok) {
                        std::lock_guard<std::mutex> lock(failures_mutex);
                        failures.push_back("tools/call stable: " + (r ? r->body : std::string("no response")));
                    }
                }
                calls.fetch_add(1);
            }
        });
    }

    // The two extra tools come and go together, in one reload each.
    for (int i = 0; i < 30; ++i) {
        if (i % 2 == 0) {
            fx.config.writeEndpoint("extra_a.yaml", embedTool("extra_a"));
            fx.config.writeEndpoint("extra_b.yaml", embedTool("extra_b"));
        } else {
            std::filesystem::remove(fx.sqls() / "extra_a.yaml");
            std::filesystem::remove(fx.sqls() / "extra_b.yaml");
        }
        const auto result = served.embedder->reloadEndpoints();
        INFO(describe(result));
        CHECK(result.ok);   // not REQUIRE: the clients must be joined first
        if (!result.ok) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    done.store(true);
    for (auto& c : clients) {
        c.join();
    }
    INFO((failures.empty() ? std::string() : failures.front()));
    CHECK(failures.empty());
    CHECK(calls.load() > 0);
    CHECK(asked.load() > 0);
    CHECK(bad_endpoint.load() == 0);
}

TEST_CASE("an authorizer that reloads keeps its endpoint and the call runs on the set it authorized",
          "[embedder][reload][pin]") {
    // Review F1: a host may reload from inside authorize_mcp_call (a pack
    // installed on first use, say). McpCall::endpoint must stay valid after
    // that reload, and the call it authorized must run on the endpoint it
    // was shown - not on whatever the reload put under that name.
    EmbedFixture fx;
    fx.config.writeSqlTemplate("rows_v2.sql", "SELECT 7 AS answer");
    std::atomic<Embedder*> embedder{nullptr};
    std::atomic<bool> reloaded{false};
    std::string base;
    bool reload_ok = false;
    std::string template_after_reload;
    Embedder::Options options;
    options.authorize_mcp_call = [&](const McpCall& call) -> std::optional<McpCallRefusal> {
        if (call.method == "tools/call" && !reloaded.exchange(true)) {
            // The same tool name now runs another template.
            fx.config.writeEndpoint("stable.yaml", toolFile("stable", "", "rows_v2.sql", "host"));
            reload_ok = embedder.load()->reloadEndpoints().ok;
            // A list on another server thread rebuilds the tool list from the
            // new table: the old one loses its last owner but this call's pin.
            HTTPClient::post_json(base + "/mcp/jsonrpc", R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})");
            template_after_reload = call.endpoint ? call.endpoint->templateSource : std::string("(null)");
        }
        return std::nullopt;
    };
    ServedEmbedder served(fx.config.configPath(), options);
    base = served.base;
    embedder.store(served.embedder.get());

    // The rows as text, quotes and escapes dropped: "answer:42".
    const auto answerOf = [](const crow::json::rvalue& body) {
        std::string text = crow::json::wvalue(body).dump();
        text.erase(std::remove_if(text.begin(), text.end(), [](char c) { return c == '"' || c == '\\'; }),
                   text.end());
        return text;
    };
    const auto first = answerOf(served.rpc("tools/call", R"({"name":"stable","arguments":{}})"));
    REQUIRE(reloaded.load());
    CHECK(reload_ok);
    CHECK_THAT(template_after_reload, EndsWith("rows.sql"));
    INFO(first);
    CHECK_THAT(first, ContainsSubstring("answer:42"));

    // The next call runs on the reloaded set.
    const auto second = answerOf(served.rpc("tools/call", R"({"name":"stable","arguments":{}})"));
    INFO(second);
    CHECK_THAT(second, ContainsSubstring("answer:7"));
}

TEST_CASE("tools/list never goes back to the old set once a reload returned", "[embedder][reload][concurrency]") {
    // A tools/list pinned to the old table must not rebuild the shared tool
    // list from it after the swap: a list that starts after reloadEndpoints()
    // returned, with no reload running, shows exactly the new set.
    EmbedFixture fx;
    ServedEmbedder served(fx.config.configPath(), {});

    // Bumped (to odd) before and (to even) after each reload: an even value
    // read before and after a call means no reload overlapped it, and
    // generation / 2 reloads had returned.
    std::atomic<int> generation{0};
    std::atomic<bool> done{false};
    std::atomic<int> strict_checks{0};
    std::mutex failures_mutex;
    std::vector<std::string> failures;
    std::vector<std::thread> clients;
    for (int t = 0; t < 6; ++t) {
        clients.emplace_back([&] {
            while (!done.load()) {
                const int before = generation.load();
                const auto r = HTTPClient::post_json(served.base + "/mcp/jsonrpc",
                                                     R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
                const int after = generation.load();
                auto body = r ? crow::json::load(r->body) : crow::json::rvalue();
                if (!r || r->status_code != 200 || !body || !body.has("result")) {
                    std::lock_guard<std::mutex> lock(failures_mutex);
                    failures.push_back("tools/list: " + (r ? r->body : std::string("no response")));
                    continue;
                }
                if (before != after || before % 2 != 0) {
                    continue;   // a reload overlapped this call: either set is right
                }
                std::set<std::string> names;
                for (const auto& tool : body["result"]["tools"]) {
                    names.insert(std::string(tool["name"].s()));
                }
                // Reload k (1-based) adds the extra tool when k is odd.
                const int reloads = before / 2;
                const bool extra_expected = reloads % 2 == 1;
                strict_checks.fetch_add(1);
                if ((names.count("extra") == 1) != extra_expected) {
                    std::lock_guard<std::mutex> lock(failures_mutex);
                    failures.push_back("after " + std::to_string(reloads) + " reload(s) tools/list showed " +
                                       (extra_expected ? "the old set" : "the new set") + ": " + r->body);
                }
            }
        });
    }

    for (int i = 0; i < 100; ++i) {
        if (i % 2 == 0) {
            fx.config.writeEndpoint("extra.yaml", embedTool("extra"));
        } else {
            std::filesystem::remove(fx.sqls() / "extra.yaml");
        }
        generation.fetch_add(1);
        const auto result = served.embedder->reloadEndpoints();
        generation.fetch_add(1);
        CHECK(result.ok);   // not REQUIRE: the clients must be joined first
        if (!result.ok) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    done.store(true);
    for (auto& c : clients) {
        c.join();
    }
    INFO((failures.empty() ? std::string() : failures.front()));
    CHECK(failures.size() == 0);
    CHECK(strict_checks.load() > 0);
}
