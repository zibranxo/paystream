#pragma once

#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "db/PgPool.hpp"
#include "outbox/OutboxRepository.hpp"

namespace paystream::worker {

class OutboxRelayJob {
public:
    OutboxRelayJob(
        db::PgPool& pool,
        outbox::OutboxRepository& outboxRepo,
        common::MetricsRegistry* metrics = nullptr,
        common::Logger* logger = nullptr
    );

    int runOnce();

private:
    db::PgPool& pool_;
    outbox::OutboxRepository& outbox_repo_;
    common::MetricsRegistry* metrics_;
    common::Logger* logger_;
};

} // namespace paystream::worker
