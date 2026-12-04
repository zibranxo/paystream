#include "outbox/SsrfGuard.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <sstream>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#endif

namespace paystream::outbox {

namespace {

std::once_flag g_wsa_once;

std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string trimAscii(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

bool isBlockedIpv4HostOrder(uint32_t ip, std::string& reason) {
    uint8_t b0 = static_cast<uint8_t>((ip >> 24) & 0xFFu);
    uint8_t b1 = static_cast<uint8_t>((ip >> 16) & 0xFFu);

    // 0.0.0.0/8 (unspecified / this network)
    if (b0 == 0) {
        reason = "unspecified_ipv4_0_8";
        return true;
    }
    // 10.0.0.0/8 (private RFC 1918)
    if (b0 == 10) {
        reason = "private_ipv4_10_8";
        return true;
    }
    // 100.64.0.0/10 (CGNAT RFC 6598)
    if (b0 == 100 && (b1 >= 64 && b1 <= 127)) {
        reason = "cgnat_ipv4_100_64_10";
        return true;
    }
    // 127.0.0.0/8 (loopback)
    if (b0 == 127) {
        reason = "loopback_ipv4_127_8";
        return true;
    }
    // 169.254.0.0/16 (link-local / cloud metadata)
    if (b0 == 169 && b1 == 254) {
        reason = "link_local_metadata_169_254_16";
        return true;
    }
    // 172.16.0.0/12 (private RFC 1918)
    if (b0 == 172 && (b1 >= 16 && b1 <= 31)) {
        reason = "private_ipv4_172_16_12";
        return true;
    }
    // 192.168.0.0/16 (private RFC 1918)
    if (b0 == 192 && b1 == 168) {
        reason = "private_ipv4_192_168_16";
        return true;
    }
    // 224.0.0.0/4 (multicast) and 240.0.0.0/4 (reserved/broadcast)
    if (b0 >= 224) {
        reason = "multicast_or_reserved_ipv4";
        return true;
    }
    return false;
}

bool isBlockedIpv4Bytes(const uint8_t b[4], std::string& reason) {
    uint32_t v4 = (static_cast<uint32_t>(b[0]) << 24) |
                  (static_cast<uint32_t>(b[1]) << 16) |
                  (static_cast<uint32_t>(b[2]) << 8) |
                  static_cast<uint32_t>(b[3]);
    return isBlockedIpv4HostOrder(v4, reason);
}

bool isBlockedIpv6Bytes(const uint8_t addr[16], std::string& reason) {
    bool allZero = true;
    for (int i = 0; i < 16; ++i) {
        if (addr[i] != 0) {
            allZero = false;
            break;
        }
    }
    // :: (unspecified)
    if (allZero) {
        reason = "unspecified_ipv6";
        return true;
    }

    // ::1 (loopback)
    bool isLoopback = true;
    for (int i = 0; i < 15; ++i) {
        if (addr[i] != 0) {
            isLoopback = false;
            break;
        }
    }
    if (isLoopback && addr[15] == 1) {
        reason = "loopback_ipv6";
        return true;
    }

    // ::/96 (deprecated IPv4-compatible IPv6) -> unwrap and check IPv4 rules!
    bool isV4Compat = true;
    for (int i = 0; i < 12; ++i) {
        if (addr[i] != 0) {
            isV4Compat = false;
            break;
        }
    }
    if (isV4Compat) {
        return isBlockedIpv4Bytes(addr + 12, reason);
    }

    // ::ffff:0:0/96 (IPv4-mapped IPv6) -> unwrap and re-check IPv4 rules!
    bool isV4Mapped = true;
    for (int i = 0; i < 10; ++i) {
        if (addr[i] != 0) {
            isV4Mapped = false;
            break;
        }
    }
    if (isV4Mapped && addr[10] == 0xFF && addr[11] == 0xFF) {
        return isBlockedIpv4Bytes(addr + 12, reason);
    }

    // 64:ff9b::/96 (NAT64 well-known prefix) -> unwrap and check IPv4 rules!
    bool isNat64 = (addr[0] == 0x00 && addr[1] == 0x64 && addr[2] == 0xFF && addr[3] == 0x9B);
    if (isNat64) {
        for (int i = 4; i < 12; ++i) {
            if (addr[i] != 0) {
                isNat64 = false;
                break;
            }
        }
        if (isNat64) {
            return isBlockedIpv4Bytes(addr + 12, reason);
        }
    }

    // fc00::/7 (Unique Local Address)
    if ((addr[0] & 0xFEu) == 0xFCu) {
        reason = "ula_ipv6_fc00_7";
        return true;
    }
    // fe80::/10 (Link-local)
    if (addr[0] == 0xFEu && (addr[1] & 0xC0u) == 0x80u) {
        reason = "link_local_ipv6_fe80_10";
        return true;
    }
    // ff00::/8 (Multicast)
    if (addr[0] == 0xFFu) {
        reason = "multicast_ipv6_ff00_8";
        return true;
    }

    return false;
}

bool parseStrictPort(const std::string& portStr, int& port, std::string& reason) {
    if (portStr.empty()) {
        reason = "empty_port";
        return false;
    }
    for (unsigned char c : portStr) {
        if (!std::isdigit(c)) {
            reason = "invalid_port";
            return false;
        }
    }
    try {
        size_t idx = 0;
        long long val = std::stoll(portStr, &idx);
        if (idx != portStr.size() || val <= 0 || val > 65535) {
            reason = "invalid_port";
            return false;
        }
        port = static_cast<int>(val);
        return true;
    } catch (...) {
        reason = "invalid_port";
        return false;
    }
}

bool parseUrlComponents(
    const std::string& url,
    std::string& scheme,
    std::string& host,
    int& port,
    std::string& path,
    std::string& hostHeader,
    std::string& reason
) {
    auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) {
        reason = "missing_url_scheme";
        return false;
    }
    scheme = toLowerAscii(url.substr(0, schemeEnd));
    if (scheme != "http" && scheme != "https") {
        reason = "unsupported_url_scheme";
        return false;
    }

    std::string rest = url.substr(schemeEnd + 3);
    size_t pathPos = rest.find_first_of("/?#");
    std::string authority = (pathPos == std::string::npos) ? rest : rest.substr(0, pathPos);
    if (pathPos == std::string::npos) {
        path = "/";
    } else if (rest[pathPos] == '/') {
        path = rest.substr(pathPos);
    } else {
        path = "/" + rest.substr(pathPos);
    }

    if (authority.empty() || authority.find('@') != std::string::npos) {
        reason = "invalid_url_authority";
        return false;
    }

    int defaultPort = (scheme == "https") ? 443 : 80;
    port = defaultPort;

    if (authority.front() == '[') {
        auto closeBracket = authority.find(']');
        if (closeBracket == std::string::npos) {
            reason = "malformed_ipv6_authority";
            return false;
        }
        host = toLowerAscii(authority.substr(1, closeBracket - 1));
        if (closeBracket + 1 < authority.size()) {
            if (authority[closeBracket + 1] != ':') {
                reason = "malformed_authority_port";
                return false;
            }
            std::string portStr = authority.substr(closeBracket + 2);
            if (!parseStrictPort(portStr, port, reason)) {
                return false;
            }
        }
        hostHeader = (port == defaultPort) ? ("[" + host + "]") : ("[" + host + "]:" + std::to_string(port));
    } else {
        auto colon = authority.rfind(':');
        if (colon != std::string::npos) {
            host = toLowerAscii(authority.substr(0, colon));
            std::string portStr = authority.substr(colon + 1);
            if (!parseStrictPort(portStr, port, reason)) {
                return false;
            }
        } else {
            host = toLowerAscii(authority);
        }
        hostHeader = (port == defaultPort) ? host : (host + ":" + std::to_string(port));
    }

    if (host.empty() || port <= 0 || port > 65535) {
        reason = "invalid_host_or_port";
        return false;
    }
    return true;
}

} // namespace

void SsrfGuard::ensureSocketsInitialized() {
#if defined(_WIN32)
    std::call_once(g_wsa_once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
#endif
}

std::set<std::string> SsrfGuard::parseAllowHosts(const std::string& csv) {
    std::set<std::string> out;
    std::stringstream ss(csv);
    std::string item;
    while (std::getline(ss, item, ',')) {
        std::string trimmed = toLowerAscii(trimAscii(item));
        if (!trimmed.empty()) {
            out.insert(trimmed);
        }
    }
    return out;
}

bool SsrfGuard::isBlockedSockaddr(const struct sockaddr* sa, std::string& reason) {
    if (!sa) {
        reason = "null_sockaddr";
        return true;
    }
    if (sa->sa_family == AF_INET) {
        const auto* sin = reinterpret_cast<const struct sockaddr_in*>(sa);
        uint32_t ipHostOrder = ntohl(sin->sin_addr.s_addr);
        return isBlockedIpv4HostOrder(ipHostOrder, reason);
    }
    if (sa->sa_family == AF_INET6) {
        const auto* sin6 = reinterpret_cast<const struct sockaddr_in6*>(sa);
        const auto* bytes = reinterpret_cast<const uint8_t*>(&sin6->sin6_addr);
        return isBlockedIpv6Bytes(bytes, reason);
    }
    reason = "unsupported_address_family";
    return true;
}

bool SsrfGuard::isBlockedIpString(const std::string& ipStr, std::string& reason) {
    ensureSocketsInitialized();
    std::string clean = ipStr;
    if (clean.size() >= 2 && clean.front() == '[' && clean.back() == ']') {
        clean = clean.substr(1, clean.size() - 2);
    }
    struct in_addr v4{};
    if (inet_pton(AF_INET, clean.c_str(), &v4) == 1) {
        return isBlockedIpv4HostOrder(ntohl(v4.s_addr), reason);
    }
    struct in6_addr v6{};
    if (inet_pton(AF_INET6, clean.c_str(), &v6) == 1) {
        return isBlockedIpv6Bytes(reinterpret_cast<const uint8_t*>(&v6), reason);
    }
    reason = "invalid_ip_literal";
    return true;
}

SsrfCheckResult SsrfGuard::validateAndResolve(
    const std::string& url,
    const std::set<std::string>& allowHosts
) {
    ensureSocketsInitialized();

    SsrfCheckResult res;
    if (!parseUrlComponents(url, res.scheme, res.original_host, res.port, res.path, res.host_header, res.reason)) {
        res.allowed = false;
        return res;
    }

    bool explicitlyAllowed = (allowHosts.count(res.original_host) > 0);

    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    std::string portStr = std::to_string(res.port);
    struct addrinfo* addrList = nullptr;
    int rc = getaddrinfo(res.original_host.c_str(), portStr.c_str(), &hints, &addrList);
    if (rc != 0 || !addrList) {
        res.allowed = false;
        res.reason = "dns_resolution_failed";
        return res;
    }

    std::string chosenIpv4;
    std::string chosenIpv6;

    for (struct addrinfo* p = addrList; p != nullptr; p = p->ai_next) {
        if (p->ai_family != AF_INET && p->ai_family != AF_INET6) {
            continue;
        }
        if (!explicitlyAllowed) {
            std::string blockReason;
            if (isBlockedSockaddr(p->ai_addr, blockReason)) {
                res.allowed = false;
                res.reason = "ssrf_blocked:" + blockReason;
                freeaddrinfo(addrList);
                return res;
            }
        }
        char buf[INET6_ADDRSTRLEN]{};
        if (p->ai_family == AF_INET) {
            const auto* sin = reinterpret_cast<const struct sockaddr_in*>(p->ai_addr);
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) && chosenIpv4.empty()) {
                chosenIpv4 = buf;
            }
        } else if (p->ai_family == AF_INET6) {
            const auto* sin6 = reinterpret_cast<const struct sockaddr_in6*>(p->ai_addr);
            if (inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf)) && chosenIpv6.empty()) {
                chosenIpv6 = buf;
            }
        }
    }

    freeaddrinfo(addrList);

    if (!chosenIpv4.empty()) {
        res.allowed = true;
        res.resolved_ip = chosenIpv4;
        res.is_ipv6 = false;
        return res;
    }
    if (!chosenIpv6.empty()) {
        res.allowed = true;
        res.resolved_ip = chosenIpv6;
        res.is_ipv6 = true;
        return res;
    }

    res.allowed = false;
    res.reason = "no_valid_ip_resolved";
    return res;
}

} // namespace paystream::outbox
