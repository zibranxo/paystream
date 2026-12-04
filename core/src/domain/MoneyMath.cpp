#include "domain/MoneyMath.hpp"
#include "domain/Errors.hpp"

#include <string>

namespace paystream::domain {

void MoneyMath::validatePositiveMinor(int64_t amountMinor, const char* fieldName) {
    if (amountMinor <= 0) {
        throw ApiError::validationFailed(std::string(fieldName) + " must be a positive integer");
    }
}

bool MoneyMath::isValidCurrency(const std::string& currency) {
    if (currency.size() != 3) return false;
    for (unsigned char c : currency) {
        if (c < 'A' || c > 'Z') return false;
    }
    return true;
}

void MoneyMath::validateCurrency(const std::string& currency) {
    if (!isValidCurrency(currency)) {
        throw ApiError::validationFailed("currency must be an ISO-4217 3-letter uppercase code");
    }
}

int64_t MoneyMath::calculateFee(int64_t amountMinor, int32_t feeBps) {
    if (amountMinor < 0) {
        throw ApiError::validationFailed("amount_minor must be non-negative for fee calculation");
    }
    if (feeBps < 0 || feeBps > 10000) {
        throw ApiError::validationFailed("fee_bps must be between 0 and 10000");
    }
    if (amountMinor == 0 || feeBps == 0) {
        return 0;
    }

    __extension__ using Int128 = __int128;
    Int128 product = static_cast<Int128>(amountMinor) * static_cast<Int128>(feeBps);
    int64_t quotient = static_cast<int64_t>(product / 10000);
    int64_t remainder = static_cast<int64_t>(product % 10000);

    // HALF_EVEN (banker's rounding)
    int64_t twiceRem = remainder * 2;
    bool roundUp = (twiceRem > 10000) || (twiceRem == 10000 && (quotient & 1) == 1);
    return quotient + (roundUp ? 1 : 0);
}

} // namespace paystream::domain
