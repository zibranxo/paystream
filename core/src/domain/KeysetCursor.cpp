#include "domain/KeysetCursor.hpp"
#include "common/UuidV7.hpp"
#include "domain/Errors.hpp"

#include <cctype>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace paystream::domain {

namespace {

std::string base64UrlEncode(const std::string& input) {
    static const char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    uint32_t val = 0;
    int valb = -6;
    for (unsigned char c : input) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(kTable[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) {
        out.push_back(kTable[((val << 8) >> (valb + 8)) & 0x3F]);
    }
    return out;
}

int base64UrlCharVal(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-') return 62;
    if (c == '_') return 63;
    return -1;
}

std::string base64UrlDecode(const std::string& input) {
    if (input.empty()) {
        throw ApiError::validationFailed("Cursor must not be empty");
    }
    std::string trimmed = input;
    while (!trimmed.empty() && trimmed.back() == '=') {
        trimmed.pop_back();
    }
    if (trimmed.size() % 4 == 1) {
        throw ApiError::validationFailed("Malformed cursor base64url length");
    }

    std::string out;
    out.reserve((trimmed.size() * 3) / 4);
    uint32_t val = 0;
    int valb = -8;
    for (unsigned char c : trimmed) {
        int d = base64UrlCharVal(c);
        if (d < 0) {
            throw ApiError::validationFailed("Malformed cursor base64url character");
        }
        val = (val << 6) + static_cast<uint32_t>(d);
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

bool isDigitRange(const std::string& s, size_t start, size_t len) {
    if (start + len > s.size()) return false;
    for (size_t i = 0; i < len; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(s[start + i]))) return false;
    }
    return true;
}

} // namespace

bool KeysetCursor::isValidIsoUtcTimestamp(const std::string& ts) {
    // Accepts YYYY-MM-DDTHH:MM:SSZ or YYYY-MM-DDTHH:MM:SS.ffffffZ (1..6 fractional digits)
    if (ts.size() < 20 || ts.size() > 27) return false;
    if (!isDigitRange(ts, 0, 4) || ts[4] != '-' ||
        !isDigitRange(ts, 5, 2) || ts[7] != '-' ||
        !isDigitRange(ts, 8, 2) || ts[10] != 'T' ||
        !isDigitRange(ts, 11, 2) || ts[13] != ':' ||
        !isDigitRange(ts, 14, 2) || ts[16] != ':' ||
        !isDigitRange(ts, 17, 2)) {
        return false;
    }
    int year = std::stoi(ts.substr(0, 4));
    int month = std::stoi(ts.substr(5, 2));
    int day = std::stoi(ts.substr(8, 2));
    int hour = std::stoi(ts.substr(11, 2));
    int min = std::stoi(ts.substr(14, 2));
    int sec = std::stoi(ts.substr(17, 2));
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || min > 59 || sec > 59) {
        return false;
    }
    static const int kDaysInMonth[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
    int maxDay = kDaysInMonth[month - 1] + ((month == 2 && leap) ? 1 : 0);
    if (day > maxDay) {
        return false;
    }
    if (ts.back() != 'Z') return false;
    if (ts.size() == 20) return true;
    if (ts[19] != '.') return false;
    size_t fracLen = ts.size() - 21;
    if (fracLen < 1 || fracLen > 6) return false;
    return isDigitRange(ts, 20, fracLen);
}

std::string KeysetCursor::encode(const std::string& createdAtIso, const std::string& id) {
    nlohmann::json obj = {
        {"c", createdAtIso},
        {"i", id}
    };
    return base64UrlEncode(obj.dump());
}

KeysetCursor KeysetCursor::decode(const std::string& token) {
    std::string jsonStr = base64UrlDecode(token);
    nlohmann::json parsed;
    try {
        parsed = nlohmann::json::parse(jsonStr);
    } catch (...) {
        throw ApiError::validationFailed("Malformed cursor JSON");
    }

    if (!parsed.is_object() || !parsed.contains("c") || !parsed.contains("i") ||
        !parsed["c"].is_string() || !parsed["i"].is_string()) {
        throw ApiError::validationFailed("Malformed cursor fields");
    }

    KeysetCursor cur;
    cur.created_at_iso = parsed["c"].get<std::string>();
    cur.id = parsed["i"].get<std::string>();

    if (!isValidIsoUtcTimestamp(cur.created_at_iso)) {
        throw ApiError::validationFailed("Malformed cursor timestamp");
    }
    if (!common::UuidV7::isValidUuid(cur.id)) {
        throw ApiError::validationFailed("Malformed cursor UUID");
    }

    return cur;
}

} // namespace paystream::domain
