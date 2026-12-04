#include "idempotency/IdempotencyRepository.hpp"
#include "domain/Errors.hpp"

namespace paystream::idempotency {

IdempotencyAcquireResult IdempotencyRepository::acquireOrCheck(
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
        return IdempotencyAcquireResult{};
    }

    auto existing = tx.execParams(
        "SELECT request_hash, state, payment_id::text, response_status, response_body::text, "
        "       (locked_until > now()) AS still_locked "
        "FROM idempotency_keys "
        "WHERE merchant_id = $1::uuid AND idempotency_key = $2 "
        "FOR UPDATE",
        {merchantId, idempotencyKey}
    );

    if (existing.rows() == 0) {
        auto retryIns = tx.execParams(
            "INSERT INTO idempotency_keys "
            "    (merchant_id, idempotency_key, request_hash, state, locked_until) "
            "VALUES ($1::uuid, $2, $3, 'IN_PROGRESS', now() + interval '30 seconds') "
            "ON CONFLICT (merchant_id, idempotency_key) DO NOTHING "
            "RETURNING state",
            {merchantId, idempotencyKey, requestHash}
        );
        if (retryIns.rows() == 1) {
            return IdempotencyAcquireResult{};
        }
        throw domain::ApiError::idempotencyInProgress(
            "A request with this Idempotency-Key is currently in progress."
        );
    }

    std::string storedHash = existing.getString(0, 0);
    std::string state = existing.getString(0, 1);

    if (storedHash != requestHash) {
        throw domain::ApiError::idempotencyKeyReuse(
            "Idempotency-Key was previously used with a different request payload."
        );
    }

    if (state == "COMPLETED" && !existing.isNull(0, 3)) {
        int status = existing.getInt(0, 3);
        std::string bodyStr = existing.getString(0, 4);
        nlohmann::json bodyJson = bodyStr.empty() ? nlohmann::json(nullptr) : nlohmann::json::parse(bodyStr);
        return IdempotencyAcquireResult{true, status, bodyJson, std::nullopt};
    }

    bool stillLocked = existing.getBool(0, 5);
    if (stillLocked) {
        throw domain::ApiError::idempotencyInProgress(
            "A request with this Idempotency-Key is currently in progress."
        );
    }

    // Reclaim stale IN_PROGRESS lock cleanly
    tx.execParams(
        "UPDATE idempotency_keys "
        "   SET locked_until = now() + interval '30 seconds', updated_at = now() "
        " WHERE merchant_id = $1::uuid AND idempotency_key = $2",
        {merchantId, idempotencyKey}
    );

    IdempotencyAcquireResult res;
    res.reclaimed_payment_id = existing.getOptString(0, 2);
    return res;
}

void IdempotencyRepository::linkPayment(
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

void IdempotencyRepository::finalizeCompleted(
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

void IdempotencyRepository::deleteKey(
    db::DbTransaction& tx,
    const std::string& merchantId,
    const std::string& idempotencyKey
) {
    tx.execParams(
        "DELETE FROM idempotency_keys WHERE merchant_id = $1::uuid AND idempotency_key = $2",
        {merchantId, idempotencyKey}
    );
}

} // namespace paystream::idempotency
