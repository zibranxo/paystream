#pragma once

#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "db/PgPool.hpp"
#include "payment/PaymentRepository.hpp"

namespace paystream::worker {

class AuthExpirationJob {
public:
    AuthExpirationJob(
        db::PgPool& pool,
        payment::PaymentRepository& paymentRepo,
        int expiryHours = 168,
        common::MetricsRegistry* metrics = nullptr,
        common::Logger* logger = nullptr
    );

    int runOnce();

private:
    db::PgPool& pool_;
    payment::PaymentRepository& payment_repo_;
    int expiry_hours_;
    common::MetricsRegistry* metrics_;
    common::Logger* logger_;
};

} // namespace paystream::worker
