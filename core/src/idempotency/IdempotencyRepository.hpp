#pragma once

#include "db/DbTransaction.hpp"

#include <nlohmann/json.hpp>
#include <optional>
#include <string>

namespace paystream::idempotency {

struct IdempotencyAcquireResult {
    bool is_replay = false;
    int replay_status = 200;
    nlohmann::json replay_body;
    std::optional<std::string> reclaimed_payment_id;
};

class IdempotencyRepository {
public:
    IdempotencyAcquireResult acquireOrCheck(
        db::DbTransaction& tx,
        const std::string& merchantId,
        const std::string& idempotencyKey,
        const std::string& requestHash
    );

    void linkPayment(
        db::DbTransaction& tx,
        const std::string& merchantId,
        const std::string& idempotencyKey,
        const std::string& paymentId
    );

    void finalizeCompleted(
        db::DbTransaction& tx,
        const std::string& merchantId,
        const std::string& idempotencyKey,
        int status,
        const nlohmann::json& body
    );

    void deleteKey(
        db::DbTransaction& tx,
        const std::string& merchantId,
        const std::string& idempotencyKey
    );
};

} // namespace paystream::idempotency
