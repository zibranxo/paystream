#include "outbox/HmacSigner.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <sstream>
#include <stdexcept>

namespace paystream::outbox {

namespace {

std::array<unsigned char, 32> computeHmacBytes(const std::string& msg, const std::string& secret) {
    std::array<unsigned char, 32> out{};
    unsigned int outLen = 0;
    unsigned char* ptr = HMAC(
        EVP_sha256(),
        secret.data(),
        static_cast<int>(secret.size()),
        reinterpret_cast<const unsigned char*>(msg.data()),
        msg.size(),
        out.data(),
        &outLen
    );
    if (!ptr || outLen != 32) {
        throw std::runtime_error("OpenSSL HMAC-SHA256 failed");
    }
    return out;
}

std::string bytesToLowerHex(const std::array<unsigned char, 32>& bytes) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (unsigned char b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0F]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

bool hexTo32Bytes(const std::string& hex, std::array<unsigned char, 32>& out) {
    if (hex.size() != 64) return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < 32; ++i) {
        int hi = nibble(hex[2 * i]);
        int lo = nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<unsigned char>((hi << 4) | lo);
    }
    return true;
}

std::string trimCopy(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

} // namespace

std::string HmacSigner::sign(const std::string& rawBody, const std::string& secret, int64_t timestampSec) {
    std::string signedPayload = std::to_string(timestampSec) + "." + rawBody;
    auto mac = computeHmacBytes(signedPayload, secret);
    return "t=" + std::to_string(timestampSec) + ",v1=" + bytesToLowerHex(mac);
}

std::string HmacSigner::signNow(const std::string& rawBody, const std::string& secret) {
    int64_t nowSec = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
    return sign(rawBody, secret, nowSec);
}

bool HmacSigner::verify(
    const std::string& rawBody,
    const std::string& signatureHeader,
    const std::string& secretCurrent,
    const std::string& secretPrevious,
    int64_t nowSec,
    int64_t maxSkewSec
) {
    if (signatureHeader.empty()) return false;

    bool hasT = false;
    int64_t ts = 0;
    std::string v1Hex;

    std::stringstream ss(signatureHeader);
    std::string part;
    while (std::getline(ss, part, ',')) {
        part = trimCopy(part);
        auto eq = part.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trimCopy(part.substr(0, eq));
        std::string v = trimCopy(part.substr(eq + 1));
        if (k == "t") {
            if (v.empty()) return false;
            for (unsigned char c : v) {
                if (!std::isdigit(c)) return false;
            }
            try {
                ts = std::stoll(v);
                hasT = true;
            } catch (...) {
                return false;
            }
        } else if (k == "v1") {
            v1Hex = v;
        }
    }

    if (!hasT || v1Hex.empty()) return false;

    int64_t diff = (nowSec >= ts) ? (nowSec - ts) : (ts - nowSec);
    if (diff > maxSkewSec) return false;

    std::array<unsigned char, 32> providedBytes{};
    if (!hexTo32Bytes(v1Hex, providedBytes)) {
        return false;
    }

    std::string signedPayload = std::to_string(ts) + "." + rawBody;

    if (!secretCurrent.empty()) {
        auto expected = computeHmacBytes(signedPayload, secretCurrent);
        if (CRYPTO_memcmp(providedBytes.data(), expected.data(), 32) == 0) {
            return true;
        }
    }
    if (!secretPrevious.empty()) {
        auto expectedPrev = computeHmacBytes(signedPayload, secretPrevious);
        if (CRYPTO_memcmp(providedBytes.data(), expectedPrev.data(), 32) == 0) {
            return true;
        }
    }

    return false;
}

} // namespace paystream::outbox
