#include "worker/OutboxRelayJob.hpp"

namespace paystream::worker {

OutboxRelayJob::OutboxRelayJob(
    db::PgPool& pool,
    outbox::OutboxRepository& outboxRepo,
    common::MetricsRegistry* metrics,
    common::Logger* logger
)
    : pool_(pool), outbox_repo_(outboxRepo), metrics_(metrics), logger_(logger) {}

int OutboxRelayJob::runOnce() {
    int relayed = outbox_repo_.relayBatch(pool_, 100);
    if (metrics_) {
        metrics_->setOutboxOldestUnpublished(outbox_repo_.getOldestUnpublishedSeconds(pool_));
    }
    if (logger_ && relayed > 0) {
        logger_->info("outbox_relay_processed", {{"count", relayed}});
    }
    return relayed;
}

} // namespace paystream::worker
