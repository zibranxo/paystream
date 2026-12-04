#pragma once

#include <string>

namespace paystream::domain {

enum class PaymentStatus {
    CREATED,
    PENDING_ACQUIRER,
    AUTHORIZED,
    FAILED,
    CAPTURED,
    VOIDED,
    EXPIRED,
    PARTIALLY_REFUNDED,
    REFUNDED
};

enum class CaptureMethod {
    AUTOMATIC,
    MANUAL
};

std::string toString(PaymentStatus status);
PaymentStatus parsePaymentStatus(const std::string& str);

std::string toString(CaptureMethod method);
CaptureMethod parseCaptureMethod(const std::string& str);

} // namespace paystream::domain
