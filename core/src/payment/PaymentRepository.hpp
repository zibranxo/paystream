#pragma once

#include "db/DbTransaction.hpp"
#include "db/PgPool.hpp"
#include "domain/PaymentDtos.hpp"
#include "domain/PaymentStatus.hpp"
#include "idempotency/IdempotencyRepository.hpp"

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace paystream::payment {

using IdempotencyCheckResult = idempotency::IdempotencyAcquireResult;

struct ReservedRefundPayment {
    domain::PaymentDto payment;
    std::string payment_token;
};

class PaymentRepository {
public:
    std::optional<domain::ApiKeyLookupDto> lookupApiKeyByPrefix(db::PooledConn& conn, const std::string& prefix);

    int32_t getMerchantFeeBps(db::DbTransaction& tx, const std::string& merchantId);

    IdempotencyCheckResult acquireOrCheckIdempotency(
        db::DbTransaction& tx,
        const std::string& merchantId,
        const std::string& idempotencyKey,
        const std::string& requestHash
    );

    void linkIdempotencyPayment(
        db::DbTransaction& tx,
        const std::string& merchantId,
        const std::string& idempotencyKey,
        const std::string& paymentId
    );

    void finalizeIdempotencyCompleted(
        db::DbTransaction& tx,
        const std::string& merchantId,
        const std::string& idempotencyKey,
        int status,
        const nlohmann::json& body
    );

    void deleteIdempotencyKey(
        db::DbTransaction& tx,
        const std::string& merchantId,
        const std::string& idempotencyKey
    );

    domain::PaymentDto insertPendingPayment(
        db::DbTransaction& tx,
        const std::string& paymentId,
        const std::string& merchantId,
        const domain::CreatePaymentRequest& req,
        const std::string& acquirerRef
    );

    std::optional<domain::PaymentDto> findPaymentById(
        db::PooledConn& conn,
        const std::string& paymentId,
        const std::string& merchantId
    );

    std::optional<domain::PaymentDto> findPaymentByIdTx(
        db::DbTransaction& tx,
        const std::string& paymentId,
        const std::string& merchantId
    );

    std::optional<domain::PaymentDto> transitionPendingToAuthorized(
        db::DbTransaction& tx,
        const std::string& paymentId
    );

    std::optional<domain::PaymentDto> transitionPendingToCaptured(
        db::DbTransaction& tx,
        const std::string& paymentId,
        int64_t capturedMinor
    );

    std::optional<domain::PaymentDto> transitionPendingToFailed(
        db::DbTransaction& tx,
        const std::string& paymentId,
        const std::string& failureCode,
        const std::string& failureMessage
    );

    std::optional<domain::PaymentDto> schedulePendingInquiry(
        db::DbTransaction& tx,
        const std::string& paymentId
    );

    std::optional<domain::PaymentDto> transitionAuthorizedToCaptured(
        db::DbTransaction& tx,
        const std::string& paymentId,
        const std::string& merchantId,
        int64_t capturedMinor
    );

    std::optional<domain::PaymentDto> transitionAuthorizedToVoided(
        db::DbTransaction& tx,
        const std::string& paymentId,
        const std::string& merchantId
    );

    std::optional<ReservedRefundPayment> reserveRefundCeiling(
        db::DbTransaction& tx,
        const std::string& paymentId,
        const std::string& merchantId,
        int64_t refundAmountMinor
    );

    void releaseRefundReservation(
        db::DbTransaction& tx,
        const std::string& paymentId,
        int64_t refundAmountMinor
    );

    domain::RefundDto insertRefundPending(
        db::DbTransaction& tx,
        const std::string& refundId,
        const std::string& paymentId,
        const std::string& merchantId,
        int64_t amountMinor,
        const std::string& currency,
        const std::string& acquirerRef,
        const std::optional<std::string>& reason
    );

    domain::RefundDto updateRefundStatus(
        db::DbTransaction& tx,
        const std::string& refundId,
        const std::string& status
    );

    void insertPaymentEvent(
        db::DbTransaction& tx,
        const std::string& paymentId,
        const std::optional<std::string>& fromStatus,
        const std::string& toStatus,
        const std::string& actor,
        const std::optional<std::string>& reason,
        const std::optional<std::string>& requestId
    );

    void insertOutboxEvent(
        db::DbTransaction& tx,
        const std::string& aggregateId,
        const std::string& merchantId,
        const std::string& eventType,
        const nlohmann::json& data
    );

    domain::PaymentListDto listPaymentsKeyset(
        db::PooledConn& conn,
        const std::string& merchantId,
        const std::optional<std::string>& statusFilter,
        int limit,
        const std::optional<std::string>& cursorToken
    );

    domain::PaymentListDto listPaymentsOffset(
        db::PooledConn& conn,
        const std::string& merchantId,
        const std::optional<std::string>& statusFilter,
        int limit,
        int offset
    );

    std::vector<domain::PaymentEventDto> getPaymentEvents(
        db::PooledConn& conn,
        const std::string& paymentId
    );

private:
    idempotency::IdempotencyRepository idem_repo_;
};

} // namespace paystream::payment
