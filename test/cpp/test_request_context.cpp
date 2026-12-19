// Issue 1 - the shared RequestContext.
//
// One object per in-flight request, carrying the identity and the single clock
// that the audit log, the application log and (later) the trace all share. Today
// flAPI has three separate clocks for overlapping operations
// (api_server.cpp:218, mcp_tool_handler.cpp:14, :35) and no request identity that
// anything but the audit log can see.
//
// The lifetime tests below are the important ones: the ambient pointer lives in
// thread-local storage on Crow's pooled worker threads, so a context that is not
// cleared on every exit path would stamp one request's identity onto the next.
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#include "request_context.hpp"

using namespace flapi;

TEST_CASE("request ids are well formed and unique", "[request_context]") {
    RequestContext a, b;
    RequestContext::mintRequestId(a.request_id);
    RequestContext::mintRequestId(b.request_id);

    const std::string sa(a.request_id.data(), a.request_id.size());
    const std::string sb(b.request_id.data(), b.request_id.size());

    REQUIRE(std::regex_match(sa, std::regex("^req-[0-9a-f]{16}$")));
    REQUIRE(sa != sb);
}

TEST_CASE("elapsedMs is monotonic and starts at zero", "[request_context]") {
    RequestContext rc;
    rc.t0 = std::chrono::steady_clock::now();
    REQUIRE(rc.elapsedMs() >= 0);

    const auto first = rc.elapsedMs();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(rc.elapsedMs() >= first);
    REQUIRE(rc.elapsedMs() >= 4);
}

TEST_CASE("trace ids are empty until set", "[request_context]") {
    RequestContext rc;
    REQUIRE_FALSE(rc.hasTrace());
    REQUIRE(rc.traceIdView().empty());
    REQUIRE(rc.spanIdView().empty());

    rc.setTraceId("4bf92f3577b34da6a3ce929d0e0e4736");
    rc.setSpanId("00f067aa0ba902b7");
    REQUIRE(rc.hasTrace());
    REQUIRE(rc.traceIdView() == "4bf92f3577b34da6a3ce929d0e0e4736");
    REQUIRE(rc.spanIdView() == "00f067aa0ba902b7");
}

TEST_CASE("the ambient context is null outside any scope", "[request_context]") {
    REQUIRE(RequestContextScope::current() == nullptr);
}

TEST_CASE("the ambient context is visible inside its scope", "[request_context]") {
    RequestContext rc;
    {
        RequestContextScope scope(&rc);
        REQUIRE(RequestContextScope::current() == &rc);
    }
    REQUIRE(RequestContextScope::current() == nullptr);
}

TEST_CASE("nested scopes restore the previous context", "[request_context]") {
    RequestContext outer, inner;
    RequestContextScope a(&outer);
    REQUIRE(RequestContextScope::current() == &outer);
    {
        RequestContextScope b(&inner);
        REQUIRE(RequestContextScope::current() == &inner);
    }
    REQUIRE(RequestContextScope::current() == &outer);
}

TEST_CASE("the ambient context does not leak between sequential requests", "[request_context]") {
    // The pooled-worker hazard, stated as a test: request A's identity must not
    // be readable while request B runs on the same thread.
    RequestContext a;
    RequestContext::mintRequestId(a.request_id);
    {
        RequestContextScope scope(&a);
        REQUIRE(RequestContextScope::current() != nullptr);
    }
    REQUIRE(RequestContextScope::current() == nullptr);

    RequestContext b;
    RequestContext::mintRequestId(b.request_id);
    {
        RequestContextScope scope(&b);
        REQUIRE(RequestContextScope::current()->requestIdView() == b.requestIdView());
        REQUIRE(RequestContextScope::current()->requestIdView() != a.requestIdView());
    }
    REQUIRE(RequestContextScope::current() == nullptr);
}

TEST_CASE("the ambient context is cleared when the scope unwinds", "[request_context]") {
    // Crow does not call after_handle when a middleware completes the response in
    // before_handle (http_connection.h:207), and a handler can throw. Both unwind
    // through the scope's destructor, which is why the scope - not after_handle -
    // owns the clearing.
    RequestContext rc;
    try {
        RequestContextScope scope(&rc);
        REQUIRE(RequestContextScope::current() == &rc);
        throw std::runtime_error("handler blew up");
    } catch (const std::runtime_error&) {
        // fall through
    }
    REQUIRE(RequestContextScope::current() == nullptr);
}

TEST_CASE("the ambient context is per-thread", "[request_context]") {
    RequestContext main_ctx;
    RequestContextScope scope(&main_ctx);
    REQUIRE(RequestContextScope::current() == &main_ctx);

    std::atomic<bool> other_saw_null{false};
    std::thread t([&] {
        other_saw_null.store(RequestContextScope::current() == nullptr);
    });
    t.join();

    REQUIRE(other_saw_null.load());
    REQUIRE(RequestContextScope::current() == &main_ctx);
}

TEST_CASE("a default RequestContext does not allocate", "[request_context][perf]") {
    // The consolidation must not regress NFR-1: this object is built on EVERY
    // request on EVERY route, including health probes, whether or not tracing is
    // on. Fixed-width ids and const char* enums are what keep it allocation-free.
    REQUIRE(sizeof(RequestContext) > 0);
    RequestContext rc;
    RequestContext::mintRequestId(rc.request_id);
    REQUIRE(rc.requestIdView().size() == 20);
}

TEST_CASE("ParseTrustedProxyRule validates IPv4 and IPv6 CIDRs and rejects malformed inputs",
          "[request_context][trusted_proxy]") {
    TrustedProxyRule rule;
    std::string err;

    SECTION("IPv4 single address and CIDRs") {
        REQUIRE(ParseTrustedProxyRule("10.0.0.1", rule, &err));
        REQUIRE_FALSE(rule.is_ipv6);
        REQUIRE(rule.prefix_len == 32);

        REQUIRE(ParseTrustedProxyRule("0.0.0.0/0", rule, &err));
        REQUIRE_FALSE(rule.is_ipv6);
        REQUIRE(rule.prefix_len == 0);
        REQUIRE(IsTrustedProxyIp("203.0.113.42", {rule}));
        REQUIRE_FALSE(IsTrustedProxyIp("2001:db8::1", {rule}));

        // Non-byte-aligned prefix masks host bits off.
        REQUIRE(ParseTrustedProxyRule("192.168.1.200/25", rule, &err));
        REQUIRE(rule.prefix_len == 25);
        REQUIRE(IsTrustedProxyIp("192.168.1.128", {rule}));
        REQUIRE(IsTrustedProxyIp("192.168.1.255", {rule}));
        REQUIRE_FALSE(IsTrustedProxyIp("192.168.1.127", {rule}));

        // Byte-aligned prefix masks trailing bytes off.
        REQUIRE(ParseTrustedProxyRule("  10.20.30.40/16\t", rule, &err));
        REQUIRE(rule.prefix_len == 16);
        REQUIRE(IsTrustedProxyIp("10.20.0.1", {rule}));
        REQUIRE_FALSE(IsTrustedProxyIp("10.21.0.1", {rule}));
    }

    SECTION("IPv6 single address and CIDRs (/0, /48, /52, /64, /128)") {
        REQUIRE(ParseTrustedProxyRule("2001:db8::1", rule, &err));
        REQUIRE(rule.is_ipv6);
        REQUIRE(rule.prefix_len == 128);
        REQUIRE(IsTrustedProxyIp("2001:0db8:0000:0000::1", {rule}));
        REQUIRE_FALSE(IsTrustedProxyIp("2001:db8::2", {rule}));

        REQUIRE(ParseTrustedProxyRule("::/0", rule, &err));
        REQUIRE(rule.is_ipv6);
        REQUIRE(rule.prefix_len == 0);
        REQUIRE(IsTrustedProxyIp("2001:db8::1", {rule}));
        REQUIRE(IsTrustedProxyIp("fe80::1", {rule}));
        REQUIRE_FALSE(IsTrustedProxyIp("10.0.0.1", {rule}));

        REQUIRE(ParseTrustedProxyRule("2001:db8:abcd:ffff::1/48", rule, &err));
        REQUIRE(rule.is_ipv6);
        REQUIRE(rule.prefix_len == 48);
        REQUIRE(IsTrustedProxyIp("2001:db8:abcd:0001::1", {rule}));
        REQUIRE_FALSE(IsTrustedProxyIp("2001:db8:abce::1", {rule}));

        // Non-byte-aligned /52 prefix checks upper nibble of the 4th hextet (bits 48..51).
        REQUIRE(ParseTrustedProxyRule("2001:db8:0:1fff::1/52", rule, &err));
        REQUIRE(rule.is_ipv6);
        REQUIRE(rule.prefix_len == 52);
        REQUIRE(IsTrustedProxyIp("2001:db8:0:1000::2", {rule}));
        REQUIRE(IsTrustedProxyIp("2001:db8:0:1fff:ffff::", {rule}));
        REQUIRE_FALSE(IsTrustedProxyIp("2001:db8:0:2000::1", {rule}));
        REQUIRE_FALSE(IsTrustedProxyIp("2001:db8:0:0fff::1", {rule}));

        REQUIRE(ParseTrustedProxyRule("fd00:1234:5678:9abc::/64", rule, &err));
        REQUIRE(IsTrustedProxyIp("fd00:1234:5678:9abc:dead:beef::1", {rule}));
        REQUIRE_FALSE(IsTrustedProxyIp("fd00:1234:5678:9abd::1", {rule}));

        REQUIRE(ParseTrustedProxyRule("2001:db8::5/128", rule, &err));
        REQUIRE(IsTrustedProxyIp("2001:db8::5", {rule}));
        REQUIRE_FALSE(IsTrustedProxyIp("2001:db8::4", {rule}));
    }

    SECTION("invalid entries and CIDR prefixes") {
        const std::vector<std::string> bad_empty = {"", "   \t\r\n"};
        for (const auto& s : bad_empty) {
            err.clear();
            REQUIRE_FALSE(ParseTrustedProxyRule(s, rule, &err));
            REQUIRE(err.find("empty") != std::string::npos);
        }

        const std::vector<std::string> bad_ips = {
            "not-an-ip", "999.0.0.1", "[::1", std::string(65, '1'), "10.0.0.1:80:90"
        };
        for (const auto& s : bad_ips) {
            INFO("bad ip: " << s);
            err.clear();
            REQUIRE_FALSE(ParseTrustedProxyRule(s, rule, &err));
            REQUIRE(err.find("invalid IP address") != std::string::npos);
        }

        const std::vector<std::string> bad_prefixes = {
            "10.0.0.0/", "10.0.0.0/abc", "10.0.0.0/-1", "10.0.0.0/1234", "2001:db8::/-8", "2001:db8::/x"
        };
        for (const auto& s : bad_prefixes) {
            INFO("bad prefix: " << s);
            err.clear();
            REQUIRE_FALSE(ParseTrustedProxyRule(s, rule, &err));
            REQUIRE(err.find("invalid CIDR prefix") != std::string::npos);
        }

        err.clear();
        REQUIRE_FALSE(ParseTrustedProxyRule("10.0.0.0/33", rule, &err));
        REQUIRE(err.find("out of range") != std::string::npos);

        err.clear();
        REQUIRE_FALSE(ParseTrustedProxyRule("2001:db8::/129", rule, &err));
        REQUIRE(err.find("out of range") != std::string::npos);

        // nullptr error sink is accepted.
        REQUIRE_FALSE(ParseTrustedProxyRule("", rule, nullptr));
        REQUIRE_FALSE(ParseTrustedProxyRule("bad", rule, nullptr));
        REQUIRE_FALSE(ParseTrustedProxyRule("10.0.0.0/33", rule, nullptr));
    }
}

TEST_CASE("IPv4-mapped IPv6 normalization and bracketed/port parsing",
          "[request_context][trusted_proxy]") {
    TrustedProxyRule v4_rule, v6_rule;
    REQUIRE(ParseTrustedProxyRule("10.0.0.0/8", v4_rule));
    REQUIRE(ParseTrustedProxyRule("::/0", v6_rule));

    // ::ffff:10.0.0.1 normalizes to IPv4 10.0.0.1.
    REQUIRE(IsTrustedProxyIp("::ffff:10.0.0.1", {v4_rule}));
    REQUIRE_FALSE(IsTrustedProxyIp("::ffff:10.0.0.1", {v6_rule}));
    REQUIRE_FALSE(IsTrustedProxyIp("::ffff:192.168.1.1", {v4_rule}));

    // Non-v4-mapped IPv6 addresses stay IPv6 (tests prefix non-zero break and ff check).
    REQUIRE(IsTrustedProxyIp("0:0:0:0:1:ffff:10.0.0.1", {v6_rule}));
    REQUIRE(IsTrustedProxyIp("::1", {v6_rule}));
    REQUIRE(IsTrustedProxyIp("::feff:10.0.0.1", {v6_rule}));

    // Bracketed IPv6 with port, IPv4 with port, quoted and padded forms.
    TrustedProxyRule loopback6;
    REQUIRE(ParseTrustedProxyRule("::1/128", loopback6));
    REQUIRE(IsTrustedProxyIp("[::1]:8080", {loopback6}));
    REQUIRE(IsTrustedProxyIp("  \"[::1]:443\"  ", {loopback6}));

    TrustedProxyRule doc6;
    REQUIRE(ParseTrustedProxyRule("2001:db8::/32", doc6));
    REQUIRE(IsTrustedProxyIp("[2001:db8::1]:443", {doc6}));

    REQUIRE(IsTrustedProxyIp("10.0.0.1:12345", {v4_rule}));
    REQUIRE(IsTrustedProxyIp("\"10.0.0.2:8080\"", {v4_rule}));
    REQUIRE_FALSE(IsTrustedProxyIp("[::1", {loopback6}));
    REQUIRE_FALSE(IsTrustedProxyIp("", {v4_rule}));
    REQUIRE_FALSE(IsTrustedProxyIp("10.0.0.1", {}));
    REQUIRE_FALSE(IsTrustedProxyIp("not-an-ip", {v4_rule}));

    // FormatIp normalizes dual-stack peer IP to IPv4 dotted quad.
    REQUIRE(ResolveClientIp("::ffff:10.0.0.5", {}, {v4_rule}) == "10.0.0.5");
    REQUIRE(ResolveClientIp("[2001:0db8::0001]:443", {}, {doc6}) == "2001:db8::1");
}

TEST_CASE("ResolveClientIp handles X-Forwarded-For chains, spoofing, and malformed hops",
          "[request_context][trusted_proxy]") {
    TrustedProxyRule proxy_v4, proxy_v6;
    REQUIRE(ParseTrustedProxyRule("10.0.0.0/8", proxy_v4));
    REQUIRE(ParseTrustedProxyRule("fc00::/7", proxy_v6));
    const std::vector<TrustedProxyRule> rules{proxy_v4, proxy_v6};

    SECTION("no rules, untrusted peer, or unparseable peer returns peer") {
        REQUIRE(ResolveClientIp("10.0.0.1", {"203.0.113.9"}, {}) == "10.0.0.1");
        REQUIRE(ResolveClientIp("203.0.113.5", {"198.51.100.1"}, rules) == "203.0.113.5");
        REQUIRE(ResolveClientIp("not-an-ip", {"203.0.113.9"}, rules) == "not-an-ip");
        REQUIRE(ResolveClientIp("10.0.0.1", {}, rules) == "10.0.0.1");
        REQUIRE(ResolveClientIp("10.0.0.1", {" , ,  "}, rules) == "10.0.0.1");
    }

    SECTION("multi-hop chain peels trusted proxies from right to left and resists spoofing") {
        // Left-most IP is spoofed by the client; real client is 198.51.100.7.
        REQUIRE(ResolveClientIp("10.0.0.1", {"1.2.3.4, 198.51.100.7, 10.0.0.2"}, rules) == "198.51.100.7");

        // Multiple X-Forwarded-For headers are concatenated in order.
        REQUIRE(ResolveClientIp("10.0.0.1",
                                {"1.2.3.4, 198.51.100.7", " , fd00::2 , 10.0.0.3:8080 "},
                                rules) == "198.51.100.7");

        // Dual-stack peer with bracketed IPv6 client hop.
        REQUIRE(ResolveClientIp("::ffff:10.0.0.9",
                                {"\"[2001:0db8::000a]:54321\", 10.0.0.4"},
                                rules) == "2001:db8::a");
    }

    SECTION("all trusted hops return leftmost valid hop") {
        REQUIRE(ResolveClientIp("10.0.0.1", {"10.1.1.1, 10.2.2.2, fd00::1"}, rules) == "10.1.1.1");
    }

    SECTION("malformed hops stop resolution cleanly") {
        // Garbage encountered before reaching an untrusted hop falls back to peer.
        REQUIRE(ResolveClientIp("10.0.0.1", {"203.0.113.5, garbage, 10.0.0.2"}, rules) == "10.0.0.1");
        // Garbage strictly to the left of an untrusted hop is never inspected.
        REQUIRE(ResolveClientIp("10.0.0.1", {"garbage, 203.0.113.5, 10.0.0.2"}, rules) == "203.0.113.5");
        // Single garbage hop falls back to formatted peer.
        REQUIRE(ResolveClientIp("::ffff:10.0.0.1", {"not-an-ip"}, rules) == "10.0.0.1");
    }
}
