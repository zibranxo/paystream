#pragma once

#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "db/PgPool.hpp"
#include "ledger/LedgerRepository.hpp"

namespace paystream::worker {

class LedgerBalanceAuditJob {
public:
    LedgerBalanceAuditJob(
        db::PgPool& pool,
        ledger::LedgerRepository& ledgerRepo,
        common::MetricsRegistry& metrics,
        common::Logger* logger = nullptr
    );

    void runOnce();

private:
    db::PgPool& pool_;
    ledger::LedgerRepository& ledger_repo_;
    common::MetricsRegistry& metrics_;
    common::Logger* logger_;
};

} // namespace paystream::worker
