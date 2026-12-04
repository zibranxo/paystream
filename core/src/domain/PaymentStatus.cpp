#include "domain/PaymentStatus.hpp"
#include "domain/Errors.hpp"

namespace paystream::domain {

std::string toString(PaymentStatus status) {
    switch (status) {
        case PaymentStatus::CREATED: return "CREATED";
        case PaymentStatus::PENDING_ACQUIRER: return "PENDING_ACQUIRER";
        case PaymentStatus::AUTHORIZED: return "AUTHORIZED";
        case PaymentStatus::FAILED: return "FAILED";
        case PaymentStatus::CAPTURED: return "CAPTURED";
        case PaymentStatus::VOIDED: return "VOIDED";
        case PaymentStatus::EXPIRED: return "EXPIRED";
        case PaymentStatus::PARTIALLY_REFUNDED: return "PARTIALLY_REFUNDED";
        case PaymentStatus::REFUNDED: return "REFUNDED";
    }
    throw ApiError::internalError("Unknown PaymentStatus");
}

PaymentStatus parsePaymentStatus(const std::string& str) {
    if (str == "CREATED") return PaymentStatus::CREATED;
    if (str == "PENDING_ACQUIRER") return PaymentStatus::PENDING_ACQUIRER;
    if (str == "AUTHORIZED") return PaymentStatus::AUTHORIZED;
    if (str == "FAILED") return PaymentStatus::FAILED;
    if (str == "CAPTURED") return PaymentStatus::CAPTURED;
    if (str == "VOIDED") return PaymentStatus::VOIDED;
    if (str == "EXPIRED") return PaymentStatus::EXPIRED;
    if (str == "PARTIALLY_REFUNDED") return PaymentStatus::PARTIALLY_REFUNDED;
    if (str == "REFUNDED") return PaymentStatus::REFUNDED;
    throw ApiError::validationFailed("Invalid payment status: " + str);
}

std::string toString(CaptureMethod method) {
    switch (method) {
        case CaptureMethod::AUTOMATIC: return "AUTOMATIC";
        case CaptureMethod::MANUAL: return "MANUAL";
    }
    throw ApiError::internalError("Unknown CaptureMethod");
}

CaptureMethod parseCaptureMethod(const std::string& str) {
    if (str == "AUTOMATIC") return CaptureMethod::AUTOMATIC;
    if (str == "MANUAL") return CaptureMethod::MANUAL;
    throw ApiError::validationFailed("Invalid capture_method: " + str);
}

} // namespace paystream::domain
