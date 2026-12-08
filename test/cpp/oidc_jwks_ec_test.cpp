#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <optional>
#include <string>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>

#include "oidc_jwks_manager.hpp"

using namespace flapi;

// EC keys in JWKS (ES256, ES384) next to RSA, and the algorithm allowlist.
//
// flAPI used to skip every JWK whose kty was not RSA, so an IdP signing with
// ECDSA (Keycloak, Okta, Auth0 and Entra all can) got every token refused.
// These tests use real OpenSSL keys and signatures; the end-to-end case
// against a real Keycloak is test/integration/test_oidc_keycloak_ec.py.
namespace {

std::string b64url(const std::string& raw) {
    std::string out = crow::utility::base64encode_urlsafe(raw, raw.size());
    while (!out.empty() && out.back() == '=') {
        out.pop_back();
    }
    return out;
}

std::string bnBytes(const BIGNUM* bn, int width) {
    std::string out(static_cast<std::size_t>(width), '\0');
    REQUIRE(BN_bn2binpad(bn, reinterpret_cast<unsigned char*>(out.data()), width) == width);
    return out;
}

struct Pkey {
    EVP_PKEY* p = nullptr;
    explicit Pkey(EVP_PKEY* k) : p(k) { REQUIRE(p != nullptr); }
    ~Pkey() { EVP_PKEY_free(p); }
    Pkey(const Pkey&) = delete;
    Pkey& operator=(const Pkey&) = delete;
};

std::string bnParam(EVP_PKEY* key, const char* name, int width) {
    BIGNUM* bn = nullptr;
    REQUIRE(EVP_PKEY_get_bn_param(key, name, &bn) == 1);
    std::string out = bnBytes(bn, width);
    BN_free(bn);
    return out;
}

std::string ecJwk(EVP_PKEY* key, const std::string& kid, const std::string& crv, int width,
                  const std::string& extra = "") {
    return R"({"kty":"EC","use":"sig","kid":")" + kid + R"(","crv":")" + crv +
           R"(","x":")" + b64url(bnParam(key, OSSL_PKEY_PARAM_EC_PUB_X, width)) +
           R"(","y":")" + b64url(bnParam(key, OSSL_PKEY_PARAM_EC_PUB_Y, width)) + "\"" + extra + "}";
}

std::string rsaJwk(EVP_PKEY* key, const std::string& kid, const std::string& extra = "") {
    BIGNUM* n = nullptr;
    BIGNUM* e = nullptr;
    REQUIRE(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_N, &n) == 1);
    REQUIRE(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_E, &e) == 1);
    std::string jwk = R"({"kty":"RSA","use":"sig","kid":")" + kid + R"(","n":")" +
                      b64url(bnBytes(n, BN_num_bytes(n))) + R"(","e":")" +
                      b64url(bnBytes(e, BN_num_bytes(e))) + "\"" + extra + "}";
    BN_free(n);
    BN_free(e);
    return jwk;
}

std::string jwks(const std::string& keys) { return R"({"keys":[)" + keys + "]}"; }

std::string signDer(EVP_PKEY* key, const EVP_MD* md, const std::string& input) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    REQUIRE(EVP_DigestSignInit(ctx, nullptr, md, nullptr, key) == 1);
    std::size_t len = 0;
    REQUIRE(EVP_DigestSign(ctx, nullptr, &len,
                           reinterpret_cast<const unsigned char*>(input.data()), input.size()) == 1);
    std::string sig(len, '\0');
    REQUIRE(EVP_DigestSign(ctx, reinterpret_cast<unsigned char*>(sig.data()), &len,
                           reinterpret_cast<const unsigned char*>(input.data()), input.size()) == 1);
    sig.resize(len);
    EVP_MD_CTX_free(ctx);
    return sig;
}

// DER ECDSA-Sig-Value -> the r||s form JWS carries.
std::string derToRaw(const std::string& der, int width) {
    const auto* p = reinterpret_cast<const unsigned char*>(der.data());
    ECDSA_SIG* sig = d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(der.size()));
    REQUIRE(sig != nullptr);
    std::string raw = bnBytes(ECDSA_SIG_get0_r(sig), width) + bnBytes(ECDSA_SIG_get0_s(sig), width);
    ECDSA_SIG_free(sig);
    return raw;
}

std::shared_ptr<const JWKSKey> onlyKey(const std::string& document) {
    auto keys = OIDCJWKSManager::ParseJWKS(document);
    REQUIRE(keys.has_value());
    REQUIRE(keys->size() == 1);
    return keys->front();
}

std::size_t keyCount(const std::string& document) {
    auto keys = OIDCJWKSManager::ParseJWKS(document);
    REQUIRE(keys.has_value());
    return keys->size();
}

const std::string kInput = "eyJhbGciOiJFUzI1NiJ9.eyJzdWIiOiJhbGljZSJ9";

}  // namespace

TEST_CASE("the JWS algorithm allowlist is explicit", "[oidc][jwks][security]") {
    CHECK(AcceptedJwsAlgorithmsList() == "RS256, RS384, RS512, ES256, ES384");
    for (const char* alg : {"RS256", "RS384", "RS512", "ES256", "ES384"}) {
        CHECK(ParseAcceptedJwsAlgorithm(alg).has_value());
    }
    for (const char* alg : {"none", "None", "NONE", "", "HS256", "HS384", "HS512", "PS256",
                            "ES512", "es256", "RS256 ", "EdDSA"}) {
        INFO(alg);
        CHECK_FALSE(ParseAcceptedJwsAlgorithm(alg).has_value());
    }
}

TEST_CASE("an ES256 signature from a P-256 JWK verifies", "[oidc][jwks][ec]") {
    Pkey signer(EVP_EC_gen("P-256"));
    auto key = onlyKey(jwks(ecJwk(signer.p, "ec1", "P-256", 32)));
    CHECK(key->kty == "EC");
    CHECK(key->crv == "P-256");
    CHECK(key->algorithmMismatch(JwsAlgorithm::ES256).empty());

    const std::string raw = derToRaw(signDer(signer.p, EVP_sha256(), kInput), 32);
    CHECK(VerifyJwsSignature(JwsAlgorithm::ES256, *key, kInput, raw));

    SECTION("a changed input does not verify") {
        CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::ES256, *key, kInput + "x", raw));
    }
    SECTION("a flipped signature bit does not verify") {
        std::string bad = raw;
        bad[10] ^= 0x01;
        CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::ES256, *key, kInput, bad));
    }
    SECTION("the DER encoding of the same signature is refused") {
        CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::ES256, *key, kInput,
                                       signDer(signer.p, EVP_sha256(), kInput)));
    }
    SECTION("a truncated or padded r||s is refused") {
        CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::ES256, *key, kInput, raw.substr(0, 63)));
        CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::ES256, *key, kInput, raw + '\0'));
        CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::ES256, *key, kInput, ""));
    }
    SECTION("an all-zero signature is refused") {
        CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::ES256, *key, kInput, std::string(64, '\0')));
    }
    SECTION("another P-256 key's signature is refused") {
        Pkey stranger(EVP_EC_gen("P-256"));
        CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::ES256, *key, kInput,
                                       derToRaw(signDer(stranger.p, EVP_sha256(), kInput), 32)));
    }
}

TEST_CASE("an ES384 signature from a P-384 JWK verifies", "[oidc][jwks][ec]") {
    Pkey signer(EVP_EC_gen("P-384"));
    auto key = onlyKey(jwks(ecJwk(signer.p, "ec384", "P-384", 48, R"(,"alg":"ES384")")));
    CHECK(key->crv == "P-384");
    const std::string raw = derToRaw(signDer(signer.p, EVP_sha384(), kInput), 48);
    CHECK(VerifyJwsSignature(JwsAlgorithm::ES384, *key, kInput, raw));
    CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::ES384, *key, kInput + "x", raw));
}

TEST_CASE("an algorithm that does not fit the key is refused", "[oidc][jwks][security]") {
    Pkey p256(EVP_EC_gen("P-256"));
    Pkey p384(EVP_EC_gen("P-384"));
    Pkey rsa(EVP_RSA_gen(2048));
    auto ec256 = onlyKey(jwks(ecJwk(p256.p, "a", "P-256", 32)));
    auto ec384 = onlyKey(jwks(ecJwk(p384.p, "b", "P-384", 48)));
    auto rsakey = onlyKey(jwks(rsaJwk(rsa.p, "c")));

    CHECK(ec256->algorithmMismatch(JwsAlgorithm::ES384) == "ES384 needs curve P-384");
    CHECK(ec384->algorithmMismatch(JwsAlgorithm::ES256) == "ES256 needs curve P-256");
    CHECK(ec256->algorithmMismatch(JwsAlgorithm::RS256) == "RS256 needs an RSA key");
    CHECK(rsakey->algorithmMismatch(JwsAlgorithm::ES256) == "ES256 needs an EC key");
    CHECK(rsakey->algorithmMismatch(JwsAlgorithm::RS512).empty());

    // VerifyJwsSignature re-checks: a P-384 signature over a P-256 key fails
    // even when the caller forgot the mismatch check.
    const std::string raw384 = derToRaw(signDer(p384.p, EVP_sha384(), kInput), 48);
    CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::ES384, *ec256, kInput, raw384));
    const std::string rsa_sig = signDer(rsa.p, EVP_sha256(), kInput);
    CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::ES256, *rsakey, kInput, rsa_sig));
}

TEST_CASE("a JWK that declares its alg takes only that alg", "[oidc][jwks][security]") {
    Pkey rsa(EVP_RSA_gen(2048));
    auto key = onlyKey(jwks(rsaJwk(rsa.p, "r", R"(,"alg":"RS256")")));
    CHECK(key->algorithmMismatch(JwsAlgorithm::RS256).empty());
    CHECK(key->algorithmMismatch(JwsAlgorithm::RS384) == "the key is for RS256 only");
    CHECK(key->describe() == "kty RSA, alg RS256");
}

TEST_CASE("RSA JWKs still verify RS256/384/512", "[oidc][jwks]") {
    Pkey rsa(EVP_RSA_gen(2048));
    auto key = onlyKey(jwks(rsaJwk(rsa.p, "r")));
    CHECK(VerifyJwsSignature(JwsAlgorithm::RS256, *key, kInput, signDer(rsa.p, EVP_sha256(), kInput)));
    CHECK(VerifyJwsSignature(JwsAlgorithm::RS384, *key, kInput, signDer(rsa.p, EVP_sha384(), kInput)));
    CHECK(VerifyJwsSignature(JwsAlgorithm::RS512, *key, kInput, signDer(rsa.p, EVP_sha512(), kInput)));
    CHECK_FALSE(VerifyJwsSignature(JwsAlgorithm::RS256, *key, kInput, signDer(rsa.p, EVP_sha384(), kInput)));
}

TEST_CASE("unusable JWKs are skipped, usable ones next to them are kept", "[oidc][jwks][security]") {
    Pkey p256(EVP_EC_gen("P-256"));
    Pkey p521(EVP_EC_gen("P-521"));
    const std::string good = ecJwk(p256.p, "good", "P-256", 32);
    const std::string x = b64url(bnParam(p256.p, OSSL_PKEY_PARAM_EC_PUB_X, 32));
    std::string y_raw = bnParam(p256.p, OSSL_PKEY_PARAM_EC_PUB_Y, 32);
    y_raw[31] ^= 0x01;  // (x, y') is not on the curve

    SECTION("a point that is not on the curve") {
        CHECK(keyCount(jwks(R"({"kty":"EC","kid":"off","crv":"P-256","x":")" + x +
                            R"(","y":")" + b64url(y_raw) + R"("},)" + good)) == 1);
    }
    SECTION("coordinates of the wrong length") {
        CHECK(keyCount(jwks(R"({"kty":"EC","kid":"short","crv":"P-256","x":")" + x +
                            R"(","y":")" + b64url(y_raw.substr(1)) + R"("},)" + good)) == 1);
    }
    SECTION("a P-256 point labelled P-384") {
        CHECK(keyCount(jwks(ecJwk(p256.p, "lie", "P-384", 32) + "," + good)) == 1);
    }
    SECTION("an unsupported curve") {
        CHECK(keyCount(jwks(ecJwk(p521.p, "p521", "P-521", 66) + "," + good)) == 1);
    }
    SECTION("an encryption key") {
        std::string enc = ecJwk(p256.p, "enc", "P-256", 32);
        enc.replace(enc.find(R"("use":"sig")"), 11, R"("use":"enc")");
        CHECK(keyCount(jwks(enc + "," + good)) == 1);
    }
    SECTION("a symmetric key") {
        CHECK(keyCount(jwks(R"({"kty":"oct","kid":"hmac","k":"c2VjcmV0"},)" + good)) == 1);
    }
    SECTION("missing or non-string members") {
        CHECK(keyCount(jwks(R"({"kty":"EC","kid":"nox","crv":"P-256"},)"
                            R"({"kty":"EC","kid":7,"crv":"P-256"},)"
                            R"({"kty":"EC","kid":"numx","crv":"P-256","x":1,"y":2},)"
                            R"("not an object",)" + good)) == 1);
    }
}

TEST_CASE("a document that is not a JWKS is refused", "[oidc][jwks]") {
    CHECK_FALSE(OIDCJWKSManager::ParseJWKS("").has_value());
    CHECK_FALSE(OIDCJWKSManager::ParseJWKS("[]").has_value());
    CHECK_FALSE(OIDCJWKSManager::ParseJWKS(R"({"keys":{}})").has_value());
    CHECK_FALSE(OIDCJWKSManager::ParseJWKS(R"({"nokeys":[]})").has_value());
    auto empty = OIDCJWKSManager::ParseJWKS(R"({"keys":[]})");
    REQUIRE(empty.has_value());
    CHECK(empty->empty());
}

TEST_CASE("RSA and EC keys sharing a kid: the key that fits the alg is chosen", "[oidc][jwks][security]") {
    // RFC 7517 4.5 lets keys of different types share a kid. Both orders.
    Pkey rsa(EVP_RSA_gen(2048));
    Pkey p256(EVP_EC_gen("P-256"));
    const std::string rsa_jwk = rsaJwk(rsa.p, "shared");
    const std::string ec_jwk = ecJwk(p256.p, "shared", "P-256", 32);
    for (const auto& document : {jwks(rsa_jwk + "," + ec_jwk), jwks(ec_jwk + "," + rsa_jwk)}) {
        INFO(document.substr(0, 40));
        auto keys = OIDCJWKSManager::ParseJWKS(document);
        REQUIRE(keys.has_value());
        REQUIRE(keys->size() == 2);

        auto es = OIDCJWKSManager::SelectKey(*keys, "shared", JwsAlgorithm::ES256);
        REQUIRE(es.status == OIDCJWKSManager::KeyLookup::Status::Found);
        CHECK(es.key->kty == "EC");
        CHECK(VerifyJwsSignature(JwsAlgorithm::ES256, *es.key, kInput,
                                 derToRaw(signDer(p256.p, EVP_sha256(), kInput), 32)));

        auto rs = OIDCJWKSManager::SelectKey(*keys, "shared", JwsAlgorithm::RS256);
        REQUIRE(rs.status == OIDCJWKSManager::KeyLookup::Status::Found);
        CHECK(rs.key->kty == "RSA");
        CHECK(VerifyJwsSignature(JwsAlgorithm::RS256, *rs.key, kInput, signDer(rsa.p, EVP_sha256(), kInput)));

        auto es384 = OIDCJWKSManager::SelectKey(*keys, "shared", JwsAlgorithm::ES384);
        CHECK(es384.status == OIDCJWKSManager::KeyLookup::Status::Mismatch);
        CHECK(es384.key == nullptr);
        CHECK(es384.problem.rfind("JWT alg 'ES384' does not match JWKS key 'shared' (", 0) == 0);
    }
}

TEST_CASE("two keys that fit the same kid and alg are refused, not guessed", "[oidc][jwks][security]") {
    Pkey a(EVP_EC_gen("P-256"));
    Pkey b(EVP_EC_gen("P-256"));
    auto keys = OIDCJWKSManager::ParseJWKS(jwks(ecJwk(a.p, "dup", "P-256", 32) + "," +
                                                ecJwk(b.p, "dup", "P-256", 32)));
    REQUIRE(keys.has_value());
    auto lookup = OIDCJWKSManager::SelectKey(*keys, "dup", JwsAlgorithm::ES256);
    CHECK(lookup.status == OIDCJWKSManager::KeyLookup::Status::Ambiguous);
    CHECK(lookup.key == nullptr);
    CHECK(lookup.problem ==
          "JWKS has 2 keys with kid 'dup' that fit ES256; refusing the token rather than guessing");

    auto missing = OIDCJWKSManager::SelectKey(*keys, "nope", JwsAlgorithm::ES256);
    CHECK(missing.status == OIDCJWKSManager::KeyLookup::Status::NotFound);
    CHECK(missing.problem.rfind("Key not found in JWKS: 'nope'", 0) == 0);
}

TEST_CASE("only canonical unpadded base64url passes", "[oidc][jwks][security]") {
    CHECK(IsCanonicalBase64Url("AAAA"));
    CHECK(IsCanonicalBase64Url("AA"));    // 1 byte, unused bits zero
    CHECK(IsCanonicalBase64Url("AAE"));   // 2 bytes, unused bits zero
    CHECK(IsCanonicalBase64Url("-_-_"));
    CHECK_FALSE(IsCanonicalBase64Url(""));
    CHECK_FALSE(IsCanonicalBase64Url("A"));      // length 1 mod 4
    CHECK_FALSE(IsCanonicalBase64Url("AB"));     // unused bits set
    CHECK_FALSE(IsCanonicalBase64Url("AAB"));    // unused bits set
    CHECK_FALSE(IsCanonicalBase64Url("AA=="));   // padding
    CHECK_FALSE(IsCanonicalBase64Url("AA+/"));   // standard alphabet
    CHECK_FALSE(IsCanonicalBase64Url("AA A"));
    CHECK_FALSE(IsCanonicalBase64Url(std::string("AA\0A", 4)));

    // Every real signature length round-trips: 64 (ES256), 96 (ES384), 256 (RS256).
    for (std::size_t n : {64u, 96u, 256u, 1u, 2u}) {
        std::string raw(n, '\xff');
        CHECK(IsCanonicalBase64Url(b64url(raw)));
    }
}
