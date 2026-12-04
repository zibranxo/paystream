#include "outbox/WebhookRepository.hpp"
#include "common/UuidV7.hpp"
#include "db/DbTransaction.hpp"
#include "domain/Errors.hpp"

#include <algorithm>
#include <random>

namespace paystream::outbox {

namespace {

const char* kDeliveryColumns =
    "id::text, outbox_event_id, endpoint_id::text, merchant_id::text, event_type, "
    "payload::text, status, attempts, last_http_status, last_error, "
    "to_char(next_attempt_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"'), "
    "to_char(delivered_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"'), "
    "to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')";

WebhookEndpointDto mapEndpointRow(const db::PgResult& res, int row) {
    WebhookEndpointDto dto;
    dto.id = res.getString(row, 0);
    dto.merchant_id = res.getString(row, 1);
    dto.url = res.getString(row, 2);
    dto.enabled = res.getBool(row, 3);
    dto.consecutive_failures = res.getInt(row, 4);
    dto.created_at = res.getString(row, 5);
    return dto;
}

WebhookDeliveryDto mapDeliveryRow(const db::PgResult& res, int row) {
    WebhookDeliveryDto dto;
    dto.id = res.getString(row, 0);
    dto.outbox_event_id = res.getInt64(row, 1);
    dto.endpoint_id = res.getString(row, 2);
    dto.merchant_id = res.getString(row, 3);
    dto.event_type = res.getString(row, 4);
    std::string pStr = res.getString(row, 5);
    try {
        dto.payload = pStr.empty() ? nlohmann::json::object() : nlohmann::json::parse(pStr);
    } catch (...) {
        dto.payload = nlohmann::json::object();
    }
    dto.status = res.getString(row, 6);
    dto.attempts = res.getInt(row, 7);
    if (!res.isNull(row, 8)) dto.last_http_status = res.getInt(row, 8);
    dto.last_error = res.getOptString(row, 9);
    dto.next_attempt_at = res.getString(row, 10);
    dto.delivered_at = res.getOptString(row, 11);
    dto.created_at = res.getString(row, 12);
    return dto;
}

} // namespace

std::vector<WebhookEndpointDto> WebhookRepository::listEndpoints(db::PooledConn& conn, const std::string& merchantId) {
    auto res = conn.execParams(
        "SELECT id::text, merchant_id::text, url, enabled, consecutive_failures, "
        "       to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"') "
        "FROM webhook_endpoints "
        "WHERE merchant_id = $1::uuid "
        "ORDER BY created_at DESC, id DESC",
        {merchantId}
    );
    std::vector<WebhookEndpointDto> out;
    out.reserve(static_cast<size_t>(res.rows()));
    for (int r = 0; r < res.rows(); ++r) {
        out.push_back(mapEndpointRow(res, r));
    }
    return out;
}

WebhookEndpointDto WebhookRepository::createEndpoint(
    db::PooledConn& conn,
    const std::string& merchantId,
    const std::string& url,
    const std::string& secretCurrent,
    const std::optional<std::string>& secretPrevious
) {
    std::string id = common::UuidV7::next();
    auto res = conn.execParams(
        "INSERT INTO webhook_endpoints (id, merchant_id, url, secret_current, secret_previous) "
        "VALUES ($1::uuid, $2::uuid, $3, $4, $5) "
        "RETURNING id::text, merchant_id::text, url, enabled, consecutive_failures, "
        "          to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')",
        {id, merchantId, url, secretCurrent, secretPrevious}
    );
    return mapEndpointRow(res, 0);
}

std::vector<WebhookDeliveryDto> WebhookRepository::listDeliveries(db::PooledConn& conn, const std::string& merchantId) {
    std::string sql = std::string("SELECT ") + kDeliveryColumns +
                      " FROM webhook_deliveries WHERE merchant_id = $1::uuid ORDER BY created_at DESC, id DESC LIMIT 200";
    auto res = conn.execParams(sql.c_str(), {merchantId});
    std::vector<WebhookDeliveryDto> out;
    out.reserve(static_cast<size_t>(res.rows()));
    for (int r = 0; r < res.rows(); ++r) {
        out.push_back(mapDeliveryRow(res, r));
    }
    return out;
}

std::optional<WebhookDeliveryDto> WebhookRepository::replayDelivery(
    db::PooledConn& conn,
    const std::string& merchantId,
    const std::string& deliveryId
) {
    std::string sql = std::string(
        "UPDATE webhook_deliveries "
        "   SET status = 'PENDING', "
        "       attempts = 0, "
        "       next_attempt_at = now(), "
        "       last_error = NULL, "
        "       last_http_status = NULL, "
        "       delivered_at = NULL "
        " WHERE id = $1::uuid AND merchant_id = $2::uuid "
        "RETURNING "
    ) + kDeliveryColumns;
    auto res = conn.execParams(sql.c_str(), {deliveryId, merchantId});
    if (res.rows() == 0) return std::nullopt;
    return mapDeliveryRow(res, 0);
}

std::vector<ClaimedDelivery> WebhookRepository::claimDueDeliveries(db::PgPool& pool, int limit) {
    auto conn = pool.acquire();
    db::DbTransaction tx(conn);

    auto res = tx.execParams(
        "SELECT wd.id::text, wd.outbox_event_id, wd.endpoint_id::text, wd.merchant_id::text, "
        "       wd.event_type, wd.payload::text, wd.attempts, "
        "       we.url, we.secret_current, we.secret_previous "
        "FROM webhook_deliveries wd "
        "JOIN webhook_endpoints we ON we.id = wd.endpoint_id "
        "WHERE wd.status IN ('PENDING', 'RETRYING') "
        "  AND wd.next_attempt_at <= now() "
        "  AND we.enabled = TRUE "
        "ORDER BY wd.next_attempt_at ASC "
        "LIMIT $1::int "
        "FOR UPDATE OF wd SKIP LOCKED",
        {std::to_string(limit)}
    );

    std::vector<ClaimedDelivery> out;
    out.reserve(static_cast<size_t>(res.rows()));

    for (int r = 0; r < res.rows(); ++r) {
        ClaimedDelivery item;
        item.id = res.getString(r, 0);
        item.outbox_event_id = res.getInt64(r, 1);
        item.endpoint_id = res.getString(r, 2);
        item.merchant_id = res.getString(r, 3);
        item.event_type = res.getString(r, 4);
        item.payload_raw = res.getString(r, 5);
        try {
            auto j = nlohmann::json::parse(item.payload_raw);
            item.event_id = j.value("id", "");
        } catch (...) {
        }
        item.attempts = res.getInt(r, 6);
        item.url = res.getString(r, 7);
        item.secret_current = res.getString(r, 8);
        item.secret_previous = res.getOptString(r, 9);

        // Lease so concurrent dispatchers skip while HTTP is in flight; crash recovery resumes after 30s
        tx.execParams(
            "UPDATE webhook_deliveries SET next_attempt_at = now() + interval '30 seconds' WHERE id = $1::uuid",
            {item.id}
        );

        out.push_back(std::move(item));
    }

    tx.commit();
    return out;
}

void WebhookRepository::markDelivered(
    db::PgPool& pool,
    const std::string& deliveryId,
    const std::string& endpointId,
    int httpStatus
) {
    auto conn = pool.acquire();
    db::DbTransaction tx(conn);
    tx.execParams(
        "UPDATE webhook_deliveries "
        "   SET status = 'DELIVERED', "
        "       attempts = attempts + 1, "
        "       last_http_status = $2::int, "
        "       last_error = NULL, "
        "       delivered_at = now() "
        " WHERE id = $1::uuid",
        {deliveryId, std::to_string(httpStatus)}
    );
    tx.execParams(
        "UPDATE webhook_endpoints SET consecutive_failures = 0 WHERE id = $1::uuid",
        {endpointId}
    );
    tx.commit();
}

void WebhookRepository::markSsrfBlocked(
    db::PgPool& pool,
    const std::string& deliveryId,
    const std::string& endpointId,
    const std::string& reason
) {
    auto conn = pool.acquire();
    db::DbTransaction tx(conn);
    (void)reason;
    tx.execParams(
        "UPDATE webhook_deliveries "
        "   SET status = 'DEAD_LETTERED', "
        "       attempts = attempts + 1, "
        "       last_http_status = NULL, "
        "       last_error = 'ssrf_blocked' "
        " WHERE id = $1::uuid",
        {deliveryId}
    );
    tx.execParams(
        "UPDATE webhook_endpoints "
        "   SET consecutive_failures = consecutive_failures + 1, "
        "       enabled = CASE WHEN consecutive_failures + 1 >= 20 THEN FALSE ELSE enabled END "
        " WHERE id = $1::uuid",
        {endpointId}
    );
    tx.commit();
}

void WebhookRepository::markAttemptFailed(
    db::PgPool& pool,
    const std::string& deliveryId,
    const std::string& endpointId,
    int currentAttempts,
    std::optional<int> httpStatus,
    const std::string& lastError,
    const std::vector<int>& retryDelaysMs,
    bool& outDeadLettered
) {
    int nextAttempts = currentAttempts + 1;
    outDeadLettered = (nextAttempts >= 5);

    auto conn = pool.acquire();
    db::DbTransaction tx(conn);

    if (outDeadLettered) {
        tx.execParams(
            "UPDATE webhook_deliveries "
            "   SET status = 'DEAD_LETTERED', "
            "       attempts = $2::int, "
            "       last_http_status = $3::int, "
            "       last_error = $4 "
            " WHERE id = $1::uuid",
            {
                deliveryId,
                std::to_string(nextAttempts),
                httpStatus.has_value() ? std::optional<std::string>(std::to_string(*httpStatus)) : std::nullopt,
                lastError
            }
        );
    } else {
        int idx = std::min(nextAttempts - 1, static_cast<int>(retryDelaysMs.size()) - 1);
        int baseMs = (idx >= 0 && !retryDelaysMs.empty()) ? retryDelaysMs[static_cast<size_t>(idx)] : 10000;
        thread_local std::mt19937 rng(std::random_device{}());
        std::uniform_int_distribution<int> jitterDist(80, 120);
        int jitteredMs = std::max(50, (baseMs * jitterDist(rng)) / 100);

        tx.execParams(
            "UPDATE webhook_deliveries "
            "   SET status = 'RETRYING', "
            "       attempts = $2::int, "
            "       last_http_status = $3::int, "
            "       last_error = $4, "
            "       next_attempt_at = now() + ($5::bigint * interval '1 millisecond') "
            " WHERE id = $1::uuid",
            {
                deliveryId,
                std::to_string(nextAttempts),
                httpStatus.has_value() ? std::optional<std::string>(std::to_string(*httpStatus)) : std::nullopt,
                lastError,
                std::to_string(jitteredMs)
            }
        );
    }

    tx.execParams(
        "UPDATE webhook_endpoints "
        "   SET consecutive_failures = consecutive_failures + 1, "
        "       enabled = CASE WHEN consecutive_failures + 1 >= 20 THEN FALSE ELSE enabled END "
        " WHERE id = $1::uuid",
        {endpointId}
    );

    tx.commit();
}

} // namespace paystream::outbox
