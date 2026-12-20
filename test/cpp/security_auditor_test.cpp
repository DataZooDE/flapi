#include <catch2/catch_test_macros.hpp>
#include <algorithm>

#include "config_manager.hpp"
#include "security_auditor.hpp"
#include "test_utils.hpp"

namespace flapi {
namespace test {

namespace {

bool hasWarning(const std::vector<SecurityWarning>& warnings, const std::string& code) {
    return std::any_of(warnings.begin(), warnings.end(),
                       [&](const SecurityWarning& w) { return w.code == code; });
}

} // namespace

TEST_CASE("SecurityAuditor: clean config produces no warnings", "[security][audit]") {
    std::string config_content = R"(
project-name: clean-project
project-description: Project with no inline users and no MCP tools
http-port: 8080
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
)";

    TempTestConfig temp(config_content, "audit_clean");
    auto config_manager = temp.createConfigManager();

    SecurityAuditor auditor;
    auto warnings = auditor.audit(*config_manager);

    REQUIRE(warnings.empty());
}

TEST_CASE("SecurityAuditor: plaintext password on endpoint is flagged", "[security][audit][password]") {
    std::string config_content = R"(
project-name: plaintext-project
project-description: Endpoint configured with plaintext password
http-port: 8080
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
)";

    TempTestConfig temp(config_content, "audit_plaintext");

    // Write an endpoint that configures Basic auth with a plaintext password
    temp.writeEndpoint("secret.yaml", R"(
url-path: /secret
method: GET
template-source: secret.sql
connection: [test]
auth:
  enabled: true
  type: basic
  users:
    - username: alice
      password: hunter2
      roles: [admin]
)");
    temp.writeSqlTemplate("secret.sql", "SELECT 1 AS ok");

    auto config_manager = temp.createConfigManager();
    SecurityAuditor auditor;
    auto warnings = auditor.audit(*config_manager);

    REQUIRE(hasWarning(warnings, "AUTH_PLAINTEXT_PASSWORD"));
}

TEST_CASE("SecurityAuditor: MD5-hashed password is flagged as deprecated", "[security][audit][password]") {
    std::string config_content = R"(
project-name: md5-project
project-description: Endpoint configured with MD5 password hash
http-port: 8080
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
)";

    TempTestConfig temp(config_content, "audit_md5");

    // MD5("hunter2") = 2ab96390c7dbe3439de74d0c9b0b1767
    temp.writeEndpoint("secret.yaml", R"(
url-path: /secret
method: GET
template-source: secret.sql
connection: [test]
auth:
  enabled: true
  type: basic
  users:
    - username: alice
      password: 2ab96390c7dbe3439de74d0c9b0b1767
      roles: [admin]
)");
    temp.writeSqlTemplate("secret.sql", "SELECT 1 AS ok");

    auto config_manager = temp.createConfigManager();
    SecurityAuditor auditor;
    auto warnings = auditor.audit(*config_manager);

    REQUIRE(hasWarning(warnings, "AUTH_MD5_PASSWORD"));
    REQUIRE_FALSE(hasWarning(warnings, "AUTH_PLAINTEXT_PASSWORD"));
}

TEST_CASE("SecurityAuditor: bcrypt password is reported as unverifiable, not as plaintext", "[security][audit][password]") {
    std::string config_content = R"(
project-name: bcrypt-project
project-description: Endpoint configured with bcrypt password hash
http-port: 8080
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
)";

    TempTestConfig temp(config_content, "audit_bcrypt");

    // bcrypt hash for "hunter2" (cost 4): $2b$04$abcdefghijklmnopqrstuv...
    // Use a plausible-shape bcrypt string; classifier only inspects prefix.
    temp.writeEndpoint("secret.yaml", R"(
url-path: /secret
method: GET
template-source: secret.sql
connection: [test]
auth:
  enabled: true
  type: basic
  users:
    - username: alice
      password: $2b$12$Qz5e9p1m2n3o4p5q6r7s8eABCDEFGHIJKLMNOPQRSTUVWXYZabcd
      roles: [admin]
)");
    temp.writeSqlTemplate("secret.sql", "SELECT 1 AS ok");

    auto config_manager = temp.createConfigManager();
    SecurityAuditor auditor;
    auto warnings = auditor.audit(*config_manager);

    REQUIRE_FALSE(hasWarning(warnings, "AUTH_PLAINTEXT_PASSWORD"));
    REQUIRE_FALSE(hasWarning(warnings, "AUTH_MD5_PASSWORD"));
    // PasswordHasher refuses bcrypt, so this user can never log in: say so.
    REQUIRE(hasWarning(warnings, "AUTH_BCRYPT_UNSUPPORTED"));
}

TEST_CASE("SecurityAuditor: MCP tool without auth is flagged", "[security][audit][mcp]") {
    std::string config_content = R"(
project-name: mcp-unauth-project
project-description: MCP tool exposed without authentication
http-port: 8080
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
mcp:
  enabled: true
  auth:
    enabled: false
)";

    TempTestConfig temp(config_content, "audit_mcp_noauth");

    temp.writeEndpoint("lookup.yaml", R"(
template-source: lookup.sql
connection: [test]
mcp-tool:
  name: customer_lookup
  description: Look up a customer by id
)");
    temp.writeSqlTemplate("lookup.sql", "SELECT 1 AS id");

    auto config_manager = temp.createConfigManager();
    SecurityAuditor auditor;
    auto warnings = auditor.audit(*config_manager);

    REQUIRE(hasWarning(warnings, "MCP_UNAUTHENTICATED_TOOLS"));
}

TEST_CASE("SecurityAuditor: MCP tool with auth enabled produces no MCP warning",
          "[security][audit][mcp]") {
    std::string config_content = R"(
project-name: mcp-auth-project
project-description: MCP tool with auth enabled
http-port: 8080
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
mcp:
  enabled: true
  auth:
    enabled: true
    type: bearer
    jwt-secret: test-secret
    jwt-issuer: test-issuer
)";

    TempTestConfig temp(config_content, "audit_mcp_auth");

    temp.writeEndpoint("lookup.yaml", R"(
template-source: lookup.sql
connection: [test]
mcp-tool:
  name: customer_lookup
  description: Look up a customer by id
)");
    temp.writeSqlTemplate("lookup.sql", "SELECT 1 AS id");

    auto config_manager = temp.createConfigManager();
    SecurityAuditor auditor;
    auto warnings = auditor.audit(*config_manager);

    REQUIRE_FALSE(hasWarning(warnings, "MCP_UNAUTHENTICATED_TOOLS"));
}

TEST_CASE("SecurityAuditor: MCP disabled overall produces no MCP warning even without auth",
          "[security][audit][mcp]") {
    std::string config_content = R"(
project-name: mcp-off-project
project-description: MCP is disabled at the top level
http-port: 8080
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
mcp:
  enabled: false
  auth:
    enabled: false
)";

    TempTestConfig temp(config_content, "audit_mcp_off");

    auto config_manager = temp.createConfigManager();
    SecurityAuditor auditor;
    auto warnings = auditor.audit(*config_manager);

    REQUIRE_FALSE(hasWarning(warnings, "MCP_UNAUTHENTICATED_TOOLS"));
}

TEST_CASE("SecurityAuditor: warning carries a non-empty stable code and message",
          "[security][audit]") {
    std::string config_content = R"(
project-name: shape-project
project-description: Verifying warning shape
http-port: 8080
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
)";

    TempTestConfig temp(config_content, "audit_shape");
    temp.writeEndpoint("endpoint.yaml", R"(
url-path: /endpoint
method: GET
template-source: endpoint.sql
connection: [test]
auth:
  enabled: true
  type: basic
  users:
    - username: bob
      password: plaintext-password
)");
    temp.writeSqlTemplate("endpoint.sql", "SELECT 1");

    auto config_manager = temp.createConfigManager();
    SecurityAuditor auditor;
    auto warnings = auditor.audit(*config_manager);

    REQUIRE_FALSE(warnings.empty());
    for (const auto& w : warnings) {
        REQUIRE_FALSE(w.code.empty());
        REQUIRE_FALSE(w.message.empty());
    }
}


TEST_CASE("SecurityAuditor: PBKDF2 hashes are not reported as plaintext", "[security][audit][password]") {
    REQUIRE(SecurityAuditor::classifyPassword(
                "$pbkdf2-sha256$600000$c2FsdHNhbHRzYWx0c2FsdA$aGFzaGhhc2hoYXNoaGFzaGhhc2hoYXNoaGFzaGhhc2g")
            .empty());
    // passlib's ab64 form too
    REQUIRE(SecurityAuditor::classifyPassword(
                "$pbkdf2-sha256$1000$....AQID.AARIjNEVWZ3iA$hK0WL5EIFIQeq3GChnG.dHp7OjTY5QJhSA3DQVVfOu4")
            .empty());
    REQUIRE(SecurityAuditor::classifyPassword("hunter2") == "AUTH_PLAINTEXT_PASSWORD");
    REQUIRE(SecurityAuditor::classifyPassword("68675fbd5f8a9f03341659489a70944f") == "AUTH_MD5_PASSWORD");
    // bcrypt is recognised but never verifies: report it, do not bless it
    REQUIRE(SecurityAuditor::classifyPassword("$2b$12$Qz5e9p1m2n3o4p5q6r7s8eABCDEFGHIJKLMNOPQRSTUVWXYZabcd") ==
            "AUTH_BCRYPT_UNSUPPORTED");
}

TEST_CASE("SecurityAuditor: advice names a real way to make a PBKDF2 hash", "[security][audit][password]") {
    TempTestConfig temp(R"(
project-name: advice
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
)", "audit_advice");
    temp.writeEndpoint("e.yaml", R"(
url-path: /e
template-source: e.sql
connection: [test]
auth:
  enabled: true
  type: basic
  users:
    - username: u
      password: plain-text-pw
)");
    temp.writeSqlTemplate("e.sql", "SELECT 1");
    auto cm = temp.createConfigManager();
    auto warnings = SecurityAuditor{}.audit(*cm);
    auto it = std::find_if(warnings.begin(), warnings.end(),
                           [](const SecurityWarning& w) { return w.code == "AUTH_PLAINTEXT_PASSWORD"; });
    REQUIRE(it != warnings.end());
    REQUIRE(it->message.find("pbkdf2_sha256") != std::string::npos);
    REQUIRE(it->message.find("bcrypt") == std::string::npos);
    REQUIRE(it->message.find("flapii auth hash") == std::string::npos);
}

TEST_CASE("SecurityAuditor: wildcard CORS with auth is flagged", "[security][audit][cors]") {
    const std::string base = R"(
project-name: cors-audit
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
)";
    SECTION("explicit * with global auth") {
        TempTestConfig temp(base + R"(
cors:
  allow-origins: ["*"]
auth:
  enabled: true
  type: basic
  users:
    - username: u
      password: $pbkdf2-sha256$1000$....AQID.AARIjNEVWZ3iA$hK0WL5EIFIQeq3GChnG.dHp7OjTY5QJhSA3DQVVfOu4
)", "audit_cors_star");
        auto cm = temp.createConfigManager();
        REQUIRE(hasWarning(SecurityAuditor{}.audit(*cm), "CORS_WILDCARD_WITH_AUTH"));
    }
    SECTION("an allowlist with auth is fine") {
        TempTestConfig temp(base + R"(
cors:
  allow-origins: ["https://app.example.com"]
auth:
  enabled: true
  type: basic
  users:
    - username: u
      password: $pbkdf2-sha256$1000$....AQID.AARIjNEVWZ3iA$hK0WL5EIFIQeq3GChnG.dHp7OjTY5QJhSA3DQVVfOu4
)", "audit_cors_list");
        auto cm = temp.createConfigManager();
        REQUIRE_FALSE(hasWarning(SecurityAuditor{}.audit(*cm), "CORS_WILDCARD_WITH_AUTH"));
    }
    SECTION("wildcard without any auth is not flagged") {
        TempTestConfig temp(base + R"(
cors:
  allow-origins: ["*"]
)", "audit_cors_noauth");
        auto cm = temp.createConfigManager();
        REQUIRE_FALSE(hasWarning(SecurityAuditor{}.audit(*cm), "CORS_WILDCARD_WITH_AUTH"));
    }
}

TEST_CASE("SecurityAuditor: global users are audited once, not per inheriting endpoint", "[security][audit][global]") {
    TempTestConfig temp(R"(
project-name: global-audit
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
auth:
  enabled: true
  type: basic
  users:
    - username: u
      password: plain-text-pw
)", "audit_global_once");
    temp.writeSqlTemplate("e.sql", "SELECT 1");
    temp.writeEndpoint("a.yaml", "url-path: /a\ntemplate-source: e.sql\nconnection: [test]\n");
    temp.writeEndpoint("b.yaml", "url-path: /b\ntemplate-source: e.sql\nconnection: [test]\n");
    auto cm = temp.createConfigManager();
    auto warnings = SecurityAuditor{}.audit(*cm);
    const auto n = std::count_if(warnings.begin(), warnings.end(),
                                 [](const SecurityWarning& w) { return w.code == "AUTH_PLAINTEXT_PASSWORD"; });
    REQUIRE(n == 1);
}

TEST_CASE("SecurityAuditor: mcp.auth enabled with missing or empty allowed-roles warns (#275)",
          "[security][audit][mcp]") {
    TempTestConfig temp(R"(
project-name: mcp-empty-roles
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
mcp:
  enabled: true
  auth:
    enabled: true
    type: bearer
    jwt-secret: strong-secret-123456
    jwt-issuer: test-issuer
)", "audit_mcp_empty_roles");
    temp.writeSqlTemplate("q.sql", "SELECT 1 AS ok");
    temp.writeEndpoint("empty_roles.yaml", R"(
template-source: q.sql
connection: [test]
mcp-tool:
  name: locked_out_empty
  description: Tool with empty allowed-roles
  allowed-roles: []
)");
    temp.writeEndpoint("unset_roles.yaml", R"(
template-source: q.sql
connection: [test]
mcp-tool:
  name: locked_out_unset
  description: Tool with unset allowed-roles
)");
    temp.writeEndpoint("ok_roles.yaml", R"(
template-source: q.sql
connection: [test]
mcp-tool:
  name: usable_tool
  description: Tool with allowed-roles
  allowed-roles: [analyst]
)");
    auto cm = temp.createConfigManager();
    auto warnings = SecurityAuditor{}.audit(*cm);
    int empty_role_warnings = 0;
    bool mentions_usable = false;
    for (const auto& w : warnings) {
        if (w.code == "MCP_TOOL_NO_ALLOWED_ROLES") {
            ++empty_role_warnings;
            if (w.message.find("usable_tool") != std::string::npos) {
                mentions_usable = true;
            }
        }
    }
    CHECK(empty_role_warnings == 2);
    CHECK_FALSE(mentions_usable);
}

TEST_CASE("SecurityAuditor: mcp.auth off with REST auth.roles on MCP tool emits per-endpoint warning (#275)",
          "[security][audit][mcp]") {
    TempTestConfig temp(R"(
project-name: mcp-rest-bypass
template:
  path: ./sqls
connections:
  test:
    properties:
      path: ./data.parquet
mcp:
  enabled: true
  auth:
    enabled: false
)", "audit_mcp_rest_bypass");
    temp.writeSqlTemplate("q.sql", "SELECT 1 AS ok");
    temp.writeEndpoint("protected_rest.yaml", R"(
url-path: /admin-data
method: GET
template-source: q.sql
connection: [test]
auth:
  enabled: true
  type: basic
  roles: [admin]
  users:
    - username: admin
      password: $pbkdf2-sha256$600000$c2FsdHNhbHRzYWx0c2FsdA$aGFzaGhhc2hoYXNoaGFzaGhhc2hoYXNoaGFzaGhhc2g
mcp-tool:
  name: admin_data_tool
  description: Admin data exposed via MCP without MCP auth
)");
    auto cm = temp.createConfigManager();
    auto warnings = SecurityAuditor{}.audit(*cm);
    REQUIRE(hasWarning(warnings, "MCP_UNAUTHENTICATED_TOOLS"));
    REQUIRE(hasWarning(warnings, "MCP_BYPASSES_REST_AUTH_ROLES"));
    bool found_detail = false;
    for (const auto& w : warnings) {
        if (w.code == "MCP_BYPASSES_REST_AUTH_ROLES") {
            CHECK(w.message.find("admin_data_tool") != std::string::npos);
            CHECK(w.location.find("/admin-data") != std::string::npos);
            found_detail = true;
        }
    }
    CHECK(found_detail);
}

} // namespace test
} // namespace flapi
