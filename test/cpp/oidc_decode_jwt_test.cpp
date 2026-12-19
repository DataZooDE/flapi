#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "oidc_auth_handler.hpp"
#include "oidc_provider_presets.hpp"

using namespace flapi;

// Issue #273: OIDC refused every valid token.
//
// decodeJWT parsed the header and payload with crow::json::load and returned
// std::make_pair(header, payload). A COPY of a crow rvalue does not own the
// text buffer it points into; the originals did, and freed it on return. The
// later header.has("alg") read freed memory, so the log said
// "JWT header missing 'alg' field" for a header that had one.
//
// DecodedJWT keeps the owning roots and cannot be copied. These tests read the
// parsed values after the decoding scope is gone and the heap has been
// churned, which is where the old code read garbage. Under ASAN the old code
// is a heap-use-after-free on the first header access.
namespace {

std::string b64url(const std::string& raw) {
    std::string out = crow::utility::base64encode_urlsafe(raw, raw.size());
    while (!out.empty() && out.back() == '=') {
        out.pop_back();
    }
    return out;
}

std::string makeToken(const std::string& header, const std::string& payload) {
    return b64url(header) + "." + b64url(payload) + ".c2ln";
}

const std::string HEADER = R"({"alg":"RS256","typ":"JWT","kid":"k1"})";
const std::string PAYLOAD =
    R"({"iss":"http://127.0.0.1:1","sub":"user-42","aud":"flapi","exp":4102444800,)"
    R"("roles":["analyst","viewer"],"realm_access":{"roles":["admin"]}})";

// Reuse freed memory, so a dangling read sees something other than the JSON.
void churnHeap() {
    std::vector<std::string> junk;
    for (int i = 0; i < 256; ++i) {
        junk.emplace_back(64 + (i % 64), static_cast<char>('A' + (i % 26)));
    }
}

}  // namespace

static_assert(!std::is_copy_constructible_v<DecodedJWT>,
              "a copied crow rvalue does not own its buffer (#273)");
static_assert(!std::is_copy_assignable_v<DecodedJWT>,
              "a copied crow rvalue does not own its buffer (#273)");
static_assert(std::is_nothrow_move_constructible_v<DecodedJWT>);

TEST_CASE("decoded header and payload stay readable after decoding returns",
          "[oidc][security][decode]") {
    std::optional<DecodedJWT> decoded;
    {
        const std::string token = makeToken(HEADER, PAYLOAD);
        decoded.emplace(*DecodedJWT::Decode(token));
    }
    churnHeap();

    const auto& header = decoded->header();
    REQUIRE(header.has("alg"));
    REQUIRE(std::string(header["alg"].s()) == "RS256");
    REQUIRE(header.has("kid"));
    REQUIRE(std::string(header["kid"].s()) == "k1");

    const auto& payload = decoded->payload();
    REQUIRE(std::string(payload["sub"].s()) == "user-42");
    REQUIRE(payload["exp"].i() == 4102444800LL);
    REQUIRE(payload["roles"].size() == 2);
    REQUIRE(std::string(payload["realm_access"]["roles"][0].s()) == "admin");
}

TEST_CASE("a moved DecodedJWT keeps its values", "[oidc][security][decode]") {
    auto first = DecodedJWT::Decode(makeToken(HEADER, PAYLOAD));
    REQUIRE(first);
    DecodedJWT moved(std::move(*first));
    first.reset();
    churnHeap();
    REQUIRE(std::string(moved.header()["alg"].s()) == "RS256");
    REQUIRE(std::string(moved.payload()["sub"].s()) == "user-42");
}

TEST_CASE("a header with kid first still yields alg", "[oidc][decode]") {
    // The issue's log said 'kid' was missing when kid was the first key.
    auto decoded = DecodedJWT::Decode(
        makeToken(R"({"kid":"k9","alg":"RS256","typ":"JWT"})", PAYLOAD));
    REQUIRE(decoded);
    churnHeap();
    REQUIRE(std::string(decoded->header()["kid"].s()) == "k9");
    REQUIRE(std::string(decoded->header()["alg"].s()) == "RS256");
}

TEST_CASE("malformed tokens do not decode", "[oidc][decode]") {
    const std::string h = b64url(HEADER);
    const std::string p = b64url(PAYLOAD);
    CHECK_FALSE(DecodedJWT::Decode(""));
    CHECK_FALSE(DecodedJWT::Decode("not-a-jwt"));
    CHECK_FALSE(DecodedJWT::Decode(h + "." + p));                 // two parts
    CHECK_FALSE(DecodedJWT::Decode(h + "." + p + ".s.extra"));    // four parts
    CHECK_FALSE(DecodedJWT::Decode("." + p + ".s"));              // empty header
    CHECK_FALSE(DecodedJWT::Decode(h + "..s"));                   // empty payload
    CHECK_FALSE(DecodedJWT::Decode(b64url("not json") + "." + p + ".s"));
    CHECK_FALSE(DecodedJWT::Decode(b64url("[1,2]") + "." + p + ".s"));  // not an object
    CHECK_FALSE(DecodedJWT::Decode(h + "." + b64url("\"str\"") + ".s"));
}

TEST_CASE("an empty signature part still decodes (alg none is refused later)",
          "[oidc][decode]") {
    REQUIRE(DecodedJWT::Decode(b64url(HEADER) + "." + b64url(PAYLOAD) + "."));
}

TEST_CASE("OIDCProviderPresets: normalize, apply, required params, and validate",
          "[oidc][presets]") {
    SECTION("normalizeProviderType maps Microsoft aliases") {
        CHECK(OIDCProviderPresets::normalizeProviderType("azure") == "microsoft");
        CHECK(OIDCProviderPresets::normalizeProviderType("azure-ad") == "microsoft");
        CHECK(OIDCProviderPresets::normalizeProviderType("entra") == "microsoft");
        CHECK(OIDCProviderPresets::normalizeProviderType("microsoft") == "microsoft");
        CHECK(OIDCProviderPresets::normalizeProviderType("keycloak") == "keycloak");
        CHECK(OIDCProviderPresets::normalizeProviderType("unknown") == "unknown");
    }

    SECTION("applyPreset returns false for empty, generic, and unknown providers") {
        for (const char* p : {"", "generic", "custom-idp"}) {
            OIDCConfig cfg;
            cfg.provider_type = p;
            CHECK_FALSE(OIDCProviderPresets::applyPreset(cfg));
        }
    }

    SECTION("Google preset fills defaults without overriding explicit values") {
        OIDCConfig cfg;
        cfg.provider_type = "google";
        cfg.client_id = "g-client";
        REQUIRE(OIDCProviderPresets::applyPreset(cfg));
        CHECK(cfg.issuer_url == "https://accounts.google.com");
        CHECK(cfg.username_claim == "email");
        CHECK(cfg.email_claim == "email");
        CHECK(cfg.roles_claim == "roles");
        CHECK(cfg.scopes == std::vector<std::string>{"openid", "profile", "email"});
        CHECK(OIDCProviderPresets::validateProviderConfig(cfg).empty());

        OIDCConfig custom;
        custom.provider_type = "google";
        custom.issuer_url = "https://accounts.google.com";
        custom.username_claim = "sub";
        custom.username_claim_explicit = true;
        custom.scopes = {"openid"};
        OIDCProviderPresets::applyPreset(custom);
        CHECK(custom.username_claim == "sub");
        CHECK(custom.scopes == std::vector<std::string>{"openid"});
    }

    SECTION("Microsoft/Azure/Entra preset substitutes tenant placeholders") {
        for (const char* alias : {"microsoft", "azure", "azure-ad", "entra"}) {
            OIDCConfig cfg;
            cfg.provider_type = alias;
            cfg.tenant_id = "tid-123";
            cfg.client_id = "m-client";
            REQUIRE(OIDCProviderPresets::applyPreset(cfg));
            CHECK(cfg.provider_type == "microsoft");
            CHECK(cfg.issuer_url == "https://login.microsoftonline.com/tid-123/v2.0");
            CHECK(cfg.username_claim == "preferred_username");
            CHECK(cfg.email_claim == "email");
            CHECK(cfg.roles_claim == "roles");
            CHECK(OIDCProviderPresets::validateProviderConfig(cfg).empty());
        }

        // Custom issuer template using {tenant-id}
        OIDCConfig alt;
        alt.provider_type = "azure";
        alt.issuer_url = "https://login.microsoftonline.com/{tenant-id}/v2.0";
        alt.tenant_id = "t-999";
        alt.client_id = "m-client";
        REQUIRE(OIDCProviderPresets::applyPreset(alt));
        CHECK(alt.issuer_url == "https://login.microsoftonline.com/t-999/v2.0");
    }

    SECTION("Keycloak preset substitutes domain and realm") {
        OIDCConfig cfg;
        cfg.provider_type = "keycloak";
        cfg.domain = "auth.example.com";
        cfg.realm = "corp";
        cfg.client_id = "kc-client";
        REQUIRE(OIDCProviderPresets::applyPreset(cfg));
        CHECK(cfg.issuer_url == "https://auth.example.com/realms/corp");
        CHECK(cfg.username_claim == "preferred_username");
        CHECK(cfg.role_claim_path == "realm_access.roles");
        CHECK(cfg.roles_claim == "roles");
        CHECK(cfg.groups_claim == "groups");
        CHECK(OIDCProviderPresets::validateProviderConfig(cfg).empty());
    }

    SECTION("Auth0 preset sets default namespace role_claim_path only when roles_claim is empty") {
        OIDCConfig cfg;
        cfg.provider_type = "auth0";
        cfg.domain = "mytenant";
        cfg.client_id = "a0-client";
        REQUIRE(OIDCProviderPresets::applyPreset(cfg));
        CHECK(cfg.issuer_url == "https://mytenant.auth0.com/");
        CHECK(cfg.username_claim == "email");
        CHECK(cfg.role_claim_path.empty());  // default roles_claim is "roles"
        CHECK(OIDCProviderPresets::validateProviderConfig(cfg).empty());

        OIDCConfig no_roles;
        no_roles.provider_type = "auth0";
        no_roles.domain = "mytenant";
        no_roles.client_id = "a0-client";
        no_roles.roles_claim.clear();
        REQUIRE(OIDCProviderPresets::applyPreset(no_roles));
        CHECK(no_roles.role_claim_path == "https://your-namespace/roles");
    }

    SECTION("Okta preset substitutes domain") {
        OIDCConfig cfg;
        cfg.provider_type = "okta";
        cfg.domain = "dev-12345";
        cfg.client_id = "ok-client";
        REQUIRE(OIDCProviderPresets::applyPreset(cfg));
        CHECK(cfg.issuer_url == "https://dev-12345.okta.com/oauth2/default");
        CHECK(cfg.username_claim == "preferred_username");
        CHECK(cfg.roles_claim == "roles");
        CHECK(cfg.groups_claim == "groups");
        CHECK(OIDCProviderPresets::validateProviderConfig(cfg).empty());
    }

    SECTION("GitHub preset sets legacy defaults") {
        OIDCConfig cfg;
        cfg.provider_type = "github";
        cfg.client_id = "gh-client";
        cfg.username_claim.clear();
        REQUIRE(OIDCProviderPresets::applyPreset(cfg));
        CHECK(cfg.issuer_url == "https://github.com");
        CHECK(cfg.username_claim == "login");
        CHECK(cfg.scopes == std::vector<std::string>{"read:user", "user:email"});
        CHECK(OIDCProviderPresets::validateProviderConfig(cfg).empty());
    }

    SECTION("getRequiredParameters covers every provider and alias") {
        CHECK(OIDCProviderPresets::getRequiredParameters("google").find("allowed-audiences") != std::string::npos);
        CHECK(OIDCProviderPresets::getRequiredParameters("azure").find("tenant-id") != std::string::npos);
        CHECK(OIDCProviderPresets::getRequiredParameters("keycloak").find("realm") != std::string::npos);
        CHECK(OIDCProviderPresets::getRequiredParameters("auth0").find("domain") != std::string::npos);
        CHECK(OIDCProviderPresets::getRequiredParameters("okta").find("domain") != std::string::npos);
        CHECK(OIDCProviderPresets::getRequiredParameters("github").find("client-id") != std::string::npos);
        CHECK(OIDCProviderPresets::getRequiredParameters("generic").find("Generic OIDC") != std::string::npos);
    }

    SECTION("validateProviderConfig reports missing issuer, unsubstituted placeholders, and missing client-id") {
        OIDCConfig empty_generic;
        CHECK(OIDCProviderPresets::validateProviderConfig(empty_generic).find("Generic OIDC") != std::string::npos);

        OIDCConfig empty_named;
        empty_named.provider_type = "okta";
        CHECK(OIDCProviderPresets::validateProviderConfig(empty_named).find("okta OIDC") != std::string::npos);

        OIDCConfig bad_tenant;
        bad_tenant.provider_type = "microsoft";
        bad_tenant.issuer_url = "https://login.microsoftonline.com/{tenant}/v2.0";
        bad_tenant.client_id = "cid";
        CHECK(OIDCProviderPresets::validateProviderConfig(bad_tenant).find("tenant-id") != std::string::npos);

        OIDCConfig bad_realm;
        bad_realm.provider_type = "keycloak";
        bad_realm.issuer_url = "https://auth.example.com/realms/{realm}";
        bad_realm.client_id = "cid";
        CHECK(OIDCProviderPresets::validateProviderConfig(bad_realm).find("realm") != std::string::npos);

        OIDCConfig no_client_id;
        no_client_id.provider_type = "okta";
        no_client_id.issuer_url = "https://dev.okta.com/oauth2/default";
        CHECK(OIDCProviderPresets::validateProviderConfig(no_client_id).find("client-id") != std::string::npos);

        OIDCConfig valid_generic;
        valid_generic.provider_type = "generic";
        valid_generic.issuer_url = "https://idp.example.com";
        CHECK(OIDCProviderPresets::validateProviderConfig(valid_generic).empty());
    }
}
