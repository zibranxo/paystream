#pragma once

#include <cstdint>
#include <string>

namespace paystream::outbox {

class HmacSigner {
public:
    static std::string sign(const std::string& rawBody, const std::string& secret, int64_t timestampSec);
    static std::string signNow(const std::string& rawBody, const std::string& secret);

    static bool verify(
        const std::string& rawBody,
        const std::string& signatureHeader,
        const std::string& secretCurrent,
        const std::string& secretPrevious,
        int64_t nowSec,
        int64_t maxSkewSec = 300
    );
};

} // namespace paystream::outbox
