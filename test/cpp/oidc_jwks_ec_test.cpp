#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>

#include "oidc_auth_handler.hpp"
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

namespace {

class CountingJwksServer {
public:
    explicit CountingJwksServer(std::string jwks_body) : body_(std::move(jwks_body)) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        int opt = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_fd_, 64) == 0);

        socklen_t len = sizeof(addr);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);

        thread_ = std::thread([this]() { serveLoop(); });
    }

    ~CountingJwksServer() {
        stop_ = true;
        if (listen_fd_ >= 0) {
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    std::string url() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/jwks";
    }

    int fetches() const {
        return fetches_.load();
    }

    void setBody(std::string new_body) {
        std::lock_guard<std::mutex> lock(body_mu_);
        body_ = std::move(new_body);
    }

private:
    void serveLoop() {
        while (!stop_) {
            sockaddr_in client{};
            socklen_t len = sizeof(client);
            int fd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&client), &len);
            if (fd < 0) {
                break;
            }
            char buf[2048];
            ::recv(fd, buf, sizeof(buf), 0);
            fetches_.fetch_add(1);
            std::string body_copy;
            {
                std::lock_guard<std::mutex> lock(body_mu_);
                body_copy = body_;
            }
            std::string resp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: " + std::to_string(body_copy.size()) + "\r\n"
                "Connection: close\r\n\r\n" + body_copy;
            ::send(fd, resp.data(), resp.size(), 0);
            ::close(fd);
        }
    }

    int listen_fd_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> fetches_{0};
    std::mutex body_mu_;
    std::string body_;
    std::thread thread_;
};

std::string signEs256Jwt(EVP_PKEY* key, const std::string& header_json,
                         const std::string& payload_json) {
    const std::string signing_input = b64url(header_json) + "." + b64url(payload_json);
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1);
    size_t sig_len = 0;
    REQUIRE(EVP_DigestSign(ctx, nullptr, &sig_len,
                           reinterpret_cast<const unsigned char*>(signing_input.data()),
                           signing_input.size()) == 1);
    std::vector<unsigned char> der(sig_len);
    REQUIRE(EVP_DigestSign(ctx, der.data(), &sig_len,
                           reinterpret_cast<const unsigned char*>(signing_input.data()),
                           signing_input.size()) == 1);
    EVP_MD_CTX_free(ctx);

    const unsigned char* p = der.data();
    ECDSA_SIG* sig = d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(sig_len));
    REQUIRE(sig != nullptr);
    const BIGNUM* r = nullptr;
    const BIGNUM* s = nullptr;
    ECDSA_SIG_get0(sig, &r, &s);
    std::string raw(64, '\0');
    REQUIRE(BN_bn2binpad(r, reinterpret_cast<unsigned char*>(raw.data()), 32) == 32);
    REQUIRE(BN_bn2binpad(s, reinterpret_cast<unsigned char*>(raw.data() + 32), 32) == 32);
    ECDSA_SIG_free(sig);
    return signing_input + "." + b64url(raw);
}

}  // namespace

TEST_CASE("unknown kid refreshes JWKS once per cooldown window across concurrent and sequential calls",
          "[oidc][jwks][cooldown][hardening]") {
    Pkey k1(EVP_EC_gen("P-256"));
    CountingJwksServer server(jwks(ecJwk(k1.p, "known-1", "P-256", 32)));
    OIDCJWKSManager mgr;

    constexpr int kThreads = 20;
    std::barrier start(kThreads);
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&]() {
            start.arrive_and_wait();
            auto res = mgr.getKey("unknown-kid", JwsAlgorithm::ES256, server.url());
            CHECK(res.status == OIDCJWKSManager::KeyLookup::Status::NotFound);
        });
    }
    for (auto& t : threads) {
        t.join();
    }

    // Immediate sequential retries for other unknown kids must also respect the cooldown.
    for (int i = 0; i < 5; ++i) {
        auto res = mgr.getKey("unknown-kid-" + std::to_string(i), JwsAlgorithm::ES256, server.url());
        CHECK(res.status == OIDCJWKSManager::KeyLookup::Status::NotFound);
    }

    REQUIRE(server.fetches() == 1);
}

TEST_CASE("OIDCAuthHandler normalizes issuer trailing slash and resolves dotted flat roles-claim",
          "[oidc][claims][hardening]") {
    Pkey k1(EVP_EC_gen("P-256"));
    CountingJwksServer server(jwks(ecJwk(k1.p, "k1", "P-256", 32)));

    auto cache = std::make_shared<OIDCIssuerCache>(24);
    OIDCProviderMetadata meta;
    meta.issuer = "https://tenant.auth0.com/";
    meta.jwks_uri = server.url();
    cache->metadata = meta;

    OIDCAuthHandler::Config cfg;
    cfg.issuer_url = "https://tenant.auth0.com";  // no trailing slash
    cfg.client_id = "my-client";
    cfg.roles_claim = "https://app.example.com/roles";
    cfg.verify_expiration = false;

    OIDCAuthHandler handler(cfg, cache);

    const std::string hdr = R"({"alg":"ES256","typ":"JWT","kid":"k1"})";
    const std::string payload =
        R"({"iss":"https://tenant.auth0.com/","sub":"auth0|123","aud":"my-client",)"
        R"("https://app.example.com/roles":["admin","writer"]})";
    const std::string token = signEs256Jwt(k1.p, hdr, payload);

    auto claims = handler.validateToken(token);
    REQUIRE(claims.has_value());
    REQUIRE(claims->subject == "auth0|123");
    REQUIRE(claims->roles == std::vector<std::string>{"admin", "writer"});
}

TEST_CASE("JWKS miss cooldown preserves Status::Mismatch diagnostics and resets on clearCache",
          "[oidc][jwks][cooldown][hardening]") {
    Pkey k1(EVP_EC_gen("P-256"));
    CountingJwksServer server(jwks(ecJwk(k1.p, "ec-1", "P-256", 32)));
    OIDCJWKSManager mgr;

    // Trigger an unknown-kid miss to activate the cooldown window.
    auto miss = mgr.getKey("missing-kid", JwsAlgorithm::ES256, server.url());
    REQUIRE(miss.status == OIDCJWKSManager::KeyLookup::Status::NotFound);
    REQUIRE(server.fetches() == 1);

    // Asking for a cached key with the wrong algorithm must still return Mismatch
    // with its accurate diagnostic message rather than "miss cooldown active".
    auto mismatch = mgr.getKey("ec-1", JwsAlgorithm::RS256, server.url());
    REQUIRE(mismatch.status == OIDCJWKSManager::KeyLookup::Status::Mismatch);
    REQUIRE(mismatch.problem.find("does not match JWKS key 'ec-1'") != std::string::npos);
    REQUIRE(server.fetches() == 1);

    // Clearing the cache also clears the miss cooldown so a new fetch can run immediately.
    mgr.clearCache(server.url());
    auto after_clear = mgr.getKey("missing-kid-2", JwsAlgorithm::ES256, server.url());
    REQUIRE(after_clear.status == OIDCJWKSManager::KeyLookup::Status::NotFound);
    REQUIRE(server.fetches() == 2);
}

TEST_CASE("OIDCAuthHandler validates nbf, rejects future iat, rejects empty sub, and falls back on empty username-claim (AS-03, AS-05)",
          "[oidc][security][claims]") {
    Pkey k1(EVP_EC_gen("P-256"));
    CountingJwksServer server(jwks(ecJwk(k1.p, "k1", "P-256", 32)));

    auto cache = std::make_shared<OIDCIssuerCache>(24);
    OIDCProviderMetadata meta;
    meta.issuer = "https://issuer.example.com";
    meta.jwks_uri = server.url();
    cache->metadata = meta;

    OIDCAuthHandler::Config cfg;
    cfg.issuer_url = "https://issuer.example.com";
    cfg.client_id = "my-client";
    cfg.username_claim = "preferred_username";
    cfg.verify_expiration = true;
    cfg.clock_skew_seconds = 300;

    OIDCAuthHandler handler(cfg, cache);

    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string hdr = R"({"alg":"ES256","typ":"JWT","kid":"k1"})";

    SECTION("nbf far in the future is rejected") {
        const std::string payload =
            R"({"iss":"https://issuer.example.com","sub":"user-1","aud":"my-client",)"
            R"("nbf":)" + std::to_string(now + 3600) +
            R"(,"iat":)" + std::to_string(now) +
            R"(,"exp":)" + std::to_string(now + 7200) + "}";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, payload)).has_value());
    }

    SECTION("nbf within clock skew is accepted") {
        const std::string payload =
            R"({"iss":"https://issuer.example.com","sub":"user-1","aud":"my-client",)"
            R"("nbf":)" + std::to_string(now + 60) +
            R"(,"iat":)" + std::to_string(now) +
            R"(,"exp":)" + std::to_string(now + 7200) + "}";
        CHECK(handler.validateToken(signEs256Jwt(k1.p, hdr, payload)).has_value());
    }

    SECTION("iat far in the future is rejected") {
        const std::string payload =
            R"({"iss":"https://issuer.example.com","sub":"user-1","aud":"my-client",)"
            R"("iat":)" + std::to_string(now + 3600) +
            R"(,"exp":)" + std::to_string(now + 7200) + "}";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, payload)).has_value());
    }

    SECTION("empty sub is rejected") {
        const std::string payload =
            R"({"iss":"https://issuer.example.com","sub":"","aud":"my-client",)"
            R"("iat":)" + std::to_string(now) +
            R"(,"exp":)" + std::to_string(now + 3600) + "}";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, payload)).has_value());
    }

    SECTION("present-but-empty username-claim falls back to non-empty sub") {
        const std::string payload =
            R"({"iss":"https://issuer.example.com","sub":"user-42","preferred_username":"",)"
            R"("aud":"my-client","iat":)" + std::to_string(now) +
            R"(,"exp":)" + std::to_string(now + 3600) + "}";
        auto claims = handler.validateToken(signEs256Jwt(k1.p, hdr, payload));
        REQUIRE(claims.has_value());
        CHECK(claims->username == "user-42");
    }
}

TEST_CASE("OIDCJWKSManager::getKey preserves Status::Mismatch when refresh fails (AS-07)",
          "[oidc][jwks][hardening]") {
    Pkey k1(EVP_EC_gen("P-256"));
    auto server = std::make_unique<CountingJwksServer>(jwks(ecJwk(k1.p, "ec-1", "P-256", 32)));
    const std::string jwks_url = server->url();

    OIDCJWKSManager mgr;
    mgr.setMissCooldown(std::chrono::milliseconds(0));

    // Populate the cache with EC key "ec-1".
    REQUIRE(mgr.refreshJWKS(jwks_url));

    // Shut down the server so the subsequent refresh attempt fails.
    server.reset();

    auto res = mgr.getKey("ec-1", JwsAlgorithm::RS256, jwks_url);
    REQUIRE(res.status == OIDCJWKSManager::KeyLookup::Status::Mismatch);
    REQUIRE(res.problem.find("does not match JWKS key 'ec-1'") != std::string::npos);
}

TEST_CASE("OIDCAuthHandler::getClientCredentialsToken percent-encodes form parameters (AS-10)",
          "[oidc][security]") {
    std::string captured_body;
    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listen_fd >= 0);
    int yes = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    REQUIRE(::listen(listen_fd, 4) == 0);
    socklen_t len = sizeof(addr);
    REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const std::string base_url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port));

    std::thread srv([&]() {
        for (int i = 0; i < 4; ++i) {
            int conn = ::accept(listen_fd, nullptr, nullptr);
            if (conn < 0) break;
            char buf[4096];
            std::string req;
            ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
            if (n > 0) req.assign(buf, static_cast<std::size_t>(n));
            if (req.rfind("GET /.well-known/openid-configuration", 0) == 0) {
                const std::string body =
                    R"({"issuer":")" + base_url + R"(","jwks_uri":")" + base_url +
                    R"(/jwks","token_endpoint":")" + base_url + R"(/token"})";
                const std::string resp =
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n"
                    "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
                (void)::send(conn, resp.data(), resp.size(), 0);
            } else {
                const auto header_end = req.find("\r\n\r\n");
                if (header_end != std::string::npos && req.rfind("POST ", 0) == 0) {
                    captured_body = req.substr(header_end + 4);
                    const std::string body = R"({"access_token":"tok123","token_type":"Bearer","expires_in":60})";
                    const std::string resp =
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n"
                        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
                    (void)::send(conn, resp.data(), resp.size(), 0);
                }
            }
            ::close(conn);
        }
    });

    auto cache = std::make_shared<OIDCIssuerCache>(24);
    OIDCProviderMetadata meta;
    meta.issuer = base_url;
    meta.token_endpoint = base_url + "/token";
    cache->metadata = meta;

    OIDCAuthHandler::Config cfg;
    cfg.issuer_url = base_url;
    cfg.client_id = "id&extra=1";
    cfg.client_secret = "sec+ret=a&b";
    cfg.enable_client_credentials = true;
    cfg.scopes = {"read:data", "admin&scope=evil"};

    OIDCAuthHandler handler(cfg, cache);
    auto tok = handler.getClientCredentialsToken();
    ::shutdown(listen_fd, SHUT_RDWR);
    ::close(listen_fd);
    srv.join();

    REQUIRE(tok.has_value());
    CHECK(captured_body.find("client_id=id%26extra%3D1") != std::string::npos);
    CHECK(captured_body.find("client_secret=sec%2Bret%3Da%26b") != std::string::npos);
    CHECK(captured_body.find("admin%26scope%3Devil") != std::string::npos);
    CHECK(captured_body.find("&extra=1") == std::string::npos);
    CHECK(captured_body.find("&scope=evil") == std::string::npos);
}

TEST_CASE("OIDCAuthHandler validates error branches, metadata, claims, and client credentials errors",
          "[oidc][claims][hardening]") {
    Pkey k1(EVP_EC_gen("P-256"));
    CountingJwksServer server(jwks(ecJwk(k1.p, "k1", "P-256", 32)));

    auto cache = std::make_shared<OIDCIssuerCache>(24);
    OIDCProviderMetadata meta;
    meta.issuer = "https://issuer.example.com";
    meta.jwks_uri = server.url();
    cache->metadata = meta;

    OIDCAuthHandler::Config cfg;
    cfg.issuer_url = "https://issuer.example.com";
    cfg.client_id = "my-client";
    cfg.role_claim_path = "realm_access.roles";
    cfg.verify_expiration = true;
    cfg.clock_skew_seconds = 60;

    std::vector<std::string> errors;
    OIDCAuthHandler handler(cfg, cache);
    handler.setErrorCallback([&](const std::string& msg) { errors.push_back(msg); });

    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string hdr = R"({"alg":"ES256","typ":"JWT","kid":"k1"})";

    SECTION("accepts Bearer prefix and extracts email, email_verified, name, jti, nested roles, and single-string groups") {
        const std::string payload =
            R"({"iss":"https://issuer.example.com","sub":"u1","aud":["other","my-client"],)"
            R"("email":"u1@example.com","email_verified":true,"name":"Alice Smith","jti":"jti-9",)"
            R"("realm_access":{"roles":["admin",123,"viewer"]},"groups":"eng",)"
            R"("iat":)" + std::to_string(now) +
            R"(,"exp":)" + std::to_string(now + 600) + "}";
        const std::string token = "Bearer " + signEs256Jwt(k1.p, hdr, payload);
        auto claims = handler.validateToken(token);
        REQUIRE(claims.has_value());
        CHECK(claims->subject == "u1");
        CHECK(claims->email == "u1@example.com");
        CHECK(claims->email_verified);
        CHECK(claims->name == "Alice Smith");
        CHECK(claims->jti == "jti-9");
        CHECK(claims->roles == std::vector<std::string>{"admin", "viewer"});
        CHECK(claims->groups == std::vector<std::string>{"eng"});
        CHECK(handler.refreshJWKS());
    }

    SECTION("rejects malformed header, disallowed alg, missing kid, non-canonical sig, and bad signature") {
        CHECK_FALSE(handler.validateToken("not-a-jwt").has_value());
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, R"({"typ":"JWT","kid":"k1"})", R"({})")).has_value());
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, R"({"alg":"none","kid":"k1"})", R"({})")).has_value());
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, R"({"alg":"HS256","kid":"k1"})", R"({})")).has_value());
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, R"({"alg":"ES256"})", R"({})")).has_value());

        // Non-canonical padded signature
        const std::string good_tok = signEs256Jwt(k1.p, hdr, R"({"iss":"https://issuer.example.com","sub":"u1"})");
        CHECK_FALSE(handler.validateToken(good_tok + "=").has_value());

        // Flipped payload breaks signature
        const std::string bad_sig_tok = good_tok.substr(0, good_tok.rfind('.') + 1) + b64url(std::string(64, '\x55'));
        CHECK_FALSE(handler.validateToken(bad_sig_tok).has_value());
        CHECK_FALSE(errors.empty());
    }

    SECTION("rejects missing/mismatched iss, bad aud, missing/expired/invalid exp/nbf/iat") {
        const std::string no_iss = R"({"sub":"u1","aud":"my-client","exp":)" + std::to_string(now + 600) + "}";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, no_iss)).has_value());

        const std::string wrong_iss =
            R"({"iss":"https://evil.example","sub":"u1","aud":"my-client","exp":)" + std::to_string(now + 600) + "}";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, wrong_iss)).has_value());

        const std::string wrong_aud =
            R"({"iss":"https://issuer.example.com","sub":"u1","aud":"other","exp":)" + std::to_string(now + 600) + "}";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, wrong_aud)).has_value());

        const std::string no_exp = R"({"iss":"https://issuer.example.com","sub":"u1","aud":"my-client"})";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, no_exp)).has_value());

        const std::string str_exp =
            R"({"iss":"https://issuer.example.com","sub":"u1","aud":"my-client","exp":"soon"})";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, str_exp)).has_value());

        const std::string neg_exp =
            R"({"iss":"https://issuer.example.com","sub":"u1","aud":"my-client","exp":-5})";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, neg_exp)).has_value());

        const std::string expired =
            R"({"iss":"https://issuer.example.com","sub":"u1","aud":"my-client","exp":)" + std::to_string(now - 600) + "}";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, expired)).has_value());

        const std::string bad_nbf =
            R"({"iss":"https://issuer.example.com","sub":"u1","aud":"my-client","nbf":"bad","exp":)" +
            std::to_string(now + 600) + "}";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, bad_nbf)).has_value());

        const std::string bad_iat =
            R"({"iss":"https://issuer.example.com","sub":"u1","aud":"my-client","iat":"bad","exp":)" +
            std::to_string(now + 600) + "}";
        CHECK_FALSE(handler.validateToken(signEs256Jwt(k1.p, hdr, bad_iat)).has_value());

        // email_verified: false & missing sub & non-object nested role_claim_path
        const std::string ev_false =
            R"({"iss":"https://issuer.example.com","sub":"u1","aud":"my-client",)"
            R"("email_verified":false,"realm_access":"flat","groups":42,"exp":)" +
            std::to_string(now + 600) + "}";
        auto claims = handler.validateToken(signEs256Jwt(k1.p, hdr, ev_false));
        REQUIRE(claims.has_value());
        CHECK_FALSE(claims->email_verified);
        CHECK(claims->roles.empty());
        CHECK(claims->groups.empty());
    }

    SECTION("validateToken fails cleanly when discovery metadata is unavailable") {
        OIDCAuthHandler::Config unreachable;
        unreachable.issuer_url = "http://127.0.0.1:9/no-discovery";
        OIDCAuthHandler h(unreachable);
        const std::string tok = signEs256Jwt(k1.p, hdr, R"({"iss":"http://127.0.0.1:9/no-discovery","sub":"u1"})");
        CHECK_FALSE(h.validateToken(tok).has_value());
        CHECK_FALSE(h.refreshJWKS());
    }

    SECTION("getClientCredentialsToken and refreshAccessToken error paths") {
        OIDCAuthHandler::Config cc_cfg;
        cc_cfg.issuer_url = "http://127.0.0.1:9/no-discovery";
        OIDCAuthHandler h(cc_cfg);
        // Missing client credentials
        CHECK_FALSE(h.getClientCredentialsToken().has_value());
        // Empty refresh token
        CHECK_FALSE(h.refreshAccessToken("").has_value());
        // Refresh tokens disabled
        CHECK_FALSE(h.refreshAccessToken("rt-123").has_value());

        cc_cfg.client_id = "cid";
        cc_cfg.client_secret = "csec";
        cc_cfg.enable_client_credentials = false;
        cc_cfg.enable_refresh_tokens = true;
        OIDCAuthHandler h2(cc_cfg);
        CHECK_FALSE(h2.getClientCredentialsToken().has_value());
        CHECK_FALSE(h2.refreshAccessToken("rt-123").has_value());

        // Enabled but missing token_endpoint in metadata
        cc_cfg.enable_client_credentials = true;
        OIDCAuthHandler h3(cc_cfg, cache);  // cache->metadata.token_endpoint is empty
        CHECK_FALSE(h3.getClientCredentialsToken().has_value());
    }

    SECTION("validateAudience passes when neither allowed_audiences nor client_id is set") {
        OIDCAuthHandler::Config open_cfg;
        open_cfg.issuer_url = "https://issuer.example.com";
        OIDCAuthHandler h(open_cfg, cache);
        OIDCTokenClaims c;
        CHECK(h.validateAudience(c));
    }

    SECTION("isTokenNotYetValid returns false when not_before is unset") {
        OIDCTokenClaims c;
        CHECK_FALSE(handler.isTokenNotYetValid(c));
    }
}
