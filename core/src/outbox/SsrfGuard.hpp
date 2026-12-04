#pragma once

#include <set>
#include <string>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netdb.h>
#include <sys/socket.h>
#endif

namespace paystream::outbox {

struct SsrfCheckResult {
    bool allowed = false;
    std::string scheme;
    std::string original_host;
    std::string host_header;
    std::string resolved_ip;
    int port = 80;
    std::string path = "/";
    bool is_ipv6 = false;
    std::string reason;
};

class SsrfGuard {
public:
    static void ensureSocketsInitialized();
    static std::set<std::string> parseAllowHosts(const std::string& csv);

    static bool isBlockedIpString(const std::string& ipStr, std::string& reason);
    static bool isBlockedSockaddr(const struct sockaddr* sa, std::string& reason);

    static SsrfCheckResult validateAndResolve(
        const std::string& url,
        const std::set<std::string>& allowHosts = {}
    );
};

} // namespace paystream::outbox
