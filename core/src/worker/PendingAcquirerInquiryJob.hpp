#pragma once

#include "acquirer/AcquirerClient.hpp"
#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "db/PgPool.hpp"
#include "ledger/LedgerService.hpp"
#include "payment/PaymentRepository.hpp"

namespace paystream::worker {

class PendingAcquirerInquiryJob {
public:
    PendingAcquirerInquiryJob(
        db::PgPool& pool,
        acquirer::AcquirerClient& acquirer,
        ledger::LedgerService& ledgerService,
        payment::PaymentRepository& paymentRepo,
        common::MetricsRegistry* metrics = nullptr,
        common::Logger* logger = nullptr
    );

    int runOnce();

private:
    db::PgPool& pool_;
    acquirer::AcquirerClient& acquirer_;
    ledger::LedgerService& ledger_service_;
    payment::PaymentRepository& payment_repo_;
    common::MetricsRegistry* metrics_;
    common::Logger* logger_;
};

} // namespace paystream::worker
