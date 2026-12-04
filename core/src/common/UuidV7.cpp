#include "common/UuidV7.hpp"

#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <openssl/rand.h>
#include <stdexcept>

namespace paystream::common {

namespace {

std::mutex g_uuid_mutex;
uint64_t g_last_ms = 0;
uint16_t g_seq = 0;

} // namespace

std::string UuidV7::next() {
    uint64_t nowMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count()
    );

    std::array<uint8_t, 10> randBytes{};
    if (RAND_bytes(randBytes.data(), static_cast<int>(randBytes.size())) != 1) {
        throw std::runtime_error("OpenSSL RAND_bytes failed while generating UUIDv7");
    }

    uint64_t tsMs = 0;
    uint16_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(g_uuid_mutex);
        if (nowMs > g_last_ms) {
            g_last_ms = nowMs;
            // Seed lower 10 bits randomly so intra-ms headroom stays >= 3072
            g_seq = static_cast<uint16_t>(((static_cast<uint16_t>(randBytes[0]) << 8) | randBytes[1]) & 0x03FFu);
        } else {
            ++g_seq;
            if (g_seq >= 0x1000u) {
                ++g_last_ms;
                g_seq = 0;
            }
        }
        tsMs = g_last_ms;
        seq = g_seq;
    }

    std::array<uint8_t, 16> bytes{};
    // 48-bit big-endian Unix ms timestamp
    bytes[0] = static_cast<uint8_t>((tsMs >> 40) & 0xFFu);
    bytes[1] = static_cast<uint8_t>((tsMs >> 32) & 0xFFu);
    bytes[2] = static_cast<uint8_t>((tsMs >> 24) & 0xFFu);
    bytes[3] = static_cast<uint8_t>((tsMs >> 16) & 0xFFu);
    bytes[4] = static_cast<uint8_t>((tsMs >> 8) & 0xFFu);
    bytes[5] = static_cast<uint8_t>(tsMs & 0xFFu);

    // 4-bit version (0b0111) + 12-bit monotonic seq
    bytes[6] = static_cast<uint8_t>(0x70u | ((seq >> 8) & 0x0Fu));
    bytes[7] = static_cast<uint8_t>(seq & 0xFFu);

    // 2-bit variant (0b10) + 62-bit CSPRNG
    bytes[8] = static_cast<uint8_t>(0x80u | (randBytes[2] & 0x3Fu));
    for (size_t i = 9; i < 16; ++i) {
        bytes[i] = randBytes[i - 6];
    }

    char out[37];
    std::snprintf(
        out,
        sizeof(out),
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        bytes[0], bytes[1], bytes[2], bytes[3],
        bytes[4], bytes[5],
        bytes[6], bytes[7],
        bytes[8], bytes[9],
        bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]
    );
    return std::string(out);
}

bool UuidV7::isValidUuid(const std::string& value) {
    if (value.size() != 36) return false;
    for (size_t i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (value[i] != '-') return false;
        } else {
            if (!std::isxdigit(static_cast<unsigned char>(value[i]))) return false;
        }
    }
    return true;
}

std::string UuidV7::normalizeLower(const std::string& value) {
    std::string out = value;
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

} // namespace paystream::common
