#include "worker/LedgerBalanceAuditJob.hpp"

namespace paystream::worker {

LedgerBalanceAuditJob::LedgerBalanceAuditJob(
    db::PgPool& pool,
    ledger::LedgerRepository& ledgerRepo,
    common::MetricsRegistry& metrics,
    common::Logger* logger
)
    : pool_(pool), ledger_repo_(ledgerRepo), metrics_(metrics), logger_(logger) {}

void LedgerBalanceAuditJob::runOnce() {
    auto conn = pool_.acquire();
    auto imbalances = ledger_repo_.getImbalanceByCurrency(conn);
    for (const auto& [ccy, imbalance] : imbalances) {
        metrics_.setLedgerImbalance(ccy, imbalance);
        if (imbalance != 0 && logger_) {
            logger_->error("ledger_imbalance_detected", {
                {"currency", ccy},
                {"imbalance_minor", imbalance}
            });
        }
    }
}

} // namespace paystream::worker
