#include "payment/PaymentRepository.hpp"
#include "common/UuidV7.hpp"
#include "domain/Errors.hpp"
#include "domain/KeysetCursor.hpp"

namespace paystream::payment {

namespace {

const char* kPaymentColumns =
    "id::text, merchant_id::text, order_reference, amount_minor, captured_minor, refunded_minor, "
    "currency, capture_method, status, acquirer_ref, failure_code, failure_message, "
    "metadata::text, version, "
    "to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"'), "
    "to_char(updated_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')";

domain::PaymentDto mapPaymentRow(const db::PgResult& res, int row) {
    domain::PaymentDto dto;
    dto.id = res.getString(row, 0);
    dto.merchant_id = res.getString(row, 1);
    dto.order_reference = res.getString(row, 2);
    dto.amount_minor = res.getInt64(row, 3);
    dto.captured_minor = res.getInt64(row, 4);
    dto.refunded_minor = res.getInt64(row, 5);
    dto.currency = res.getString(row, 6);
    dto.capture_method = res.getString(row, 7);
    dto.status = res.getString(row, 8);
    dto.acquirer_ref = res.getString(row, 9);
    dto.failure_code = res.getOptString(row, 10);
    dto.failure_message = res.getOptString(row, 11);
    std::string metaStr = res.getString(row, 12);
    if (!metaStr.empty()) {
        try {
            dto.metadata = nlohmann::json::parse(metaStr);
        } catch (...) {
            dto.metadata = nlohmann::json::object();
        }
    }
    dto.version = res.getInt(row, 13);
    dto.created_at = res.getString(row, 14);
    dto.updated_at = res.getString(row, 15);
    return dto;
}

domain::RefundDto mapRefundRow(const db::PgResult& res, int row) {
    domain::RefundDto dto;
    dto.id = res.getString(row, 0);
    dto.payment_id = res.getString(row, 1);
    dto.merchant_id = res.getString(row, 2);
    dto.amount_minor = res.getInt64(row, 3);
    dto.currency = res.getString(row, 4);
    dto.status = res.getString(row, 5);
    dto.acquirer_ref = res.getString(row, 6);
    dto.reason = res.getOptString(row, 7);
    dto.created_at = res.getString(row, 8);
    return dto;
}

} // namespace

std::optional<domain::ApiKeyLookupDto> PaymentRepository::lookupApiKeyByPrefix(
    db::PooledConn& conn,
    const std::string& prefix
) {
    auto res = conn.execParams(
        "SELECT ak.id::text, ak.merchant_id::text, ak.key_prefix, ak.key_hash, ak.mode, "
        "       ak.rate_limit_rps, ak.burst_capacity, m.fee_bps, "
        "       to_char(ak.revoked_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"') "
        "FROM api_keys ak "
        "JOIN merchants m ON m.id = ak.merchant_id "
        "WHERE ak.key_prefix = $1",
        {prefix}
    );
    if (res.rows() == 0) {
        return std::nullopt;
    }
    domain::ApiKeyLookupDto dto;
    dto.api_key_id = res.getString(0, 0);
    dto.merchant_id = res.getString(0, 1);
    dto.key_prefix = res.getString(0, 2);
    dto.key_hash = res.getString(0, 3);
    dto.mode = res.getString(0, 4);
    dto.rate_limit_rps = res.getInt(0, 5);
    dto.burst_capacity = res.getInt(0, 6);
    dto.fee_bps = res.getInt(0, 7);
    dto.revoked_at = res.getOptString(0, 8);
    return dto;
}

int32_t PaymentRepository::getMerchantFeeBps(db::DbTransaction& tx, const std::string& merchantId) {
    auto res = tx.execParams(
        "SELECT fee_bps FROM merchants WHERE id = $1::uuid",
        {merchantId}
    );
    if (res.rows() == 0) {
        throw domain::ApiError::unauthenticated("Merchant not found");
    }
    return static_cast<int32_t>(res.getInt(0, 0));
}

IdempotencyCheckResult PaymentRepository::acquireOrCheckIdempotency(
    db::DbTransaction& tx,
    const std::string& merchantId,
    const std::string& idempotencyKey,
    const std::string& requestHash
) {
    auto ins = tx.execParams(
        "INSERT INTO idempotency_keys "
        "    (merchant_id, idempotency_key, request_hash, state, locked_until) "
        "VALUES ($1::uuid, $2, $3, 'IN_PROGRESS', now() + interval '30 seconds') "
        "ON CONFLICT (merchant_id, idempotency_key) DO NOTHING "
        "RETURNING state",
        {merchantId, idempotencyKey, requestHash}
    );

    if (ins.rows() == 1) {
        return IdempotencyCheckResult{false, 0, nlohmann::json()};
    }

    auto existing = tx.execParams(
        "SELECT request_hash, state, response_status, response_body::text, (locked_until > now()) AS still_locked "
        "FROM idempotency_keys "
        "WHERE merchant_id = $1::uuid AND idempotency_key = $2 "
        "FOR UPDATE",
        {merchantId, idempotencyKey}
    );

    if (existing.rows() == 0) {
        // Rare race where other transaction just deleted the key; retry insert once.
        auto retryIns = tx.execParams(
            "INSERT INTO idempotency_keys "
            "    (merchant_id, idempotency_key, request_hash, state, locked_until) "
            "VALUES ($1::uuid, $2, $3, 'IN_PROGRESS', now() + interval '30 seconds') "
            "ON CONFLICT (merchant_id, idempotency_key) DO NOTHING "
            "RETURNING state",
            {merchantId, idempotencyKey, requestHash}
        );
        if (retryIns.rows() == 1) {
            return IdempotencyCheckResult{false, 0, nlohmann::json()};
        }
        throw domain::ApiError::idempotencyInProgress("A request with this Idempotency-Key is currently in progress.");
    }

    std::string storedHash = existing.getString(0, 0);
    std::string state = existing.getString(0, 1);

    if (storedHash != requestHash) {
        throw domain::ApiError::idempotencyKeyReuse(
            "Idempotency-Key was previously used with a different request payload."
        );
    }

    if (state == "COMPLETED" && !existing.isNull(0, 2)) {
        int status = existing.getInt(0, 2);
        std::string bodyStr = existing.getString(0, 3);
        nlohmann::json bodyJson = bodyStr.empty() ? nlohmann::json(nullptr) : nlohmann::json::parse(bodyStr);
        return IdempotencyCheckResult{true, status, bodyJson};
    }

    bool stillLocked = existing.getBool(0, 4);
    if (stillLocked) {
        throw domain::ApiError::idempotencyInProgress(
            "A request with this Idempotency-Key is currently in progress."
        );
    }

    // Expired IN_PROGRESS lock: take over lease
    tx.execParams(
        "UPDATE idempotency_keys "
        "   SET locked_until = now() + interval '30 seconds', updated_at = now() "
        " WHERE merchant_id = $1::uuid AND idempotency_key = $2",
        {merchantId, idempotencyKey}
    );
    return IdempotencyCheckResult{false, 0, nlohmann::json()};
}

void PaymentRepository::linkIdempotencyPayment(
    db::DbTransaction& tx,
    const std::string& merchantId,
    const std::string& idempotencyKey,
    const std::string& paymentId
) {
    tx.execParams(
        "UPDATE idempotency_keys SET payment_id = $3::uuid, updated_at = now() "
        "WHERE merchant_id = $1::uuid AND idempotency_key = $2",
        {merchantId, idempotencyKey, paymentId}
    );
}

void PaymentRepository::finalizeIdempotencyCompleted(
    db::DbTransaction& tx,
    const std::string& merchantId,
    const std::string& idempotencyKey,
    int status,
    const nlohmann::json& body
) {
    tx.execParams(
        "UPDATE idempotency_keys "
        "   SET state = 'COMPLETED', "
        "       response_status = $3::int, "
        "       response_body = $4::jsonb, "
        "       updated_at = now() "
        " WHERE merchant_id = $1::uuid AND idempotency_key = $2",
        {merchantId, idempotencyKey, std::to_string(status), body.dump()}
    );
}

void PaymentRepository::deleteIdempotencyKey(
    db::DbTransaction& tx,
    const std::string& merchantId,
    const std::string& idempotencyKey
) {
    tx.execParams(
        "DELETE FROM idempotency_keys WHERE merchant_id = $1::uuid AND idempotency_key = $2",
        {merchantId, idempotencyKey}
    );
}

domain::PaymentDto PaymentRepository::insertPendingPayment(
    db::DbTransaction& tx,
    const std::string& paymentId,
    const std::string& merchantId,
    const domain::CreatePaymentRequest& req,
    const std::string& acquirerRef
) {
    std::string sql = std::string(
        "INSERT INTO payments "
        "    (id, merchant_id, order_reference, amount_minor, currency, capture_method, status, acquirer_ref, payment_token, metadata) "
        "VALUES ($1::uuid, $2::uuid, $3, $4::bigint, $5, $6, 'PENDING_ACQUIRER', $7, $8, $9::jsonb) "
        "RETURNING "
    ) + kPaymentColumns;

    auto res = tx.execParams(
        sql.c_str(),
        {
            paymentId,
            merchantId,
            req.order_reference,
            std::to_string(req.amount_minor),
            req.currency,
            domain::toString(req.capture_method),
            acquirerRef,
            req.payment_token,
            req.metadata.is_object() ? req.metadata.dump() : "{}"
        }
    );
    return mapPaymentRow(res, 0);
}

std::optional<domain::PaymentDto> PaymentRepository::findPaymentById(
    db::PooledConn& conn,
    const std::string& paymentId,
    const std::string& merchantId
) {
    std::string sql = std::string("SELECT ") + kPaymentColumns +
                      " FROM payments WHERE id = $1::uuid AND merchant_id = $2::uuid";
    auto res = conn.execParams(sql.c_str(), {paymentId, merchantId});
    if (res.rows() == 0) return std::nullopt;
    return mapPaymentRow(res, 0);
}

std::optional<domain::PaymentDto> PaymentRepository::findPaymentByIdTx(
    db::DbTransaction& tx,
    const std::string& paymentId,
    const std::string& merchantId
) {
    std::string sql = std::string("SELECT ") + kPaymentColumns +
                      " FROM payments WHERE id = $1::uuid AND merchant_id = $2::uuid";
    auto res = tx.execParams(sql.c_str(), {paymentId, merchantId});
    if (res.rows() == 0) return std::nullopt;
    return mapPaymentRow(res, 0);
}

std::optional<domain::PaymentDto> PaymentRepository::transitionPendingToAuthorized(
    db::DbTransaction& tx,
    const std::string& paymentId
) {
    std::string sql = std::string(
        "UPDATE payments "
        "   SET status = 'AUTHORIZED', version = version + 1, updated_at = now() "
        " WHERE id = $1::uuid AND status = 'PENDING_ACQUIRER' "
        "RETURNING "
    ) + kPaymentColumns;
    auto res = tx.execParams(sql.c_str(), {paymentId});
    if (res.rows() == 0) return std::nullopt;
    return mapPaymentRow(res, 0);
}

std::optional<domain::PaymentDto> PaymentRepository::transitionPendingToCaptured(
    db::DbTransaction& tx,
    const std::string& paymentId,
    int64_t capturedMinor
) {
    std::string sql = std::string(
        "UPDATE payments "
        "   SET status = 'CAPTURED', captured_minor = $2::bigint, version = version + 1, updated_at = now() "
        " WHERE id = $1::uuid AND status = 'PENDING_ACQUIRER' "
        "RETURNING "
    ) + kPaymentColumns;
    auto res = tx.execParams(sql.c_str(), {paymentId, std::to_string(capturedMinor)});
    if (res.rows() == 0) return std::nullopt;
    return mapPaymentRow(res, 0);
}

std::optional<domain::PaymentDto> PaymentRepository::transitionPendingToFailed(
    db::DbTransaction& tx,
    const std::string& paymentId,
    const std::string& failureCode,
    const std::string& failureMessage
) {
    std::string sql = std::string(
        "UPDATE payments "
        "   SET status = 'FAILED', failure_code = $2, failure_message = $3, version = version + 1, updated_at = now() "
        " WHERE id = $1::uuid AND status = 'PENDING_ACQUIRER' "
        "RETURNING "
    ) + kPaymentColumns;
    auto res = tx.execParams(sql.c_str(), {paymentId, failureCode, failureMessage});
    if (res.rows() == 0) return std::nullopt;
    return mapPaymentRow(res, 0);
}

std::optional<domain::PaymentDto> PaymentRepository::schedulePendingInquiry(
    db::DbTransaction& tx,
    const std::string& paymentId
) {
    std::string sql = std::string(
        "UPDATE payments "
        "   SET next_inquiry_at = now() + interval '5 seconds', updated_at = now() "
        " WHERE id = $1::uuid AND status = 'PENDING_ACQUIRER' "
        "RETURNING "
    ) + kPaymentColumns;
    auto res = tx.execParams(sql.c_str(), {paymentId});
    if (res.rows() == 0) return std::nullopt;
    return mapPaymentRow(res, 0);
}

std::optional<domain::PaymentDto> PaymentRepository::transitionAuthorizedToCaptured(
    db::DbTransaction& tx,
    const std::string& paymentId,
    const std::string& merchantId,
    int64_t capturedMinor
) {
    std::string sql = std::string(
        "UPDATE payments "
        "   SET status = 'CAPTURED', captured_minor = $3::bigint, version = version + 1, updated_at = now() "
        " WHERE id = $1::uuid "
        "   AND merchant_id = $2::uuid "
        "   AND status = 'AUTHORIZED' "
        "   AND $3::bigint > 0 "
        "   AND $3::bigint <= amount_minor "
        "RETURNING "
    ) + kPaymentColumns;
    auto res = tx.execParams(sql.c_str(), {paymentId, merchantId, std::to_string(capturedMinor)});
    if (res.rows() == 0) return std::nullopt;
    return mapPaymentRow(res, 0);
}

std::optional<domain::PaymentDto> PaymentRepository::transitionAuthorizedToVoided(
    db::DbTransaction& tx,
    const std::string& paymentId,
    const std::string& merchantId
) {
    std::string sql = std::string(
        "UPDATE payments "
        "   SET status = 'VOIDED', version = version + 1, updated_at = now() "
        " WHERE id = $1::uuid "
        "   AND merchant_id = $2::uuid "
        "   AND status = 'AUTHORIZED' "
        "RETURNING "
    ) + kPaymentColumns;
    auto res = tx.execParams(sql.c_str(), {paymentId, merchantId});
    if (res.rows() == 0) return std::nullopt;
    return mapPaymentRow(res, 0);
}

std::optional<ReservedRefundPayment> PaymentRepository::reserveRefundCeiling(
    db::DbTransaction& tx,
    const std::string& paymentId,
    const std::string& merchantId,
    int64_t refundAmountMinor
) {
    std::string sql = std::string(
        "UPDATE payments "
        "   SET refunded_minor = refunded_minor + $3::bigint, "
        "       status = CASE "
        "           WHEN refunded_minor + $3::bigint = captured_minor THEN 'REFUNDED' "
        "           ELSE 'PARTIALLY_REFUNDED' "
        "       END, "
        "       version = version + 1, "
        "       updated_at = now() "
        " WHERE id = $1::uuid "
        "   AND merchant_id = $2::uuid "
        "   AND status IN ('CAPTURED', 'PARTIALLY_REFUNDED') "
        "   AND refunded_minor + $3::bigint <= captured_minor "
        "RETURNING "
    ) + kPaymentColumns + ", payment_token";
    auto res = tx.execParams(sql.c_str(), {paymentId, merchantId, std::to_string(refundAmountMinor)});
    if (res.rows() == 0) return std::nullopt;
    return ReservedRefundPayment{mapPaymentRow(res, 0), res.getString(0, 16)};
}

void PaymentRepository::releaseRefundReservation(
    db::DbTransaction& tx,
    const std::string& paymentId,
    int64_t refundAmountMinor
) {
    tx.execParams(
        "UPDATE payments "
        "   SET refunded_minor = refunded_minor - $2::bigint, "
        "       status = CASE "
        "           WHEN refunded_minor - $2::bigint = 0 THEN 'CAPTURED' "
        "           ELSE 'PARTIALLY_REFUNDED' "
        "       END, "
        "       version = version + 1, "
        "       updated_at = now() "
        " WHERE id = $1::uuid",
        {paymentId, std::to_string(refundAmountMinor)}
    );
}

domain::RefundDto PaymentRepository::insertRefundPending(
    db::DbTransaction& tx,
    const std::string& refundId,
    const std::string& paymentId,
    const std::string& merchantId,
    int64_t amountMinor,
    const std::string& currency,
    const std::string& acquirerRef,
    const std::optional<std::string>& reason
) {
    auto res = tx.execParams(
        "INSERT INTO refunds (id, payment_id, merchant_id, amount_minor, currency, status, acquirer_ref, reason) "
        "VALUES ($1::uuid, $2::uuid, $3::uuid, $4::bigint, $5, 'PENDING', $6, $7) "
        "RETURNING id::text, payment_id::text, merchant_id::text, amount_minor, currency, status, acquirer_ref, reason, "
        "          to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')",
        {
            refundId,
            paymentId,
            merchantId,
            std::to_string(amountMinor),
            currency,
            acquirerRef,
            reason
        }
    );
    return mapRefundRow(res, 0);
}

domain::RefundDto PaymentRepository::updateRefundStatus(
    db::DbTransaction& tx,
    const std::string& refundId,
    const std::string& status
) {
    auto res = tx.execParams(
        "UPDATE refunds SET status = $2 WHERE id = $1::uuid "
        "RETURNING id::text, payment_id::text, merchant_id::text, amount_minor, currency, status, acquirer_ref, reason, "
        "          to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')",
        {refundId, status}
    );
    return mapRefundRow(res, 0);
}

void PaymentRepository::insertPaymentEvent(
    db::DbTransaction& tx,
    const std::string& paymentId,
    const std::optional<std::string>& fromStatus,
    const std::string& toStatus,
    const std::string& actor,
    const std::optional<std::string>& reason,
    const std::optional<std::string>& requestId
) {
    tx.execParams(
        "INSERT INTO payment_events (payment_id, from_status, to_status, actor, reason, request_id) "
        "VALUES ($1::uuid, $2, $3, $4, $5, $6)",
        {paymentId, fromStatus, toStatus, actor, reason, requestId}
    );
}

void PaymentRepository::insertOutboxEvent(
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

domain::PaymentListDto PaymentRepository::listPaymentsKeyset(
    db::PooledConn& conn,
    const std::string& merchantId,
    const std::optional<std::string>& statusFilter,
    int limit,
    const std::optional<std::string>& cursorToken
) {
    std::optional<domain::KeysetCursor> cursor;
    if (cursorToken.has_value() && !cursorToken->empty()) {
        cursor = domain::KeysetCursor::decode(*cursorToken);
    }

    int fetchLimit = limit + 1;
    std::vector<std::optional<std::string>> params;
    std::string sql = std::string("SELECT ") + kPaymentColumns + " FROM payments WHERE merchant_id = $1::uuid ";
    params.push_back(merchantId);

    int nextParam = 2;
    if (statusFilter.has_value() && !statusFilter->empty()) {
        sql += "AND status = $" + std::to_string(nextParam++) + " ";
        params.push_back(*statusFilter);
    }
    if (cursor.has_value()) {
        std::string cParam = "$" + std::to_string(nextParam++);
        std::string iParam = "$" + std::to_string(nextParam++);
        sql += "AND (created_at, id) < (" + cParam + "::timestamptz, " + iParam + "::uuid) ";
        params.push_back(cursor->created_at_iso);
        params.push_back(cursor->id);
    }
    sql += "ORDER BY created_at DESC, id DESC LIMIT $" + std::to_string(nextParam++) + "::int";
    params.push_back(std::to_string(fetchLimit));

    auto res = conn.execParams(sql.c_str(), params);
    domain::PaymentListDto listDto;
    int count = res.rows();
    if (count > limit) {
        listDto.has_more = true;
        count = limit;
    } else {
        listDto.has_more = false;
    }

    listDto.data.reserve(static_cast<size_t>(count));
    for (int r = 0; r < count; ++r) {
        listDto.data.push_back(mapPaymentRow(res, r));
    }

    if (listDto.has_more && !listDto.data.empty()) {
        const auto& last = listDto.data.back();
        listDto.next_cursor = domain::KeysetCursor::encode(last.created_at, last.id);
    }
    return listDto;
}

domain::PaymentListDto PaymentRepository::listPaymentsOffset(
    db::PooledConn& conn,
    const std::string& merchantId,
    const std::optional<std::string>& statusFilter,
    int limit,
    int offset
) {
    int fetchLimit = limit + 1;
    std::vector<std::optional<std::string>> params;
    std::string sql = std::string("SELECT ") + kPaymentColumns + " FROM payments WHERE merchant_id = $1::uuid ";
    params.push_back(merchantId);

    int nextParam = 2;
    if (statusFilter.has_value() && !statusFilter->empty()) {
        sql += "AND status = $" + std::to_string(nextParam++) + " ";
        params.push_back(*statusFilter);
    }
    std::string limitParam = "$" + std::to_string(nextParam++);
    std::string offsetParam = "$" + std::to_string(nextParam++);
    sql += "ORDER BY created_at DESC, id DESC LIMIT " + limitParam + "::int OFFSET " + offsetParam + "::int";
    params.push_back(std::to_string(fetchLimit));
    params.push_back(std::to_string(offset));

    auto res = conn.execParams(sql.c_str(), params);
    domain::PaymentListDto listDto;
    int count = res.rows();
    if (count > limit) {
        listDto.has_more = true;
        count = limit;
    }
    listDto.data.reserve(static_cast<size_t>(count));
    for (int r = 0; r < count; ++r) {
        listDto.data.push_back(mapPaymentRow(res, r));
    }
    return listDto;
}

std::vector<domain::PaymentEventDto> PaymentRepository::getPaymentEvents(
    db::PooledConn& conn,
    const std::string& paymentId
) {
    auto res = conn.execParams(
        "SELECT id, payment_id::text, from_status, to_status, actor, reason, request_id, "
        "       to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"') "
        "FROM payment_events "
        "WHERE payment_id = $1::uuid "
        "ORDER BY id ASC",
        {paymentId}
    );
    std::vector<domain::PaymentEventDto> out;
    out.reserve(static_cast<size_t>(res.rows()));
    for (int r = 0; r < res.rows(); ++r) {
        domain::PaymentEventDto ev;
        ev.id = res.getInt64(r, 0);
        ev.payment_id = res.getString(r, 1);
        ev.from_status = res.getOptString(r, 2);
        ev.to_status = res.getString(r, 3);
        ev.actor = res.getString(r, 4);
        ev.reason = res.getOptString(r, 5);
        ev.request_id = res.getOptString(r, 6);
        ev.created_at = res.getString(r, 7);
        out.push_back(std::move(ev));
    }
    return out;
}

} // namespace paystream::payment
