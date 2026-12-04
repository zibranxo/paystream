#pragma once

#include <string>

namespace paystream::common {

class UuidV7 {
public:
    static std::string next();
    static bool isValidUuid(const std::string& value);
    static std::string normalizeLower(const std::string& value);
};

} // namespace paystream::common
