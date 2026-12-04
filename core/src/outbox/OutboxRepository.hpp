#pragma once

#include "db/DbTransaction.hpp"
#include "db/PgPool.hpp"

#include <nlohmann/json.hpp>
#include <string>

namespace paystream::outbox {

class OutboxRepository {
public:
    static void insertEvent(
        db::DbTransaction& tx,
        const std::string& aggregateId,
        const std::string& merchantId,
        const std::string& eventType,
        const nlohmann::json& data
    );

    int relayBatch(db::PgPool& pool, int limit = 100);
    double getOldestUnpublishedSeconds(db::PgPool& pool);
};

} // namespace paystream::outbox
