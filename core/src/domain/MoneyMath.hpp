#pragma once

#include <cstdint>
#include <string>

namespace paystream::domain {

// Strict integer-only money arithmetic; zero float/double types allowed.
class MoneyMath {
public:
    static void validatePositiveMinor(int64_t amountMinor, const char* fieldName = "amount_minor");
    static bool isValidCurrency(const std::string& currency);
    static void validateCurrency(const std::string& currency);
    static int64_t calculateFee(int64_t amountMinor, int32_t feeBps);
};

} // namespace paystream::domain
