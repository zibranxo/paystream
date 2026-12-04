#pragma once

#include "domain/PaymentStatus.hpp"

namespace paystream::domain {

class PaymentStateMachine {
public:
    static bool canTransition(PaymentStatus from, PaymentStatus to) noexcept;
    static void assertLegal(PaymentStatus from, PaymentStatus to);
};

} // namespace paystream::domain
