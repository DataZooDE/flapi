#include "request_context.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif
#include <cstring>
#include <random>

namespace flapi {

namespace {

// thread_local, so no synchronisation and no contention on the hot path. Crow's
// workers are pooled, which is exactly why RequestContextScope must clear it on
// every exit path rather than relying on the next request to overwrite it.
thread_local RequestContext* t_current = nullptr;

struct ParsedIp {
    bool is_ipv6 = false;
    std::array<std::uint8_t, 16> bytes{};
};

std::string_view TrimAsciiWs(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

bool ParseIpAddress(std::string_view raw, ParsedIp& out) {
    std::string_view s = TrimAsciiWs(raw);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = TrimAsciiWs(s.substr(1, s.size() - 2));
    }
    if (s.empty() || s.size() > 64) {
        return false;
    }

    // Strip optional brackets/port: [2001:db8::1]:1234 or 1.2.3.4:1234
    if (s.front() == '[') {
        const auto close = s.find(']');
        if (close == std::string_view::npos) {
            return false;
        }
        s = s.substr(1, close - 1);
    } else {
        const auto first_colon = s.find(':');
        if (first_colon != std::string_view::npos && s.find(':', first_colon + 1) == std::string_view::npos) {
            // Single colon -> IPv4:port
            s = s.substr(0, first_colon);
        }
    }

    std::string ip_str(s);
    struct in_addr v4{};
    if (inet_pton(AF_INET, ip_str.c_str(), &v4) == 1) {
        out.is_ipv6 = false;
        out.bytes.fill(0);
        std::memcpy(out.bytes.data(), &v4.s_addr, 4);
        return true;
    }

    struct in6_addr v6{};
    if (inet_pton(AF_INET6, ip_str.c_str(), &v6) == 1) {
        // Normalize IPv4-mapped IPv6 (::ffff:a.b.c.d) to IPv4 so IPv4 rules match dual-stack sockets.
        bool is_v4_mapped = true;
        for (int i = 0; i < 10; ++i) {
            if (v6.s6_addr[i] != 0) {
                is_v4_mapped = false;
                break;
            }
        }
        if (is_v4_mapped && v6.s6_addr[10] == 0xff && v6.s6_addr[11] == 0xff) {
            out.is_ipv6 = false;
            out.bytes.fill(0);
            std::memcpy(out.bytes.data(), &v6.s6_addr[12], 4);
            return true;
        }
        out.is_ipv6 = true;
        std::memcpy(out.bytes.data(), v6.s6_addr, 16);
        return true;
    }
    return false;
}

std::string FormatIp(const ParsedIp& ip) {
    char buf[INET6_ADDRSTRLEN] = {};
    if (!ip.is_ipv6) {
        struct in_addr v4{};
        std::memcpy(&v4.s_addr, ip.bytes.data(), 4);
        if (inet_ntop(AF_INET, &v4, buf, sizeof(buf)) != nullptr) {
            return std::string(buf);
        }
    } else {
        struct in6_addr v6{};
        std::memcpy(v6.s6_addr, ip.bytes.data(), 16);
        if (inet_ntop(AF_INET6, &v6, buf, sizeof(buf)) != nullptr) {
            return std::string(buf);
        }
    }
    return {};
}

bool MatchesRule(const ParsedIp& ip, const TrustedProxyRule& rule) {
    if (ip.is_ipv6 != rule.is_ipv6) {
        return false;
    }
    const std::size_t full_bytes = rule.prefix_len / 8;
    const std::uint8_t rem_bits = rule.prefix_len % 8;
    for (std::size_t i = 0; i < full_bytes; ++i) {
        if (ip.bytes[i] != rule.network[i]) {
            return false;
        }
    }
    if (rem_bits > 0) {
        const std::uint8_t mask = static_cast<std::uint8_t>(0xffu << (8 - rem_bits));
        if ((ip.bytes[full_bytes] & mask) != (rule.network[full_bytes] & mask)) {
            return false;
        }
    }
    return true;
}

bool IsTrustedParsedIp(const ParsedIp& ip, const std::vector<TrustedProxyRule>& rules) {
    for (const auto& r : rules) {
        if (MatchesRule(ip, r)) {
            return true;
        }
    }
    return false;
}

}  // namespace

bool ParseTrustedProxyRule(std::string_view cidr, TrustedProxyRule& out, std::string* error) {
    const std::string_view trimmed = TrimAsciiWs(cidr);
    if (trimmed.empty()) {
        if (error) *error = "empty trusted-proxies entry";
        return false;
    }
    const auto slash = trimmed.find('/');
    const std::string_view ip_part = (slash == std::string_view::npos) ? trimmed : trimmed.substr(0, slash);
    ParsedIp parsed;
    if (!ParseIpAddress(ip_part, parsed)) {
        if (error) *error = "invalid IP address in trusted-proxies: '" + std::string(trimmed) + "'";
        return false;
    }
    const int max_bits = parsed.is_ipv6 ? 128 : 32;
    int prefix = max_bits;
    if (slash != std::string_view::npos) {
        const std::string_view bits_part = trimmed.substr(slash + 1);
        if (bits_part.empty() || bits_part.size() > 3) {
            if (error) *error = "invalid CIDR prefix in trusted-proxies: '" + std::string(trimmed) + "'";
            return false;
        }
        int val = 0;
        for (const char c : bits_part) {
            if (c < '0' || c > '9') {
                if (error) *error = "invalid CIDR prefix in trusted-proxies: '" + std::string(trimmed) + "'";
                return false;
            }
            val = val * 10 + (c - '0');
        }
        if (val < 0 || val > max_bits) {
            if (error) *error = "CIDR prefix out of range in trusted-proxies: '" + std::string(trimmed) + "'";
            return false;
        }
        prefix = val;
    }

    out.is_ipv6 = parsed.is_ipv6;
    out.prefix_len = static_cast<std::uint8_t>(prefix);
    out.network = parsed.bytes;
    const std::size_t total_bytes = out.is_ipv6 ? 16 : 4;
    const std::size_t full_bytes = out.prefix_len / 8;
    const std::uint8_t rem_bits = out.prefix_len % 8;
    if (full_bytes < total_bytes) {
        if (rem_bits > 0) {
            const std::uint8_t mask = static_cast<std::uint8_t>(0xffu << (8 - rem_bits));
            out.network[full_bytes] &= mask;
            for (std::size_t i = full_bytes + 1; i < total_bytes; ++i) {
                out.network[i] = 0;
            }
        } else {
            for (std::size_t i = full_bytes; i < total_bytes; ++i) {
                out.network[i] = 0;
            }
        }
    }
    return true;
}

bool IsTrustedProxyIp(std::string_view ip, const std::vector<TrustedProxyRule>& rules) {
    if (rules.empty()) {
        return false;
    }
    ParsedIp parsed;
    if (!ParseIpAddress(ip, parsed)) {
        return false;
    }
    return IsTrustedParsedIp(parsed, rules);
}

std::string ResolveClientIp(std::string_view peer_ip,
                            const std::vector<std::string_view>& xff_headers,
                            const std::vector<TrustedProxyRule>& rules) {
    ParsedIp peer_parsed;
    const bool peer_ok = ParseIpAddress(peer_ip, peer_parsed);
    const std::string fallback = peer_ok ? FormatIp(peer_parsed) : std::string(peer_ip);

    if (rules.empty() || !peer_ok || !IsTrustedParsedIp(peer_parsed, rules) || xff_headers.empty()) {
        return fallback;
    }

    std::vector<std::string_view> hops;
    for (const auto hdr : xff_headers) {
        std::size_t start = 0;
        while (start <= hdr.size()) {
            const auto comma = hdr.find(',', start);
            const auto token = TrimAsciiWs(comma == std::string_view::npos ? hdr.substr(start)
                                                                           : hdr.substr(start, comma - start));
            if (!token.empty()) {
                hops.push_back(token);
            }
            if (comma == std::string_view::npos) {
                break;
            }
            start = comma + 1;
        }
    }

    if (hops.empty()) {
        return fallback;
    }

    // Walk right-to-left (closest hop to server back to origin): stop at the
    // right-most untrusted IP so forged leading X-Forwarded-For entries cannot spoof.
    std::string leftmost_valid;
    for (auto it = hops.rbegin(); it != hops.rend(); ++it) {
        ParsedIp hop_ip;
        if (!ParseIpAddress(*it, hop_ip)) {
            return fallback;
        }
        leftmost_valid = FormatIp(hop_ip);
        if (!IsTrustedParsedIp(hop_ip, rules)) {
            return leftmost_valid;
        }
    }

    return leftmost_valid.empty() ? fallback : leftmost_valid;
}

void RequestContext::mintRequestId(std::array<char, 20>& out) {
    // Matches the format AuditLogger has always produced ("req-" + 16 hex), so
    // existing consumers of the audit log keep working. Server-minted always: an
    // inbound X-Request-Id is never trusted, or a client could forge collisions
    // and inject into log lines.
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    static constexpr char kHex[] = "0123456789abcdef";

    out[0] = 'r'; out[1] = 'e'; out[2] = 'q'; out[3] = '-';
    std::uint64_t v = rng();
    for (int i = 0; i < 16; ++i) {
        out[4 + i] = kHex[(v >> ((15 - i) * 4)) & 0xF];
    }
}

RequestContextScope::RequestContextScope(RequestContext* rc) noexcept
    : previous_(t_current) {
    t_current = rc;
}

RequestContextScope::~RequestContextScope() noexcept {
    t_current = previous_;
}

RequestContext* RequestContextScope::current() noexcept {
    return t_current;
}

void RequestContextScope::activate(RequestContext* rc) noexcept {
    t_current = rc;
}

void RequestContextScope::clear() noexcept {
    t_current = nullptr;
}

void RequestContextScope::clearIf(const RequestContext* expected) noexcept {
    if (t_current == expected) {
        t_current = nullptr;
    }
}

}  // namespace flapi
