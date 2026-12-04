#include "common/TraceContext.hpp"

#include <array>
#include <cctype>
#include <cstdio>
#include <openssl/rand.h>

namespace paystream::common {

namespace {

bool isHexSlice(const std::string& s, size_t start, size_t len) {
    if (start + len > s.size()) return false;
    bool allZero = true;
    for (size_t i = 0; i < len; ++i) {
        char c = s[start + i];
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
        if (c != '0') allZero = false;
    }
    return !allZero;
}

std::string randomHex(size_t numBytes) {
    std::array<uint8_t, 16> buf{};
    if (numBytes > buf.size()) numBytes = buf.size();
    if (RAND_bytes(buf.data(), static_cast<int>(numBytes)) != 1) {
        return std::string(numBytes * 2, '1');
    }
    std::string out;
    out.reserve(numBytes * 2);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < numBytes; ++i) {
        out.push_back(hex[(buf[i] >> 4) & 0x0F]);
        out.push_back(hex[buf[i] & 0x0F]);
    }
    return out;
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

} // namespace

TraceContext TraceContext::parseOrCreate(const std::string& headerValue) {
    // Format: 00-<32hex>-<16hex>-<2hex>
    if (headerValue.size() == 55 &&
        headerValue[2] == '-' &&
        headerValue[35] == '-' &&
        headerValue[52] == '-' &&
        std::isxdigit(static_cast<unsigned char>(headerValue[0])) &&
        std::isxdigit(static_cast<unsigned char>(headerValue[1])) &&
        isHexSlice(headerValue, 3, 32) &&
        isHexSlice(headerValue, 36, 16) &&
        std::isxdigit(static_cast<unsigned char>(headerValue[53])) &&
        std::isxdigit(static_cast<unsigned char>(headerValue[54]))) {
        TraceContext ctx;
        ctx.trace_id = toLowerAscii(headerValue.substr(3, 32));
        ctx.span_id = toLowerAscii(headerValue.substr(36, 16));
        ctx.traceparent = toLowerAscii(headerValue);
        return ctx;
    }

    TraceContext ctx;
    ctx.trace_id = randomHex(16);
    ctx.span_id = randomHex(8);
    ctx.traceparent = "00-" + ctx.trace_id + "-" + ctx.span_id + "-01";
    return ctx;
}

std::string TraceContext::nextChildTraceparent() const {
    return "00-" + trace_id + "-" + randomHex(8) + "-01";
}

} // namespace paystream::common
