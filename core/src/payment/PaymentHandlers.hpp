#pragma once

#include "common/Config.hpp"
#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "db/PgPool.hpp"
#include "payment/PaymentService.hpp"

#include <httplib.h>

namespace paystream::payment {

class PaymentHandlers {
public:
    PaymentHandlers(
        PaymentService& paymentService,
        db::PgPool& pool,
        const common::Config& cfg,
        common::MetricsRegistry& metrics,
        common::Logger& logger
    );

    void registerRoutes(httplib::Server& server);
    static void registerHealthRoutes(
        httplib::Server& server,
        db::PgPool& pool,
        const std::string& serviceName,
        common::MetricsRegistry& metrics
    );

private:
    PaymentService& service_;
    db::PgPool& pool_;
    const common::Config& cfg_;
    common::MetricsRegistry& metrics_;
    common::Logger& logger_;
};

} // namespace paystream::payment
