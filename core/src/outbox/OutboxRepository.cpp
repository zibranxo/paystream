#include "outbox/OutboxRepository.hpp"
#include "common/UuidV7.hpp"
#include "db/DbTransaction.hpp"

#include <string>
#include <vector>

namespace paystream::outbox {

void OutboxRepository::insertEvent(
    db::DbTransaction& tx,
    const std::string& aggregateId,
    const std::string& merchantId,
    const std::string& eventType,
    const nlohmann::json& data
) {
    std::string evtId = "evt_" + common::UuidV7::next();
    auto tsRes = tx.exec("SELECT to_char(now() AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"')");
    std::string createdAt = tsRes.rows() > 0 ? tsRes.getString(0, 0) : "1970-01-01T00:00:00Z";

    nlohmann::json envelope = {
        {"id", evtId},
        {"type", eventType},
        {"created_at", createdAt},
        {"merchant_id", merchantId},
        {"data", data}
    };

    tx.execParams(
        "INSERT INTO outbox_events (aggregate_id, merchant_id, event_type, payload) "
        "VALUES ($1::uuid, $2::uuid, $3, $4::jsonb)",
        {aggregateId, merchantId, eventType, envelope.dump()}
    );
}

int OutboxRepository::relayBatch(db::PgPool& pool, int limit) {
    auto conn = pool.acquire();
    db::DbTransaction tx(conn);

    auto eventsRes = tx.execParams(
        "SELECT id, merchant_id::text, event_type, payload::text "
        "FROM outbox_events "
        "WHERE published_at IS NULL "
        "ORDER BY id ASC "
        "LIMIT $1::int "
        "FOR UPDATE SKIP LOCKED",
        {std::to_string(limit)}
    );

    int count = eventsRes.rows();
    for (int r = 0; r < count; ++r) {
        std::string outboxId = eventsRes.getString(r, 0);
        std::string merchantId = eventsRes.getString(r, 1);
        std::string eventType = eventsRes.getString(r, 2);
        std::string payloadRaw = eventsRes.getString(r, 3);

        auto endpointsRes = tx.execParams(
            "SELECT id::text FROM webhook_endpoints WHERE merchant_id = $1::uuid AND enabled = TRUE",
            {merchantId}
        );

        for (int e = 0; e < endpointsRes.rows(); ++e) {
            std::string endpointId = endpointsRes.getString(e, 0);
            std::string deliveryId = common::UuidV7::next();
            tx.execParams(
                "INSERT INTO webhook_deliveries "
                "    (id, outbox_event_id, endpoint_id, merchant_id, event_type, payload, status, next_attempt_at) "
                "VALUES ($1::uuid, $2::bigint, $3::uuid, $4::uuid, $5, $6::jsonb, 'PENDING', now()) "
                "ON CONFLICT (outbox_event_id, endpoint_id) DO NOTHING",
                {deliveryId, outboxId, endpointId, merchantId, eventType, payloadRaw}
            );
        }

        tx.execParams(
            "UPDATE outbox_events SET published_at = now() WHERE id = $1::bigint",
            {outboxId}
        );
    }

    tx.commit();
    return count;
}

double OutboxRepository::getOldestUnpublishedSeconds(db::PgPool& pool) {
    auto conn = pool.acquire();
    auto res = conn.exec(
        "SELECT COALESCE(EXTRACT(EPOCH FROM (now() - MIN(created_at))), 0.0)::text "
        "FROM outbox_events "
        "WHERE published_at IS NULL"
    );
    if (res.rows() == 0) return 0.0;
    try {
        double v = std::stod(res.getString(0, 0));
        return v < 0.0 ? 0.0 : v;
    } catch (...) {
        return 0.0;
    }
}

} // namespace paystream::outbox
