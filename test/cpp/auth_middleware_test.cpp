#include <catch2/catch_test_macros.hpp>
#include <crow/http_request.h>
#include <crow/http_response.h>
#include <crow/utility.h>
#include <jwt-cpp/jwt.h>

#include <map>
#include <optional>
#include <arpa/inet.h>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <netinet/in.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>

#include "auth_middleware.hpp"
#include "mcp_auth_handler.hpp"
#include "oidc_auth_handler.hpp"
#include "oidc_provider_presets.hpp"
#include "password_hasher.hpp"
#include "config_manager.hpp"
#include "database_manager.hpp"
#include "test_utils.hpp"

namespace flapi {
namespace test {

// Auth-specific test helpers (not duplicated elsewhere)
class AuthTestHelper {
public:
    static std::string createBasicAuthHeader(const std::string& username, const std::string& password) {
        std::string auth_string = username + ":" + password;
        return "Basic " + crow::utility::base64encode(auth_string, auth_string.size());
    }

    static std::string createBearerAuthHeader(const std::string& token) {
        return "Bearer " + token;
    }

    static EndpointConfig createEndpointWithInlineUsers() {
        EndpointConfig endpoint;
        endpoint.urlPath = "/test";
        endpoint.auth.enabled = true;
        endpoint.auth.type = "basic";

        AuthUser user1;
        user1.username = "test_user";
        user1.password = "test_password";
        user1.roles = {"user", "admin"};
        endpoint.auth.users.push_back(user1);

        AuthUser user2;
        user2.username = "md5_user";
        // MD5 hash of "md5_password"
        user2.password = "68675fbd5f8a9f03341659489a70944f";
        user2.roles = {"user"};
        endpoint.auth.users.push_back(user2);

        return endpoint;
    }
};

TEST_CASE("AuthMiddleware basic functionality", "[auth]") {
    TempTestConfig temp("test_auth");
    auto config_manager = temp.createConfigManager();

    crow::logger::setLogLevel(crow::LogLevel::Debug);
    auto auth_middleware = std::make_unique<AuthMiddleware>();
    auth_middleware->initialize(config_manager, nullptr);

    SECTION("Request without authentication header") {
        auto endpoint = AuthTestHelper::createEndpointWithInlineUsers();
        config_manager->addEndpoint(endpoint);

        crow::request req;
        crow::response res;
        AuthMiddleware::context ctx;
        req.url = "/test";

        auth_middleware->before_handle(req, res, ctx);

        REQUIRE_FALSE(ctx.authenticated);
        REQUIRE(ctx.username.empty());
        REQUIRE(ctx.roles.empty());
        REQUIRE(res.code == 401);
        REQUIRE(res.get_header_value("WWW-Authenticate") == "Basic realm=\"flAPI\"");
    }

    SECTION("Valid basic authentication") {
        auto endpoint = AuthTestHelper::createEndpointWithInlineUsers();
        config_manager->addEndpoint(endpoint);

        crow::request req;
        crow::response res;
        AuthMiddleware::context ctx;
        req.url = "/test";
        req.add_header("Authorization", AuthTestHelper::createBasicAuthHeader("test_user", "test_password"));

        auth_middleware->before_handle(req, res, ctx);

        REQUIRE(ctx.authenticated);
        REQUIRE(ctx.username == "test_user");
        REQUIRE(ctx.roles.size() == 2);
        REQUIRE(ctx.roles[0] == "user");
        REQUIRE(ctx.roles[1] == "admin");
    }

    SECTION("MD5 hashed password authentication") {
        auto endpoint = AuthTestHelper::createEndpointWithInlineUsers();
        config_manager->addEndpoint(endpoint);

        auto auth_header = AuthTestHelper::createBasicAuthHeader("md5_user", "md5_password");

        crow::request req;
        crow::response res;
        AuthMiddleware::context ctx;
        req.url = "/test";
        req.add_header("Authorization", auth_header);

        auth_middleware->before_handle(req, res, ctx);

        REQUIRE(ctx.authenticated);
        REQUIRE(ctx.username == "md5_user");
        REQUIRE(ctx.roles.size() == 1);
        REQUIRE(ctx.roles[0] == "user");
    }

    SECTION("Invalid password") {
        auto endpoint = AuthTestHelper::createEndpointWithInlineUsers();
        config_manager->addEndpoint(endpoint);

        crow::request req;
        crow::response res;
        AuthMiddleware::context ctx;
        req.url = "/test";
        req.add_header("Authorization", AuthTestHelper::createBasicAuthHeader("test_user", "wrong_password"));

        auth_middleware->before_handle(req, res, ctx);

        REQUIRE_FALSE(ctx.authenticated);
        REQUIRE(res.code == 401);
    }
    // TempTestConfig automatically cleans up on destruction
}

// The Secrets-Manager user list used to live in a table of the main DuckDB,
// where every SQL template could read it, and was looked up with SQL (#254).
// It is parsed once, into memory; these pin the parsing and the AWS settings.
TEST_CASE("AwsHelper parses the Secrets-Manager user list", "[auth][aws]") {
    SECTION("users with and without roles") {
        auto users = AwsHelper::parseUserList(
            R"({"auth":[{"username":"alice","password":"pw","roles":["reader","writer"]},)"
            R"({"username":"o'brien","password":"it's"}]})");
        REQUIRE(users.size() == 2);
        REQUIRE(users[0].username == "alice");
        REQUIRE(users[0].password == "pw");
        REQUIRE(users[0].roles == std::vector<std::string>{"reader", "writer"});
        // A quote is data: it once broke the SQL the lookup was made with.
        REQUIRE(users[1].username == "o'brien");
        REQUIRE(users[1].password == "it's");
        REQUIRE(users[1].roles.empty());
    }

    SECTION("a document of the wrong shape is refused without quoting it") {
        const char* bad[] = {
            "not json SECRETPW",
            R"({"users":[{"username":"a","password":"SECRETPW"}]})",
            R"({"auth":{"username":"a","password":"SECRETPW"}})",
            R"({"auth":[{"username":"a"}]})",
            R"({"auth":[{"username":"","password":"SECRETPW"}]})",
            R"({"auth":[{"username":"a","password":"SECRETPW","roles":"admin"}]})",
            R"({"auth":[{"username":"a","password":"SECRETPW","roles":[1]}]})",
            R"({"auth":["SECRETPW"]})",
        };
        for (const auto* doc : bad) {
            INFO(doc);
            try {
                AwsHelper::parseUserList(doc);
                FAIL("accepted");
            } catch (const std::runtime_error& e) {
                REQUIRE(std::string(e.what()).find("SECRETPW") == std::string::npos);
            }
        }
    }
}

namespace {
AwsHelper::EnvLookup FakeEnv(std::map<std::string, std::string> vars) {
    return [vars = std::move(vars)](const std::string& name) -> std::optional<std::string> {
        const auto it = vars.find(name);
        if (it == vars.end()) {
            return std::nullopt;
        }
        return it->second;
    };
}
}  // namespace

TEST_CASE("AwsHelper resolves the Secrets-Manager endpoint override", "[auth][aws]") {
    REQUIRE(AwsHelper::resolveEndpointOverride(FakeEnv({})).empty());
    // AWS_ENDPOINT_URL is usually MinIO for S3: it must not decide who logs in.
    REQUIRE(AwsHelper::resolveEndpointOverride(FakeEnv({{"AWS_ENDPOINT_URL", "http://global"}})).empty());
    REQUIRE(AwsHelper::resolveEndpointOverride(FakeEnv({{"AWS_ENDPOINT_URL", "http://global"},
                                                        {"AWS_ENDPOINT_URL_SECRETS_MANAGER", "http://sm"}})) ==
            "http://sm");
    REQUIRE(AwsHelper::resolveEndpointOverride(FakeEnv({{"AWS_ENDPOINT_URL", "http://global"},
                                                        {"AWS_ENDPOINT_URL_SECRETS_MANAGER", ""}}))
                .empty());
    for (const char* yes : {"true", "TRUE", "1"}) {
        REQUIRE(AwsHelper::resolveEndpointOverride(FakeEnv({{"AWS_ENDPOINT_URL_SECRETS_MANAGER", "http://sm"},
                                                            {"AWS_IGNORE_CONFIGURED_ENDPOINT_URLS", yes}}))
                    .empty());
    }
    REQUIRE(AwsHelper::resolveEndpointOverride(FakeEnv({{"AWS_ENDPOINT_URL_SECRETS_MANAGER", "http://sm"},
                                                        {"AWS_IGNORE_CONFIGURED_ENDPOINT_URLS", "false"}})) ==
            "http://sm");
}

TEST_CASE("AwsHelper resolves the Secrets-Manager region", "[auth][aws]") {
    const auto env = FakeEnv({{"AWS_REGION", "eu-west-1"}, {"AWS_DEFAULT_REGION", "us-east-2"}});
    REQUIRE(AwsHelper::resolveRegion("eu-central-1", env) == "eu-central-1");
    REQUIRE(AwsHelper::resolveRegion("", env) == "eu-west-1");
    REQUIRE(AwsHelper::resolveRegion("", FakeEnv({{"AWS_DEFAULT_REGION", "us-east-2"}})) == "us-east-2");
    REQUIRE(AwsHelper::resolveRegion("", FakeEnv({}), "ap-south-1") == "ap-south-1");
    REQUIRE(AwsHelper::resolveRegion("", env, "ap-south-1") == "eu-west-1");
    try {
        AwsHelper::resolveRegion("", FakeEnv({}));
        FAIL("no region, no error");
    } catch (const std::runtime_error& e) {
        REQUIRE(std::string(e.what()).find("auth.from-aws-secretmanager.region") != std::string::npos);
    }
}

TEST_CASE("AwsHelper refuses a plain-http endpoint off loopback", "[auth][aws]") {
    const auto none = FakeEnv({});
    REQUIRE_NOTHROW(AwsHelper::checkEndpointOverride("https://sm.example.com", none));
    REQUIRE_NOTHROW(AwsHelper::checkEndpointOverride("http://127.0.0.1:4566", none));
    REQUIRE_NOTHROW(AwsHelper::checkEndpointOverride("http://localhost:4566/", none));
    REQUIRE_NOTHROW(AwsHelper::checkEndpointOverride("http://[::1]:4566", none));
    REQUIRE_THROWS(AwsHelper::checkEndpointOverride("http://sm.internal:4566", none));
    REQUIRE_THROWS(AwsHelper::checkEndpointOverride("HTTP://10.0.0.5", none));
    REQUIRE_THROWS(AwsHelper::checkEndpointOverride("http://127.0.0.1.evil.example", none) );
    REQUIRE_NOTHROW(AwsHelper::checkEndpointOverride(
        "http://sm.internal:4566", FakeEnv({{"FLAPI_ALLOW_INSECURE_SECRETS_ENDPOINT", "1"}})));
}

TEST_CASE("AwsHelper keeps AWS error messages short and masked", "[auth][aws]") {
    const auto out = AwsHelper::sanitiseAwsErrorMessage(
        "User AKIAABCDEFGHIJKLMNOP and ASIAABCDEFGHIJKLMNOP: " + std::string(40, 'Q') + "\nsecond line");
    REQUIRE(out.find("AKIAABCDEFGHIJKLMNOP") == std::string::npos);
    REQUIRE(out.find("ASIAABCDEFGHIJKLMNOP") == std::string::npos);
    REQUIRE(out.find("QQQQQQQQ") == std::string::npos);
    REQUIRE(out.find("second") == std::string::npos);
    REQUIRE(AwsHelper::sanitiseAwsErrorMessage(std::string(1000, 'a') + " b").size() <= 303);
    REQUIRE(AwsHelper::sanitiseAwsErrorMessage("Secrets Manager can't find the specified secret.") ==
            "Secrets Manager can't find the specified secret.");
}

TEST_CASE("an unknown user is checked against a hash costing the same", "[auth][password]") {
    const std::string pbkdf2 = PasswordHasher{}.hashWithDefaults("pw");
    const auto dummy = PasswordHasher::dummyHashLike(pbkdf2);
    REQUIRE(dummy.rfind("$pbkdf2-sha256$600000$", 0) == 0);
    REQUIRE(PasswordHasher::dummyHashLike("") .rfind("$pbkdf2-sha256$600000$", 0) == 0);
    REQUIRE(PasswordHasher::classifyFormat(PasswordHasher::dummyHashLike("68675fbd5f8a9f03341659489a70944f")) ==
            PasswordFormat::Md5Deprecated);
    for (const char* tried : {"pw", "", "wrong"}) {
        REQUIRE_FALSE(PasswordHasher{}.verify(tried, dummy));
    }
    // The constant-time compares still decide correctly.
    REQUIRE(PasswordHasher{}.verify("plain", "plain"));
    REQUIRE_FALSE(PasswordHasher{}.verify("plain", "plaiN"));
    REQUIRE(PasswordHasher{}.verify("md5_password", "68675fbd5f8a9f03341659489a70944f"));
}

TEST_CASE("AuthMiddleware refuses a Secrets-Manager user it never loaded", "[auth][aws]") {
    TempTestConfig temp("test_auth_aws");
    auto config_manager = temp.createConfigManager();
    auto auth_middleware = std::make_unique<AuthMiddleware>();
    auth_middleware->initialize(config_manager, nullptr);

    // Added after initialize(): its secret was never fetched. Fails closed.
    EndpointConfig endpoint;
    endpoint.urlPath = "/test";
    endpoint.auth.enabled = true;
    endpoint.auth.type = "basic";
    AuthFromSecretManagerConfig aws_config;
    aws_config.secret_name = "prod/flapi/test";
    endpoint.auth.from_aws_secretmanager = aws_config;
    config_manager->addEndpoint(endpoint);

    for (const char* username : {"admin", "' OR '1'='1", "x' UNION SELECT 'admin', 'pw', ['admin'] --"}) {
        crow::request req;
        crow::response res;
        AuthMiddleware::context ctx;
        req.url = "/test";
        req.add_header("Authorization", AuthTestHelper::createBasicAuthHeader(username, "pw"));
        auth_middleware->before_handle(req, res, ctx);
        REQUIRE_FALSE(ctx.authenticated);
        REQUIRE(res.code == 401);
    }
}

TEST_CASE("AuthMiddleware JWT bearer authentication", "[auth]") {
    TempTestConfig temp("test_auth_jwt");
    auto config_manager = temp.createConfigManager();

    crow::logger::setLogLevel(crow::LogLevel::Debug);
    auto auth_middleware = std::make_unique<AuthMiddleware>();
    auth_middleware->initialize(config_manager, nullptr);

    SECTION("Valid JWT token") {
        crow::request req;
        crow::response res;
        AuthMiddleware::context ctx;

        auto endpoint = AuthTestHelper::createEndpointWithInlineUsers();
        endpoint.auth.type = "bearer";
        endpoint.auth.jwt_secret = "your-256-bit-secret";
        endpoint.auth.jwt_issuer = "test-issuer";
        config_manager->addEndpoint(endpoint);

        auto token = jwt::create()
            .set_issuer("test-issuer")
            .set_payload_claim("sub", jwt::claim(std::string("test_user")))
            .set_payload_claim("roles", jwt::claim(std::set<std::string>{"user", "admin"}))
            .sign(jwt::algorithm::hs256{"your-256-bit-secret"});

        req.url = "/test";
        req.add_header("Authorization", AuthTestHelper::createBearerAuthHeader(token));

        auth_middleware->before_handle(req, res, ctx);

        REQUIRE(ctx.authenticated);
        REQUIRE(ctx.username == "test_user");
        REQUIRE(ctx.roles.size() == 2);
    }
    // TempTestConfig automatically cleans up on destruction
}

TEST_CASE("AuthMiddleware md5 hash", "[auth]") {
    REQUIRE(AuthMiddleware::md5Hash("test_password") == "16ec1ebb01fe02ded9b7d5447d3dfc65");
    REQUIRE(AuthMiddleware::md5Hash("md5_password") == "68675fbd5f8a9f03341659489a70944f");
    REQUIRE(AuthMiddleware::md5Hash("foo123$Xyz") == "e709075713658cae1cdbcf7965ab8528");
}

TEST_CASE("AuthConfig and MCPAuthConfig share default jwt-issuer", "[auth][bearer][hardening]") {
    AuthConfig rest_cfg;
    MCPAuthConfig mcp_cfg;
    REQUIRE(rest_cfg.jwt_issuer == "flapi");
    REQUIRE(mcp_cfg.jwt_issuer == "flapi");
}

TEST_CASE("AuthMiddleware bearer optional roles, email claim, and explicit empty issuer",
          "[auth][bearer][hardening]") {
    TempTestConfig temp("test_auth_jwt_hardening");
    auto config_manager = temp.createConfigManager();

    auto auth_middleware = std::make_unique<AuthMiddleware>();
    auth_middleware->initialize(config_manager, nullptr);

    SECTION("Token without roles claim succeeds and email claim populates ctx.email") {
        auto endpoint = AuthTestHelper::createEndpointWithInlineUsers();
        endpoint.urlPath = "/no-roles";
        endpoint.auth.type = "bearer";
        endpoint.auth.jwt_secret = "your-256-bit-secret";
        endpoint.auth.jwt_issuer = "test-issuer";
        config_manager->addEndpoint(endpoint);

        auto token = jwt::create()
            .set_issuer("test-issuer")
            .set_payload_claim("sub", jwt::claim(std::string("alice")))
            .set_payload_claim("email", jwt::claim(std::string("alice@example.com")))
            .sign(jwt::algorithm::hs256{"your-256-bit-secret"});

        crow::request req;
        crow::response res;
        AuthMiddleware::context ctx;
        req.url = "/no-roles";
        req.add_header("Authorization", AuthTestHelper::createBearerAuthHeader(token));

        auth_middleware->before_handle(req, res, ctx);

        REQUIRE(ctx.authenticated);
        REQUIRE(ctx.username == "alice");
        REQUIRE(ctx.email == "alice@example.com");
        REQUIRE(ctx.roles.empty());
    }

    SECTION("Explicit empty jwt_issuer disables iss matching instead of requiring empty string") {
        auto endpoint = AuthTestHelper::createEndpointWithInlineUsers();
        endpoint.urlPath = "/any-issuer";
        endpoint.auth.type = "bearer";
        endpoint.auth.jwt_secret = "your-256-bit-secret";
        endpoint.auth.jwt_issuer = "";
        config_manager->addEndpoint(endpoint);

        auto token = jwt::create()
            .set_issuer("external-gateway")
            .set_payload_claim("sub", jwt::claim(std::string("alice")))
            .set_payload_claim("roles", jwt::claim(std::set<std::string>{"user"}))
            .sign(jwt::algorithm::hs256{"your-256-bit-secret"});

        crow::request req;
        crow::response res;
        AuthMiddleware::context ctx;
        req.url = "/any-issuer";
        req.add_header("Authorization", AuthTestHelper::createBearerAuthHeader(token));

        auth_middleware->before_handle(req, res, ctx);

        REQUIRE(ctx.authenticated);
        REQUIRE(ctx.username == "alice");
    }
}

TEST_CASE("MCPAuthHandler bearer explicit empty jwt_issuer disables iss matching",
          "[mcp][auth][bearer][hardening]") {
    const std::string cfg_yaml = R"(
project-name: mcp-empty-issuer
http-port: 8080
template:
  path: ./sqls
connections:
  inmem:
    properties:
      database: ':memory:'
mcp:
  enabled: true
  auth:
    enabled: true
    type: bearer
    jwt-secret: your-256-bit-secret
    jwt-issuer: ""
)";
    TempTestConfig temp(cfg_yaml, "test_mcp_empty_issuer");
    auto cm = temp.createConfigManager();
    MCPAuthHandler handler(cm);

    auto token = jwt::create()
        .set_issuer("some-other-issuer")
        .set_payload_claim("sub", jwt::claim(std::string("mcp_alice")))
        .sign(jwt::algorithm::hs256{"your-256-bit-secret"});

    crow::request req;
    req.add_header("Authorization", AuthTestHelper::createBearerAuthHeader(token));

    auto auth_ctx = handler.authenticate(req);
    REQUIRE(auth_ctx.has_value());
    REQUIRE(auth_ctx->authenticated);
    REQUIRE(auth_ctx->username == "mcp_alice");
}

TEST_CASE("OIDC audience falls back to client_id when allowed_audiences is empty",
          "[oidc][hardening]") {
    OIDCAuthHandler::Config cfg;
    cfg.issuer_url = "https://issuer.example.com";
    cfg.client_id = "my-api-client";
    OIDCAuthHandler handler(cfg);

    OIDCTokenClaims matching;
    matching.audience = {"my-api-client"};
    REQUIRE(handler.validateAudience(matching));

    OIDCTokenClaims wrong;
    wrong.audience = {"different-client"};
    REQUIRE_FALSE(handler.validateAudience(wrong));

    OIDCTokenClaims missing;
    REQUIRE_FALSE(handler.validateAudience(missing));
}

TEST_CASE("OIDC presets preserve explicit username-claim sub and Auth0 issuer trailing slash",
          "[oidc][presets][hardening]") {
    SECTION("Auth0 preset sets issuer-url with trailing slash") {
        OIDCConfig cfg;
        cfg.provider_type = "auth0";
        cfg.domain = "acme";
        cfg.client_id = "client-123";
        OIDCProviderPresets::applyPreset(cfg);
        REQUIRE(cfg.issuer_url == "https://acme.auth0.com/");
    }

    SECTION("Keycloak preset does not overwrite explicit username-claim: sub in YAML") {
        const std::string cfg_yaml = R"(
project-name: oidc-sub-preserve
http-port: 8080
template:
  path: ./sqls
connections:
  inmem:
    properties:
      database: ':memory:'
auth:
  enabled: true
  type: oidc
  oidc:
    provider-type: keycloak
    domain: auth.example.com
    realm: acme
    client-id: flapi
    username-claim: sub
)";
        TempTestConfig temp(cfg_yaml, "test_oidc_sub_preserve");
        auto cm = temp.createConfigManager();
        auto oidc = cm->getGlobalOIDCConfig();
        REQUIRE(oidc.has_value());
        OIDCConfig applied = *oidc;
        OIDCProviderPresets::applyPreset(applied);
        REQUIRE(applied.username_claim == "sub");
    }

    SECTION("Keycloak preset does not clobber explicit roles-claim with realm_access.roles") {
        const std::string cfg_yaml = R"(
project-name: oidc-roles-preserve
http-port: 8080
template:
  path: ./sqls
connections:
  inmem:
    properties:
      database: ':memory:'
auth:
  enabled: true
  type: oidc
  oidc:
    provider-type: keycloak
    domain: auth.example.com
    realm: acme
    client-id: flapi
    roles-claim: https://app.example.com/roles
)";
        TempTestConfig temp(cfg_yaml, "test_oidc_roles_preserve");
        auto cm = temp.createConfigManager();
        auto oidc = cm->getGlobalOIDCConfig();
        REQUIRE(oidc.has_value());
        OIDCConfig applied = *oidc;
        OIDCProviderPresets::applyPreset(applied);
        REQUIRE(applied.roles_claim == "https://app.example.com/roles");
        REQUIRE(applied.role_claim_path.empty());
    }
}

TEST_CASE("AuthMiddleware and MCPAuthHandler enforce allowed-audiences and require-exp",
          "[auth][bearer][hardening]") {
    const std::string cfg_yaml = R"(
project-name: bearer-policy-cpp
http-port: 8080
template:
  path: ./sqls
connections:
  inmem:
    properties:
      database: ':memory:'
mcp:
  enabled: true
  auth:
    enabled: true
    type: bearer
    jwt-secret: your-256-bit-secret
    allowed-audiences: [mcp-a, mcp-b]
    require-exp: true
)";
    TempTestConfig temp(cfg_yaml, "test_bearer_policy_cpp");
    auto cm = temp.createConfigManager();

    EndpointConfig ep;
    ep.urlPath = "/policy";
    ep.auth.enabled = true;
    ep.auth.type = "bearer";
    ep.auth.jwt_secret = "your-256-bit-secret";
    ep.auth.allowed_audiences = {"rest-a", "rest-b"};
    ep.auth.require_exp = true;
    cm->addEndpoint(ep);

    AuthMiddleware rest_mw;
    rest_mw.initialize(cm, nullptr);
    MCPAuthHandler mcp_handler(cm);

    const auto future = std::chrono::system_clock::now() + std::chrono::minutes(10);

    // Valid REST token with array aud + exp
    {
        auto tok = jwt::create()
            .set_issuer("flapi")
            .set_payload_claim("aud", jwt::claim(std::set<std::string>{"other", "rest-b"}))
            .set_expires_at(future)
            .set_payload_claim("sub", jwt::claim(std::string("alice")))
            .sign(jwt::algorithm::hs256{"your-256-bit-secret"});
        crow::request req;
        crow::response res;
        AuthMiddleware::context ctx;
        req.url = "/policy";
        req.add_header("Authorization", AuthTestHelper::createBearerAuthHeader(tok));
        rest_mw.before_handle(req, res, ctx);
        REQUIRE(ctx.authenticated);
    }

    // Wrong aud rejected on REST
    {
        auto tok = jwt::create()
            .set_issuer("flapi")
            .set_audience(std::string("rest-c"))
            .set_expires_at(future)
            .set_payload_claim("sub", jwt::claim(std::string("alice")))
            .sign(jwt::algorithm::hs256{"your-256-bit-secret"});
        crow::request req;
        crow::response res;
        AuthMiddleware::context ctx;
        req.url = "/policy";
        req.add_header("Authorization", AuthTestHelper::createBearerAuthHeader(tok));
        rest_mw.before_handle(req, res, ctx);
        REQUIRE_FALSE(ctx.authenticated);
        REQUIRE(res.code == 401);
    }

    // Missing exp rejected when require_exp is true on MCP
    {
        auto tok = jwt::create()
            .set_issuer("flapi")
            .set_audience(std::string("mcp-a"))
            .set_payload_claim("sub", jwt::claim(std::string("alice")))
            .sign(jwt::algorithm::hs256{"your-256-bit-secret"});
        crow::request req;
        req.add_header("Authorization", AuthTestHelper::createBearerAuthHeader(tok));
        REQUIRE_FALSE(mcp_handler.authenticate(req).has_value());
    }
}

TEST_CASE("AuthFromSecretManagerConfig invalid refresh duration is rejected at config load",
          "[auth][secretsmanager][refresh]") {
    for (const std::string bad_refresh : {"0s", "abc", "-5m"}) {
        const std::string cfg_yaml =
            "project-name: sm-bad-refresh\n"
            "http-port: 8080\n"
            "template:\n  path: ./sqls\n"
            "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
            "auth:\n  enabled: true\n  type: basic\n  from-aws-secretmanager:\n"
            "    secret-name: flapi/users\n"
            "    region: eu-central-1\n"
            "    refresh: '" + bad_refresh + "'\n";
        TempTestConfig temp(cfg_yaml, "test_sm_bad_refresh");
        auto cm = std::make_shared<ConfigManager>(temp.configPath());
        REQUIRE_THROWS_AS(cm->loadConfig(), ConfigurationError);
    }

    const std::string valid_yaml =
        "project-name: sm-valid-refresh\n"
        "http-port: 8080\n"
        "template:\n  path: ./sqls\n"
        "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
        "auth:\n  enabled: true\n  type: basic\n  from-aws-secretmanager:\n"
        "    secret-name: flapi/users\n"
        "    region: eu-central-1\n"
        "    refresh: 5m\n";
    TempTestConfig valid_temp(valid_yaml, "test_sm_valid_refresh");
    valid_temp.writeSqlTemplate("ok.sql", "SELECT 1");
    valid_temp.writeEndpoint("ep.yaml", "url-path: /ok\nmethod: GET\ntemplate-source: ok.sql\nconnection: [inmem]\n");
    auto cm = valid_temp.createConfigManager();
    auto ep = cm->getEndpointForPathAndMethod("/ok", "GET");
    REQUIRE(ep);
    REQUIRE(ep->auth.from_aws_secretmanager.has_value());
    REQUIRE(ep->auth.from_aws_secretmanager->refresh == std::optional<std::string>("5m"));
}

TEST_CASE("MCP Basic auth runs dummy PBKDF2 work for unknown usernames (AS-02)",
          "[mcp][auth][security]") {
    const std::string pbkdf2_pw = PasswordHasher{}.hashWithDefaults("secret-pw");
    const std::string cfg_yaml =
        "project-name: mcp-basic-timing\n"
        "http-port: 8080\n"
        "template:\n  path: ./sqls\n"
        "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
        "mcp:\n  enabled: true\n  auth:\n    enabled: true\n    type: basic\n    users:\n"
        "      - username: alice\n        password: '" + pbkdf2_pw + "'\n        roles: [user]\n";
    TempTestConfig temp(cfg_yaml, "test_mcp_basic_dummy_hash");
    auto cm = temp.createConfigManager();
    MCPAuthHandler handler(cm);

    crow::request req;
    req.add_header("Authorization", AuthTestHelper::createBasicAuthHeader("no_such_user", "wrong"));

    const auto before = PasswordVerificationCache::instance().derivations();
    auto ctx = handler.authenticate(req);
    const auto after = PasswordVerificationCache::instance().derivations();

    REQUIRE_FALSE(ctx.has_value());
    REQUIRE(after == before + 1);
}

TEST_CASE("AwsHelper::isLoopbackHost and checkEndpointOverride reject query/fragment @localhost bypasses (AS-04)",
          "[auth][aws][security]") {
    const auto none = FakeEnv({});
    REQUIRE_FALSE(AwsHelper::isLoopbackHost("http://evil.test?x=@localhost"));
    REQUIRE_FALSE(AwsHelper::isLoopbackHost("http://evil.test#x=@127.0.0.1"));
    REQUIRE_FALSE(AwsHelper::isLoopbackHost("http://evil.test?x=@[::1]"));
    REQUIRE_FALSE(AwsHelper::isLoopbackHost("http://user@evil.test?x=@localhost"));
    REQUIRE_THROWS(AwsHelper::checkEndpointOverride("http://evil.test?x=@localhost", none));
    REQUIRE_THROWS(AwsHelper::checkEndpointOverride("http://evil.test#x=@127.0.0.1", none));
    REQUIRE_THROWS(AwsHelper::checkEndpointOverride(" http://evil.test", none));

    // Valid loopback with userinfo, query, and fragment still accepted.
    REQUIRE(AwsHelper::isLoopbackHost("http://user:pass@localhost:4566/path?a=1#frag"));
    REQUIRE_NOTHROW(AwsHelper::checkEndpointOverride("http://user:pass@localhost:4566/path?a=1#frag", none));
}

namespace {

struct ScopedEnvVar {
    std::string name;
    bool had_old = false;
    std::string old_value;

    ScopedEnvVar(std::string n, const std::string& val) : name(std::move(n)) {
        if (const char* prev = std::getenv(name.c_str())) {
            had_old = true;
            old_value = prev;
        }
        ::setenv(name.c_str(), val.c_str(), 1);
    }
    ~ScopedEnvVar() {
        if (had_old) {
            ::setenv(name.c_str(), old_value.c_str(), 1);
        } else {
            ::unsetenv(name.c_str());
        }
    }
};

class MockHttpServer {
public:
    using Handler = std::function<std::pair<int, std::string>(const std::string& req)>;

    explicit MockHttpServer(Handler handler) : handler_(std::move(handler)) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        int opt = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_fd_, 32) == 0);
        socklen_t len = sizeof(addr);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this]() { loop(); });
    }

    ~MockHttpServer() {
        stop_ = true;
        if (listen_fd_ >= 0) {
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    std::string baseUrl() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

private:
    void loop() {
        while (!stop_) {
            int fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) {
                break;
            }
            std::string req;
            char buf[4096];
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n > 0) {
                req.assign(buf, static_cast<std::size_t>(n));
            }
            auto [status, body] = handler_(req);
            const std::string status_text = (status == 200) ? "OK" : "Bad Request";
            const std::string resp =
                "HTTP/1.1 " + std::to_string(status) + " " + status_text + "\r\n"
                "Content-Type: application/x-amz-json-1.1\r\n"
                "Content-Length: " + std::to_string(body.size()) + "\r\n"
                "Connection: close\r\n\r\n" + body;
            (void)::send(fd, resp.data(), resp.size(), 0);
            ::close(fd);
        }
    }

    Handler handler_;
    int listen_fd_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

std::string wrapSecretStringJson(const std::string& secret_name, const std::string& secret_string) {
    crow::json::wvalue w;
    w["Name"] = secret_name;
    w["SecretString"] = secret_string;
    return w.dump();
}

std::string b64urlAuth(const std::string& raw) {
    std::string out = crow::utility::base64encode_urlsafe(raw, raw.size());
    while (!out.empty() && out.back() == '=') {
        out.pop_back();
    }
    return out;
}

std::string makeEs256Jwks(EVP_PKEY* key, const std::string& kid) {
    BIGNUM* bx = nullptr;
    BIGNUM* by = nullptr;
    REQUIRE(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_EC_PUB_X, &bx) == 1);
    REQUIRE(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_EC_PUB_Y, &by) == 1);
    std::string x(32, '\0'), y(32, '\0');
    REQUIRE(BN_bn2binpad(bx, reinterpret_cast<unsigned char*>(x.data()), 32) == 32);
    REQUIRE(BN_bn2binpad(by, reinterpret_cast<unsigned char*>(y.data()), 32) == 32);
    BN_free(bx);
    BN_free(by);
    return R"({"keys":[{"kty":"EC","use":"sig","kid":")" + kid +
           R"(","crv":"P-256","x":")" + b64urlAuth(x) +
           R"(","y":")" + b64urlAuth(y) + R"("}]})";
}

std::string signEs256AuthToken(EVP_PKEY* key, const std::string& header_json,
                               const std::string& payload_json) {
    const std::string input = b64urlAuth(header_json) + "." + b64urlAuth(payload_json);
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1);
    size_t der_len = 0;
    REQUIRE(EVP_DigestSign(ctx, nullptr, &der_len,
                           reinterpret_cast<const unsigned char*>(input.data()), input.size()) == 1);
    std::vector<unsigned char> der(der_len);
    REQUIRE(EVP_DigestSign(ctx, der.data(), &der_len,
                           reinterpret_cast<const unsigned char*>(input.data()), input.size()) == 1);
    EVP_MD_CTX_free(ctx);

    const unsigned char* p = der.data();
    ECDSA_SIG* sig = d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(der_len));
    REQUIRE(sig != nullptr);
    const BIGNUM* r = nullptr;
    const BIGNUM* s = nullptr;
    ECDSA_SIG_get0(sig, &r, &s);
    std::string raw(64, '\0');
    REQUIRE(BN_bn2binpad(r, reinterpret_cast<unsigned char*>(raw.data()), 32) == 32);
    REQUIRE(BN_bn2binpad(s, reinterpret_cast<unsigned char*>(raw.data() + 32), 32) == 32);
    ECDSA_SIG_free(sig);
    return input + "." + b64urlAuth(raw);
}

}  // namespace

TEST_CASE("AwsHelper::refreshUsers, evictSecret, and evictExcept manage cache and invalidation",
          "[auth][aws][refresh]") {
    std::mutex mu;
    int http_status = 200;
    std::string payload_json = R"({"auth":[{"username":"alice","password":"pw1","roles":["reader"]}]})";

    MockHttpServer sm([&](const std::string&) -> std::pair<int, std::string> {
        std::lock_guard<std::mutex> lock(mu);
        if (http_status != 200) {
            return {http_status, R"({"__type":"ResourceNotFoundException","message":"boom"})"};
        }
        return {200, wrapSecretStringJson("test/users", payload_json)};
    });

    ScopedEnvVar env_ep("AWS_ENDPOINT_URL_SECRETS_MANAGER", sm.baseUrl());
    ScopedEnvVar env_ign("AWS_IGNORE_CONFIGURED_ENDPOINT_URLS", "0");

    AuthFromSecretManagerConfig cfg;
    cfg.secret_name = "test/users";
    cfg.region = "eu-central-1";
    cfg.secret_id = "dummy-key-id";
    cfg.secret_key = "dummy-secret-key";

    AwsHelper helper(nullptr);

    // 1. Initial load succeeds; second loadUsers is a no-op because already loaded.
    helper.loadUsers(cfg);
    REQUIRE(helper.hasUsers("test/users"));
    auto alice = helper.findUser("test/users", "alice");
    REQUIRE(alice.has_value());
    CHECK(alice->password == "pw1");
    CHECK(alice->roles == std::vector<std::string>{"reader"});

    // 2. Refresh with unchanged data reports changed=false.
    bool changed = true;
    REQUIRE(helper.refreshUsers(cfg, &changed));
    CHECK_FALSE(changed);

    // 3. Populate PBKDF2 verification cache, then rotate password via refreshUsers -> cache cleared!
    const std::string old_hash = PasswordHasher{}.hashWithDefaults("old-secret");
    {
        std::lock_guard<std::mutex> lock(mu);
        payload_json = R"({"auth":[{"username":"alice","password":")" + old_hash + R"(","roles":["reader"]}]})";
    }
    REQUIRE(helper.refreshUsers(cfg, &changed));
    CHECK(changed);
    REQUIRE(AuthMiddleware::verifyCredentials("alice", "old-secret", old_hash));
    const auto d0 = PasswordVerificationCache::instance().derivations();
    // Cache hit does not trigger another PBKDF2 derivation.
    REQUIRE(AuthMiddleware::verifyCredentials("alice", "old-secret", old_hash));
    CHECK(PasswordVerificationCache::instance().derivations() == d0);

    // Rotate alice's credentials in Secrets Manager; refreshUsers invalidates PBKDF2 cache.
    {
        std::lock_guard<std::mutex> lock(mu);
        payload_json = R"({"auth":[{"username":"alice","password":"pw2","roles":["admin"]}]})";
    }
    REQUIRE(helper.refreshUsers(cfg, &changed));
    CHECK(changed);
    alice = helper.findUser("test/users", "alice");
    REQUIRE(alice.has_value());
    CHECK(alice->password == "pw2");
    CHECK(alice->roles == std::vector<std::string>{"admin"});
    // Verifying old_hash again must miss the cleared cache and re-derive.
    REQUIRE(AuthMiddleware::verifyCredentials("alice", "old-secret", old_hash));
    CHECK(PasswordVerificationCache::instance().derivations() == d0 + 1);

    // 4. Fetch failure preserves existing user list and returns false.
    {
        std::lock_guard<std::mutex> lock(mu);
        http_status = 400;
    }
    REQUIRE_FALSE(helper.refreshUsers(cfg, &changed));
    CHECK_FALSE(changed);
    REQUIRE(helper.hasUsers("test/users"));
    CHECK(helper.findUser("test/users", "alice")->password == "pw2");

    // 5. Malformed JSON payload preserves existing user list and returns false.
    {
        std::lock_guard<std::mutex> lock(mu);
        http_status = 200;
        payload_json = "not-valid-json";
    }
    REQUIRE_FALSE(helper.refreshUsers(cfg, &changed));
    CHECK_FALSE(changed);
    CHECK(helper.findUser("test/users", "alice")->password == "pw2");

    // 6. evictExcept keeps listed secrets and evicts unlisted ones (clearing PBKDF2 cache).
    {
        std::lock_guard<std::mutex> lock(mu);
        payload_json = R"({"auth":[{"username":"bob","password":"bpw","roles":[]}]})";
    }
    AuthFromSecretManagerConfig cfg2 = cfg;
    cfg2.secret_name = "test/other";
    helper.loadUsers(cfg2);
    REQUIRE(helper.hasUsers("test/users"));
    REQUIRE(helper.hasUsers("test/other"));

    CHECK_FALSE(helper.evictExcept({"test/users", "test/other"}));
    CHECK(helper.evictExcept({"test/other"}));
    CHECK_FALSE(helper.hasUsers("test/users"));
    CHECK(helper.hasUsers("test/other"));

    // 7. evictSecret removes the named secret and clears findUser/dummyHashFor fallback.
    helper.evictSecret("test/other");
    CHECK_FALSE(helper.hasUsers("test/other"));
    CHECK_FALSE(helper.findUser("test/other", "bob").has_value());
    CHECK(helper.dummyHashFor("test/other").rfind("$pbkdf2-sha256$", 0) == 0);
}

TEST_CASE("AuthMiddleware::refreshSecretsNow syncs tracked secrets and reports refreshed/updated/failed",
          "[auth][aws][refresh]") {
    std::mutex mu;
    bool fail_sm = false;
    std::string payload = R"({"auth":[{"username":"svc","password":"p1","roles":["api"]}]})";

    MockHttpServer sm([&](const std::string&) -> std::pair<int, std::string> {
        std::lock_guard<std::mutex> lock(mu);
        if (fail_sm) {
            return {400, R"({"__type":"InternalServiceError","message":"down"})"};
        }
        return {200, wrapSecretStringJson("svc/users", payload)};
    });

    ScopedEnvVar env_ep("AWS_ENDPOINT_URL_SECRETS_MANAGER", sm.baseUrl());
    ScopedEnvVar env_ign("AWS_IGNORE_CONFIGURED_ENDPOINT_URLS", "0");

    TempTestConfig temp("test_auth_refresh_now");
    auto cm = temp.createConfigManager();

    EndpointConfig ep;
    ep.urlPath = "/svc";
    ep.method = "GET";
    ep.auth.enabled = true;
    ep.auth.type = "basic";
    AuthFromSecretManagerConfig aws_cfg;
    aws_cfg.secret_name = "svc/users";
    aws_cfg.region = "eu-central-1";
    aws_cfg.secret_id = "dummy-key";
    aws_cfg.secret_key = "dummy-secret";
    ep.auth.from_aws_secretmanager = aws_cfg;
    cm->addEndpoint(ep);

    AuthMiddleware mw;
    mw.initialize(cm, nullptr);

    // Unchanged refresh
    auto r1 = mw.refreshSecretsNow();
    CHECK(r1.refreshed == 1);
    CHECK(r1.updated == 0);
    CHECK(r1.failed == 0);
    CHECK(r1.secrets == std::vector<std::string>{"svc/users"});

    // Updated secret on refresh
    {
        std::lock_guard<std::mutex> lock(mu);
        payload = R"({"auth":[{"username":"svc","password":"p2","roles":["api","admin"]}]})";
    }
    auto r2 = mw.refreshSecretsNow();
    CHECK(r2.refreshed == 1);
    CHECK(r2.updated == 1);
    CHECK(r2.failed == 0);

    // Failed refresh records failure
    {
        std::lock_guard<std::mutex> lock(mu);
        fail_sm = true;
    }
    auto r3 = mw.refreshSecretsNow();
    CHECK(r3.refreshed == 0);
    CHECK(r3.updated == 0);
    CHECK(r3.failed == 1);
    CHECK(r3.failed_secrets == std::vector<std::string>{"svc/users"});

    mw.stop();
}

TEST_CASE("AuthMiddleware::authenticateOIDCHeader handles missing/malformed/expired/valid tokens and roles",
          "[auth][oidc]") {
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> raw_key(EVP_EC_gen("P-256"), &EVP_PKEY_free);
    REQUIRE(raw_key != nullptr);
    const std::string jwks_doc = makeEs256Jwks(raw_key.get(), "k-oidc");

    MockHttpServer jwks_server([&](const std::string&) -> std::pair<int, std::string> {
        return {200, jwks_doc};
    });

    auto cache = std::make_shared<OIDCIssuerCache>(24);
    OIDCProviderMetadata meta;
    meta.issuer = "https://idp.example.test";
    meta.jwks_uri = jwks_server.baseUrl() + "/jwks";
    cache->metadata = meta;

    OIDCAuthHandler::Config cfg;
    cfg.issuer_url = "https://idp.example.test";
    cfg.client_id = "flapi-api";
    cfg.verify_expiration = true;
    cfg.clock_skew_seconds = 60;
    auto handler = std::make_shared<OIDCAuthHandler>(cfg, cache);

    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string hdr = R"({"alg":"ES256","typ":"JWT","kid":"k-oidc"})";

    // Missing / malformed header / null handler
    CHECK_FALSE(AuthMiddleware::authenticateOIDCHeader("", handler).has_value());
    CHECK_FALSE(AuthMiddleware::authenticateOIDCHeader("Basic abc", handler).has_value());
    CHECK_FALSE(AuthMiddleware::authenticateOIDCHeader("Bearer a.b.c", nullptr).has_value());

    // Unknown issuer
    const auto wrong_iss = signEs256AuthToken(
        raw_key.get(), hdr,
        R"({"iss":"https://unknown.example","sub":"u1","aud":"flapi-api","exp":)" +
            std::to_string(now + 600) + "}");
    CHECK_FALSE(AuthMiddleware::authenticateOIDCHeader("Bearer " + wrong_iss, handler).has_value());

    // Expired token
    const auto expired = signEs256AuthToken(
        raw_key.get(), hdr,
        R"({"iss":"https://idp.example.test","sub":"u1","aud":"flapi-api","exp":)" +
            std::to_string(now - 600) + "}");
    CHECK_FALSE(AuthMiddleware::authenticateOIDCHeader("Bearer " + expired, handler).has_value());

    // Valid token with email, roles, and jti
    const auto valid = signEs256AuthToken(
        raw_key.get(), hdr,
        R"({"iss":"https://idp.example.test","sub":"u1","email":"u1@example.test",)"
        R"("aud":"flapi-api","roles":["analyst","admin"],"jti":"jwt-42","exp":)" +
            std::to_string(now + 600) + "}");
    auto principal = AuthMiddleware::authenticateOIDCHeader("Bearer " + valid, handler);
    REQUIRE(principal.has_value());
    CHECK(principal->username == "u1");
    CHECK(principal->email == "u1@example.test");
    CHECK(principal->roles == std::vector<std::string>{"analyst", "admin"});
    CHECK(principal->jti == "jwt-42");
    CHECK(principal->expires_at > std::chrono::system_clock::now());
}

} // namespace test
} // namespace flapi