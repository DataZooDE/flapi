// mcp.path: where the MCP endpoint is served (default /mcp; /mcp/jsonrpc stays an
// alias). A path that would shadow one of flAPI's own routes or a configured
// endpoint, or that a client cannot reach as written, stops loading.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "config_manager.hpp"

using namespace flapi;
using Catch::Matchers::ContainsSubstring;

namespace {

// A project directory with flapi.yaml and, optionally, one REST endpoint.
class Project {
public:
    explicit Project(const std::string& mcp_block, const std::string& endpoint_url_path = "") {
        std::random_device rd;
        dir_ = std::filesystem::temp_directory_path() / ("flapi_mcp_path_" + std::to_string(rd()));
        std::filesystem::create_directories(dir_ / "sqls");
        std::ofstream(dir_ / "flapi.yaml") << "project-name: mcp-path\n"
                                              "project-description: mcp.path tests\n"
                                              "template:\n"
                                              "  path: ./sqls\n"
                                              "connections:\n"
                                              "  default:\n"
                                              "    properties: {}\n"
                                           << mcp_block;
        if (!endpoint_url_path.empty()) {
            std::ofstream(dir_ / "sqls" / "ep.yaml") << "url-path: " << endpoint_url_path
                                                      << "\nmethod: GET\ntemplate-source: ep.sql\n"
                                                         "connection: [default]\n";
            std::ofstream(dir_ / "sqls" / "ep.sql") << "SELECT 1 AS one";
        }
    }
    ~Project() {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }
    std::filesystem::path config() const { return dir_ / "flapi.yaml"; }

private:
    std::filesystem::path dir_;
};

std::string mcpPath(const std::string& path) {
    return "mcp:\n  enabled: true\n  path: '" + path + "'\n";
}

std::string loadedPath(const Project& project) {
    ConfigManager manager(project.config());
    manager.loadConfig();
    return manager.getMCPConfig().path;
}

void requireRefused(const std::string& path, const std::string& expected) {
    Project project(mcpPath(path));
    ConfigManager manager(project.config());
    REQUIRE_THROWS_WITH(manager.loadConfig(), ContainsSubstring(expected));
}

}  // namespace

TEST_CASE("mcp.path defaults to /mcp and takes a plain URL path", "[config][mcp][mcp_path]") {
    REQUIRE(loadedPath(Project("mcp:\n  enabled: true\n")) == "/mcp");
    for (const std::string path : {"/mcp", "/agents/mcp", "/mcp/jsonrpc", "/a.b/c-d_e", "/api/mcp"}) {
        INFO(path);
        REQUIRE(loadedPath(Project(mcpPath(path))) == path);
    }
}

TEST_CASE("mcp.path refuses characters outside a plain URL path", "[config][mcp][mcp_path]") {
    for (const std::string path : {"agents", "/", "/mcp?x=1", "/mcp#frag", "/m cp"}) {
        INFO(path);
        requireRefused(path, "mcp.path must be a URL path such as /mcp: '/' followed by letters, digits, "
                             "'-', '_', '.' or '/', got '" + path + "'");
    }
}

TEST_CASE("mcp.path refuses empty, dot and trailing segments", "[config][mcp][mcp_path]") {
    for (const std::string path : {"/mcp/", "//mcp", "/a//b", "/../mcp", "/a/./b", "/a/..", "/."}) {
        INFO(path);
        requireRefused(path, "mcp.path '" + path + "' must not end with '/' or contain an empty, '.' or '..' "
                             "segment: clients and proxies normalise those differently");
    }
}

TEST_CASE("mcp.path refuses the routes flAPI serves itself", "[config][mcp][mcp_path]") {
    for (const std::string path : {"/health", "/health/live", "/doc", "/doc/assets/x", "/doc.yaml", "/config",
                                   "/api/v1/_config", "/api/v1/_config/endpoints", "/api/v1/doc.yaml",
                                   "/.well-known/oauth-protected-resource", "/mcp/health"}) {
        INFO(path);
        requireRefused(path, "mcp.path '" + path + "' is a route flAPI serves itself (/health, /doc, /doc.yaml, "
                             "/config, /api/v1/_config, /api/v1/doc.yaml, /.well-known, /mcp/health); choose "
                             "another path");
    }
}

TEST_CASE("mcp.path refuses the url-path of a configured endpoint", "[config][mcp][mcp_path]") {
    SECTION("an explicit mcp.path") {
        Project project(mcpPath("/orders"), "/orders");
        ConfigManager manager(project.config());
        REQUIRE_THROWS_WITH(manager.loadConfig(),
                            ContainsSubstring("the MCP endpoint '/orders' is also the url-path of REST endpoint: "
                                              "/orders, which it would hide; set mcp.path or change the "
                                              "endpoint's url-path"));
    }
    SECTION("the default /mcp") {
        Project project("mcp:\n  enabled: true\n", "/mcp");
        ConfigManager manager(project.config());
        REQUIRE_THROWS_WITH(manager.loadConfig(),
                            ContainsSubstring("the MCP endpoint '/mcp' is also the url-path of REST endpoint: /mcp"));
    }
    SECTION("the /mcp/jsonrpc alias") {
        Project project(mcpPath("/agents/mcp"), "/mcp/jsonrpc");
        ConfigManager manager(project.config());
        REQUIRE_THROWS_WITH(manager.loadConfig(),
                            ContainsSubstring("the MCP endpoint '/mcp/jsonrpc' is also the url-path of REST "
                                              "endpoint: /mcp/jsonrpc"));
    }
    SECTION("a different url-path loads") {
        Project project(mcpPath("/agents/mcp"), "/orders");
        REQUIRE(loadedPath(project) == "/agents/mcp");
    }
}
