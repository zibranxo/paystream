#pragma once

#include <string>

namespace paystream::domain {

struct KeysetCursor {
    std::string created_at_iso; // YYYY-MM-DDTHH:MM:SS.uuuuuuZ
    std::string id;             // UUID

    static std::string encode(const std::string& createdAtIso, const std::string& id);
    static KeysetCursor decode(const std::string& token);

    static bool isValidIsoUtcTimestamp(const std::string& ts);
};

} // namespace paystream::domain
