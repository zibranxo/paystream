#include "domain/PaymentStateMachine.hpp"
#include "domain/Errors.hpp"

namespace paystream::domain {

bool PaymentStateMachine::canTransition(PaymentStatus from, PaymentStatus to) noexcept {
    switch (from) {
        case PaymentStatus::PENDING_ACQUIRER:
            return to == PaymentStatus::AUTHORIZED ||
                   to == PaymentStatus::CAPTURED ||
                   to == PaymentStatus::FAILED;
        case PaymentStatus::AUTHORIZED:
            return to == PaymentStatus::CAPTURED ||
                   to == PaymentStatus::VOIDED ||
                   to == PaymentStatus::EXPIRED;
        case PaymentStatus::CAPTURED:
            return to == PaymentStatus::PARTIALLY_REFUNDED ||
                   to == PaymentStatus::REFUNDED;
        case PaymentStatus::PARTIALLY_REFUNDED:
            return to == PaymentStatus::PARTIALLY_REFUNDED ||
                   to == PaymentStatus::REFUNDED;
        case PaymentStatus::CREATED:
        case PaymentStatus::FAILED:
        case PaymentStatus::VOIDED:
        case PaymentStatus::EXPIRED:
        case PaymentStatus::REFUNDED:
            return false;
    }
    return false;
}

void PaymentStateMachine::assertLegal(PaymentStatus from, PaymentStatus to) {
    if (!canTransition(from, to)) {
        throw ApiError::invalidStateTransition(
            "Illegal payment state transition from " + toString(from) + " to " + toString(to)
        );
    }
}

} // namespace paystream::domain
