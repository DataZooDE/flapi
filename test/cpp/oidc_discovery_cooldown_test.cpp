#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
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

#include "oidc_auth_handler.hpp"

using namespace flapi;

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

std::string ecJwk(EVP_PKEY* key, const std::string& kid) {
    return R"({"kty":"EC","use":"sig","kid":")" + kid + R"(","crv":"P-256","x":")" +
           b64url(bnParam(key, OSSL_PKEY_PARAM_EC_PUB_X, 32)) + R"(","y":")" +
           b64url(bnParam(key, OSSL_PKEY_PARAM_EC_PUB_Y, 32)) + R"("})";
}

std::string signEs256Jwt(EVP_PKEY* key, const std::string& header_json,
                         const std::string& payload_json) {
    const std::string signing_input = b64url(header_json) + "." + b64url(payload_json);
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    REQUIRE(ctx != nullptr);
    REQUIRE(EVP_DigestSignInit(ctx, nullptr, EVP_sha256(), nullptr, key) == 1);
    std::size_t der_len = 0;
    REQUIRE(EVP_DigestSign(ctx, nullptr, &der_len,
                           reinterpret_cast<const unsigned char*>(signing_input.data()),
                           signing_input.size()) == 1);
    std::string der(der_len, '\0');
    REQUIRE(EVP_DigestSign(ctx, reinterpret_cast<unsigned char*>(der.data()), &der_len,
                           reinterpret_cast<const unsigned char*>(signing_input.data()),
                           signing_input.size()) == 1);
    der.resize(der_len);
    EVP_MD_CTX_free(ctx);

    const auto* p = reinterpret_cast<const unsigned char*>(der.data());
    ECDSA_SIG* sig = d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(der.size()));
    REQUIRE(sig != nullptr);
    std::string raw = bnBytes(ECDSA_SIG_get0_r(sig), 32) + bnBytes(ECDSA_SIG_get0_s(sig), 32);
    ECDSA_SIG_free(sig);
    return signing_input + "." + b64url(raw);
}

class CountingOidcServer {
public:
    explicit CountingOidcServer(std::string jwks_body) : jwks_body_(std::move(jwks_body)) {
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

    ~CountingOidcServer() {
        stop_ = true;
        if (listen_fd_ >= 0) {
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    std::string issuerUrl() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    int discoveryFetches() const { return discovery_fetches_.load(); }
    int jwksFetches() const { return jwks_fetches_.load(); }

    void setDiscoveryStatus(int status) { discovery_status_.store(status); }

private:
    void serveLoop() {
        while (!stop_) {
            sockaddr_in client{};
            socklen_t len = sizeof(client);
            const int fd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&client), &len);
            if (fd < 0) {
                break;
            }
            std::string req;
            char buf[2048];
            while (req.find("\r\n\r\n") == std::string::npos) {
                const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
                if (n <= 0) {
                    break;
                }
                req.append(buf, static_cast<std::size_t>(n));
            }

            std::string status_line = "404 Not Found";
            std::string body = "not found";
            if (req.find("GET /.well-known/openid-configuration ") == 0) {
                discovery_fetches_.fetch_add(1);
                if (discovery_status_.load() == 200) {
                    status_line = "200 OK";
                    body = R"({"issuer":")" + issuerUrl() +
                           R"(","jwks_uri":")" + issuerUrl() + R"(/jwks"})";
                } else {
                    status_line = "500 Internal Server Error";
                    body = R"({"error":"temporarily unavailable"})";
                }
            } else if (req.find("GET /jwks ") == 0) {
                jwks_fetches_.fetch_add(1);
                status_line = "200 OK";
                body = jwks_body_;
            }

            const std::string resp =
                "HTTP/1.1 " + status_line + "\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: " + std::to_string(body.size()) + "\r\n"
                "Connection: close\r\n\r\n" + body;
            std::size_t sent = 0;
            while (sent < resp.size()) {
                const ssize_t n = ::send(fd, resp.data() + sent, resp.size() - sent, MSG_NOSIGNAL);
                if (n <= 0) {
                    break;
                }
                sent += static_cast<std::size_t>(n);
            }
            ::close(fd);
        }
    }

    std::string jwks_body_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> discovery_status_{500};
    std::atomic<int> discovery_fetches_{0};
    std::atomic<int> jwks_fetches_{0};
    std::thread thread_;
};

}  // namespace

TEST_CASE("OIDCAuthHandler discovery failure activates cooldown and recovers after expiry",
          "[oidc][discovery][cooldown]") {
    Pkey key(EVP_EC_gen("P-256"));
    CountingOidcServer server(R"({"keys":[)" + ecJwk(key.p, "k1") + "]}");
    server.setDiscoveryStatus(500);

    OIDCAuthHandler::Config cfg;
    cfg.issuer_url = server.issuerUrl();
    cfg.client_id = "flapi-client";
    cfg.jwks_cooldown_seconds = 1;
    cfg.verify_expiration = false;

    auto cache = std::make_shared<OIDCIssuerCache>(cfg.jwks_cache_hours, cfg.jwks_cooldown_seconds);
    OIDCIssuerCache default_cache(24);
    CHECK(default_cache.discovery_cooldown == std::chrono::seconds(30));
    CHECK(cache->discovery_cooldown == std::chrono::seconds(1));
    OIDCAuthHandler handler(cfg, cache);

    const std::string token = signEs256Jwt(
        key.p,
        R"({"alg":"ES256","typ":"JWT","kid":"k1"})",
        R"({"iss":")" + server.issuerUrl() + R"(","sub":"alice","aud":"flapi-client"})");

    // 8 concurrent validateToken calls race the first failing discovery fetch.
    constexpr int kThreads = 8;
    std::barrier start(kThreads);
    std::vector<std::thread> threads;
    std::atomic<int> failures{0};
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            if (!handler.validateToken(token).has_value()) {
                failures.fetch_add(1);
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    REQUIRE(failures.load() == kThreads);
    REQUIRE(server.discoveryFetches() == 1);

    // Repeated validateToken calls inside the cooldown window must fail fast
    // without re-fetching discovery.
    for (int i = 0; i < 5; ++i) {
        CHECK_FALSE(handler.validateToken(token).has_value());
    }
    REQUIRE(server.discoveryFetches() == 1);

    // Once the upstream recovers and cooldown expires, the next validateToken
    // retries discovery, clears the cooldown, and validates the token.
    server.setDiscoveryStatus(200);
    std::this_thread::sleep_for(std::chrono::milliseconds(1150));

    auto claims = handler.validateToken(token);
    REQUIRE(claims.has_value());
    CHECK(claims->subject == "alice");
    REQUIRE(server.discoveryFetches() == 2);
    REQUIRE(server.jwksFetches() == 1);

    // Subsequent calls use the cached metadata without fetching discovery again.
    CHECK(handler.validateToken(token).has_value());
    REQUIRE(server.discoveryFetches() == 2);
}

TEST_CASE("OIDCAuthHandler discovery cooldown honors zero cooldown override",
          "[oidc][discovery][cooldown]") {
    Pkey key(EVP_EC_gen("P-256"));
    CountingOidcServer server(R"({"keys":[)" + ecJwk(key.p, "k1") + "]}");
    server.setDiscoveryStatus(500);

    OIDCAuthHandler::Config cfg;
    cfg.issuer_url = server.issuerUrl();
    cfg.client_id = "flapi-client";
    cfg.jwks_cooldown_seconds = 0;
    cfg.verify_expiration = false;

    OIDCAuthHandler handler(cfg);

    const std::string token = signEs256Jwt(
        key.p,
        R"({"alg":"ES256","typ":"JWT","kid":"k1"})",
        R"({"iss":")" + server.issuerUrl() + R"(","sub":"bob","aud":"flapi-client"})");

    CHECK_FALSE(handler.validateToken(token).has_value());
    CHECK_FALSE(handler.validateToken(token).has_value());
    REQUIRE(server.discoveryFetches() == 2);

    server.setDiscoveryStatus(200);
    auto claims = handler.validateToken(token);
    REQUIRE(claims.has_value());
    CHECK(claims->subject == "bob");
    REQUIRE(server.discoveryFetches() == 3);
}
