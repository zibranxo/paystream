#include "payment/PaymentService.hpp"
#include "common/UuidV7.hpp"
#include "db/DbTransaction.hpp"
#include "domain/Errors.hpp"
#include "domain/MoneyMath.hpp"
#include "domain/PaymentStateMachine.hpp"

namespace paystream::payment {

PaymentService::PaymentService(
    db::PgPool& pool,
    acquirer::AcquirerClient& acquirer,
    ledger::LedgerService& ledgerService,
    ledger::LedgerRepository& ledgerRepo,
    PaymentRepository& paymentRepo,
    const common::Config& cfg,
    common::MetricsRegistry* metrics,
    common::Logger* logger
)
    : pool_(pool),
      acquirer_(acquirer),
      ledger_service_(ledgerService),
      ledger_repo_(ledgerRepo),
      payment_repo_(paymentRepo),
      cfg_(cfg),
      metrics_(metrics),
      logger_(logger) {}

std::optional<domain::ApiKeyLookupDto> PaymentService::lookupAuthKey(const std::string& prefix) {
    auto conn = pool_.acquire();
    return payment_repo_.lookupApiKeyByPrefix(conn, prefix);
}

ServiceResponse PaymentService::createPayment(
    const std::string& merchantId,
    const std::string& idempotencyKey,
    const std::string& requestHash,
    const std::string& requestId,
    const std::string& traceparent,
    const domain::CreatePaymentRequest& req
) {
    domain::MoneyMath::validatePositiveMinor(req.amount_minor, "amount_minor");
    domain::MoneyMath::validateCurrency(req.currency);
    if (req.order_reference.empty() || req.order_reference.size() > 128) {
        throw domain::ApiError::validationFailed("order_reference must be 1..128 characters");
    }
    if (req.payment_token.empty() || req.payment_token.size() > 128) {
        throw domain::ApiError::validationFailed("payment_token must be 1..128 characters");
    }

    std::string paymentId = common::UuidV7::next();
    std::string acquirerRef = "acq_" + common::UuidV7::next();
    int32_t feeBps = 200;

    // Tx 1: Reserve idempotency key + insert PENDING_ACQUIRER payment + audit event
    {
        auto conn = pool_.acquire();
        db::DbTransaction tx(conn);
        auto idem = payment_repo_.acquireOrCheckIdempotency(tx, merchantId, idempotencyKey, requestHash);
        if (idem.is_replay) {
            tx.commit();
            return ServiceResponse{idem.replay_status, idem.replay_body, true, std::nullopt};
        }

        feeBps = payment_repo_.getMerchantFeeBps(tx, merchantId);

        if (idem.reclaimed_payment_id.has_value()) {
            auto existingPay = payment_repo_.findPaymentByIdTx(tx, *idem.reclaimed_payment_id, merchantId);
            if (existingPay) {
                if (existingPay->status == "AUTHORIZED" || existingPay->status == "CAPTURED") {
                    nlohmann::json body = existingPay->toJson();
                    payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 201, body);
                    tx.commit();
                    return ServiceResponse{201, body, true, std::nullopt};
                }
                if (existingPay->status == "FAILED") {
                    if (existingPay->failure_code.value_or("") == "acquirer_unavailable") {
                        payment_repo_.deleteIdempotencyKey(tx, merchantId, idempotencyKey);
                        tx.commit();
                        auto err = domain::ApiError::acquirerUnavailable(
                            existingPay->failure_message.value_or("Acquirer unavailable"),
                            acquirer_.openWaitSec()
                        );
                        return ServiceResponse{503, err.toEnvelope(requestId), false, err.retryAfterSec()};
                    }
                    auto err = domain::ApiError::cardDeclined(
                        existingPay->failure_message.value_or("Card declined by acquirer")
                    );
                    nlohmann::json errBody = err.toEnvelope(requestId);
                    payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 402, errBody);
                    tx.commit();
                    return ServiceResponse{402, errBody, true, std::nullopt};
                }
                // Still PENDING_ACQUIRER: reuse existing paymentId & acquirer_ref without inserting a duplicate row!
                paymentId = existingPay->id;
                acquirerRef = existingPay->acquirer_ref;
                tx.commit();
                return callAcquirerAndFinalizeCreate(
                    merchantId, paymentId, acquirerRef, feeBps, idempotencyKey, requestId, traceparent, req
                );
            }
        }

        auto inserted = payment_repo_.insertPendingPayment(tx, paymentId, merchantId, req, acquirerRef);
        payment_repo_.insertPaymentEvent(
            tx,
            inserted.id,
            std::nullopt,
            "PENDING_ACQUIRER",
            "MERCHANT_API",
            "Payment initiated",
            requestId
        );
        payment_repo_.linkIdempotencyPayment(tx, merchantId, idempotencyKey, inserted.id);
        tx.commit();
    }

    return callAcquirerAndFinalizeCreate(
        merchantId, paymentId, acquirerRef, feeBps, idempotencyKey, requestId, traceparent, req
    );
}

ServiceResponse PaymentService::callAcquirerAndFinalizeCreate(
    const std::string& merchantId,
    const std::string& paymentId,
    const std::string& acquirerRef,
    int32_t feeBps,
    const std::string& idempotencyKey,
    const std::string& requestId,
    const std::string& traceparent,
    const domain::CreatePaymentRequest& req
) {
    // Outside Tx: Call Acquirer
    auto acqRes = acquirer_.authorize(
        acquirerRef,
        req.amount_minor,
        req.currency,
        req.payment_token,
        domain::toString(req.capture_method),
        feeBps,
        traceparent
    );

    // Tx 2: Persist outcome + ledger + outbox + finalize idempotency key
    auto conn = pool_.acquire();
    db::DbTransaction tx(conn);

    if (acqRes.outcome == acquirer::AcquirerOutcome::SUCCESS) {
        if (req.capture_method == domain::CaptureMethod::MANUAL) {
            domain::PaymentStateMachine::assertLegal(
                domain::PaymentStatus::PENDING_ACQUIRER,
                domain::PaymentStatus::AUTHORIZED
            );
            auto updated = payment_repo_.transitionPendingToAuthorized(tx, paymentId);
            if (!updated) {
                throw domain::ApiError::invalidStateTransition("Payment no longer in PENDING_ACQUIRER state");
            }
            payment_repo_.insertPaymentEvent(
                tx, paymentId, "PENDING_ACQUIRER", "AUTHORIZED", "MERCHANT_API", "Acquirer authorized", requestId
            );
            nlohmann::json body = updated->toJson();
            payment_repo_.insertOutboxEvent(tx, paymentId, merchantId, "payment.authorized", body);
            payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 201, body);
            tx.commit();
            if (metrics_) metrics_->incPaymentsTotal("AUTHORIZED", "MANUAL");
            return ServiceResponse{201, body, false, std::nullopt};
        } else {
            domain::PaymentStateMachine::assertLegal(
                domain::PaymentStatus::PENDING_ACQUIRER,
                domain::PaymentStatus::CAPTURED
            );
            auto updated = payment_repo_.transitionPendingToCaptured(tx, paymentId, req.amount_minor);
            if (!updated) {
                throw domain::ApiError::invalidStateTransition("Payment no longer in PENDING_ACQUIRER state");
            }
            payment_repo_.insertPaymentEvent(
                tx, paymentId, "PENDING_ACQUIRER", "AUTHORIZED", "MERCHANT_API", "Acquirer authorized", requestId
            );
            payment_repo_.insertPaymentEvent(
                tx, paymentId, "AUTHORIZED", "CAPTURED", "MERCHANT_API", "Automatic capture", requestId
            );
            ledger_service_.postTransaction(
                tx,
                ledger::LedgerService::buildCaptureTxn(paymentId, merchantId, req.currency, req.amount_minor, feeBps)
            );
            nlohmann::json body = updated->toJson();
            payment_repo_.insertOutboxEvent(tx, paymentId, merchantId, "payment.captured", body);
            payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 201, body);
            tx.commit();
            if (metrics_) metrics_->incPaymentsTotal("CAPTURED", "AUTOMATIC");
            return ServiceResponse{201, body, false, std::nullopt};
        }
    }

    if (acqRes.outcome == acquirer::AcquirerOutcome::DECLINED) {
        domain::PaymentStateMachine::assertLegal(
            domain::PaymentStatus::PENDING_ACQUIRER,
            domain::PaymentStatus::FAILED
        );
        auto updated = payment_repo_.transitionPendingToFailed(
            tx, paymentId, acqRes.error_code, acqRes.error_message
        );
        payment_repo_.insertPaymentEvent(
            tx, paymentId, "PENDING_ACQUIRER", "FAILED", "MERCHANT_API", acqRes.error_message, requestId
        );
        if (updated) {
            payment_repo_.insertOutboxEvent(tx, paymentId, merchantId, "payment.failed", updated->toJson());
        }
        auto err = domain::ApiError::cardDeclined(acqRes.error_message);
        nlohmann::json errBody = err.toEnvelope(requestId);
        payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 402, errBody);
        tx.commit();
        if (metrics_) metrics_->incPaymentsTotal("FAILED", domain::toString(req.capture_method));
        return ServiceResponse{402, errBody, false, std::nullopt};
    }

    if (acqRes.outcome == acquirer::AcquirerOutcome::READ_TIMEOUT) {
        auto updated = payment_repo_.schedulePendingInquiry(tx, paymentId);
        if (!updated) {
            auto current = payment_repo_.findPaymentByIdTx(tx, paymentId, merchantId);
            if (current) {
                if (current->status == "AUTHORIZED" || current->status == "CAPTURED") {
                    nlohmann::json body = current->toJson();
                    payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 201, body);
                    tx.commit();
                    return ServiceResponse{201, body, false, std::nullopt};
                }
                if (current->status == "FAILED") {
                    auto err = domain::ApiError::cardDeclined(
                        current->failure_message.value_or("Card declined by acquirer")
                    );
                    nlohmann::json errBody = err.toEnvelope(requestId);
                    payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 402, errBody);
                    tx.commit();
                    return ServiceResponse{402, errBody, false, std::nullopt};
                }
            }
            throw domain::ApiError::internalError("Failed to schedule pending acquirer inquiry");
        }
        nlohmann::json body = updated->toJson();
        payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 202, body);
        tx.commit();
        return ServiceResponse{202, body, false, std::nullopt};
    }

    // CIRCUIT_OPEN / BULKHEAD_FULL / HARD_ERROR -> FAILED + DELETE idempotency key + 503
    domain::PaymentStateMachine::assertLegal(
        domain::PaymentStatus::PENDING_ACQUIRER,
        domain::PaymentStatus::FAILED
    );
    auto updated = payment_repo_.transitionPendingToFailed(
        tx, paymentId, "acquirer_unavailable", acqRes.error_message
    );
    payment_repo_.insertPaymentEvent(
        tx, paymentId, "PENDING_ACQUIRER", "FAILED", "MERCHANT_API", acqRes.error_message, requestId
    );
    if (updated) {
        payment_repo_.insertOutboxEvent(tx, paymentId, merchantId, "payment.failed", updated->toJson());
    }
    payment_repo_.deleteIdempotencyKey(tx, merchantId, idempotencyKey);
    tx.commit();
    if (metrics_) metrics_->incPaymentsTotal("FAILED", domain::toString(req.capture_method));
    auto err = domain::ApiError::acquirerUnavailable(acqRes.error_message, acquirer_.openWaitSec());
    return ServiceResponse{503, err.toEnvelope(requestId), false, err.retryAfterSec()};
}

ServiceResponse PaymentService::capturePayment(
    const std::string& merchantId,
    const std::string& paymentId,
    const std::string& idempotencyKey,
    const std::string& requestHash,
    const std::string& requestId,
    const std::string& traceparent,
    const domain::CapturePaymentRequest& req
) {
    if (req.amount_minor.has_value()) {
        domain::MoneyMath::validatePositiveMinor(*req.amount_minor, "amount_minor");
    }

    domain::PaymentDto payment;
    int64_t captureAmount = 0;
    int32_t feeBps = 200;

    // Tx 1: Check idempotency + validate AUTHORIZED + determine captureAmount
    {
        auto conn = pool_.acquire();
        db::DbTransaction tx(conn);
        auto idem = payment_repo_.acquireOrCheckIdempotency(tx, merchantId, idempotencyKey, requestHash);
        if (idem.is_replay) {
            tx.commit();
            return ServiceResponse{idem.replay_status, idem.replay_body, true, std::nullopt};
        }

        auto found = payment_repo_.findPaymentByIdTx(tx, paymentId, merchantId);
        if (!found) {
            tx.rollback();
            throw domain::ApiError::resourceNotFound("Payment not found");
        }
        payment = *found;

        auto currentStatus = domain::parsePaymentStatus(payment.status);
        domain::PaymentStateMachine::assertLegal(currentStatus, domain::PaymentStatus::CAPTURED);

        captureAmount = req.amount_minor.value_or(payment.amount_minor);
        if (captureAmount > payment.amount_minor) {
            auto err = domain::ApiError::amountExceedsLimit("Capture amount exceeds authorized amount");
            nlohmann::json errBody = err.toEnvelope(requestId);
            payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 422, errBody);
            tx.commit();
            return ServiceResponse{422, errBody, false, std::nullopt};
        }

        feeBps = payment_repo_.getMerchantFeeBps(tx, merchantId);
        tx.commit();
    }

    // Outside Tx: Call Acquirer /sim/capture
    auto acqRes = acquirer_.capture(payment.acquirer_ref, captureAmount, feeBps, traceparent);

    // Tx 2: Conditional state transition + ledger + outbox + idempotency
    auto conn = pool_.acquire();
    db::DbTransaction tx(conn);

    if (acqRes.outcome == acquirer::AcquirerOutcome::NOT_FOUND) {
        payment_repo_.deleteIdempotencyKey(tx, merchantId, idempotencyKey);
        tx.commit();
        throw domain::ApiError::resourceNotFound(acqRes.error_message);
    }
    if (acqRes.outcome == acquirer::AcquirerOutcome::INVALID_STATE) {
        payment_repo_.deleteIdempotencyKey(tx, merchantId, idempotencyKey);
        tx.commit();
        throw domain::ApiError::invalidStateTransition(acqRes.error_message);
    }
    if (acqRes.outcome == acquirer::AcquirerOutcome::AMOUNT_LIMIT) {
        auto err = domain::ApiError::amountExceedsLimit(acqRes.error_message);
        nlohmann::json errBody = err.toEnvelope(requestId);
        payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 422, errBody);
        tx.commit();
        return ServiceResponse{422, errBody, false, std::nullopt};
    }
    if (acqRes.outcome != acquirer::AcquirerOutcome::SUCCESS) {
        payment_repo_.deleteIdempotencyKey(tx, merchantId, idempotencyKey);
        tx.commit();
        auto err = domain::ApiError::acquirerUnavailable(acqRes.error_message, acquirer_.openWaitSec());
        return ServiceResponse{503, err.toEnvelope(requestId), false, err.retryAfterSec()};
    }

    auto updated = payment_repo_.transitionAuthorizedToCaptured(tx, paymentId, merchantId, captureAmount);
    if (!updated) {
        auto current = payment_repo_.findPaymentByIdTx(tx, paymentId, merchantId);
        payment_repo_.deleteIdempotencyKey(tx, merchantId, idempotencyKey);
        tx.commit();
        if (!current) {
            throw domain::ApiError::resourceNotFound("Payment not found");
        }
        throw domain::ApiError::invalidStateTransition(
            "Payment cannot be captured from status " + current->status
        );
    }

    payment_repo_.insertPaymentEvent(
        tx, paymentId, "AUTHORIZED", "CAPTURED", "MERCHANT_API", "Payment captured", requestId
    );
    ledger_service_.postTransaction(
        tx,
        ledger::LedgerService::buildCaptureTxn(paymentId, merchantId, updated->currency, captureAmount, feeBps)
    );
    nlohmann::json body = updated->toJson();
    payment_repo_.insertOutboxEvent(tx, paymentId, merchantId, "payment.captured", body);
    payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 200, body);
    tx.commit();
    if (metrics_) metrics_->incPaymentsTotal("CAPTURED", updated->capture_method);
    return ServiceResponse{200, body, false, std::nullopt};
}

ServiceResponse PaymentService::voidPayment(
    const std::string& merchantId,
    const std::string& paymentId,
    const std::string& idempotencyKey,
    const std::string& requestHash,
    const std::string& requestId,
    const std::string& traceparent
) {
    domain::PaymentDto payment;

    // Tx 1: Check idempotency + validate AUTHORIZED
    {
        auto conn = pool_.acquire();
        db::DbTransaction tx(conn);
        auto idem = payment_repo_.acquireOrCheckIdempotency(tx, merchantId, idempotencyKey, requestHash);
        if (idem.is_replay) {
            tx.commit();
            return ServiceResponse{idem.replay_status, idem.replay_body, true, std::nullopt};
        }

        auto found = payment_repo_.findPaymentByIdTx(tx, paymentId, merchantId);
        if (!found) {
            tx.rollback();
            throw domain::ApiError::resourceNotFound("Payment not found");
        }
        payment = *found;

        auto currentStatus = domain::parsePaymentStatus(payment.status);
        domain::PaymentStateMachine::assertLegal(currentStatus, domain::PaymentStatus::VOIDED);
        tx.commit();
    }

    // Outside Tx: Call Acquirer /sim/void
    auto acqRes = acquirer_.voidAuth(payment.acquirer_ref, traceparent);

    // Tx 2
    auto conn = pool_.acquire();
    db::DbTransaction tx(conn);

    if (acqRes.outcome == acquirer::AcquirerOutcome::NOT_FOUND) {
        payment_repo_.deleteIdempotencyKey(tx, merchantId, idempotencyKey);
        tx.commit();
        throw domain::ApiError::resourceNotFound(acqRes.error_message);
    }
    if (acqRes.outcome == acquirer::AcquirerOutcome::INVALID_STATE) {
        payment_repo_.deleteIdempotencyKey(tx, merchantId, idempotencyKey);
        tx.commit();
        throw domain::ApiError::invalidStateTransition(acqRes.error_message);
    }
    if (acqRes.outcome != acquirer::AcquirerOutcome::SUCCESS) {
        payment_repo_.deleteIdempotencyKey(tx, merchantId, idempotencyKey);
        tx.commit();
        auto err = domain::ApiError::acquirerUnavailable(acqRes.error_message, acquirer_.openWaitSec());
        return ServiceResponse{503, err.toEnvelope(requestId), false, err.retryAfterSec()};
    }

    auto updated = payment_repo_.transitionAuthorizedToVoided(tx, paymentId, merchantId);
    if (!updated) {
        auto current = payment_repo_.findPaymentByIdTx(tx, paymentId, merchantId);
        payment_repo_.deleteIdempotencyKey(tx, merchantId, idempotencyKey);
        tx.commit();
        if (!current) {
            throw domain::ApiError::resourceNotFound("Payment not found");
        }
        throw domain::ApiError::invalidStateTransition(
            "Payment cannot be voided from status " + current->status
        );
    }

    payment_repo_.insertPaymentEvent(
        tx, paymentId, "AUTHORIZED", "VOIDED", "MERCHANT_API", "Payment voided", requestId
    );
    nlohmann::json body = updated->toJson();
    payment_repo_.insertOutboxEvent(tx, paymentId, merchantId, "payment.voided", body);
    payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 200, body);
    tx.commit();
    if (metrics_) metrics_->incPaymentsTotal("VOIDED", updated->capture_method);
    return ServiceResponse{200, body, false, std::nullopt};
}

ServiceResponse PaymentService::refundPayment(
    const std::string& merchantId,
    const std::string& paymentId,
    const std::string& idempotencyKey,
    const std::string& requestHash,
    const std::string& requestId,
    const std::string& traceparent,
    const domain::RefundPaymentRequest& req
) {
    domain::MoneyMath::validatePositiveMinor(req.amount_minor, "amount_minor");
    if (req.reason.has_value() && req.reason->size() > 256) {
        throw domain::ApiError::validationFailed("reason must be at most 256 characters");
    }

    domain::PaymentDto reservedPayment;
    std::string paymentToken;
    domain::RefundDto pendingRefund;
    std::string prevStatus;

    // Tx 1: Atomic ceiling reservation + insert PENDING refund
    {
        auto conn = pool_.acquire();
        db::DbTransaction tx(conn);
        auto idem = payment_repo_.acquireOrCheckIdempotency(tx, merchantId, idempotencyKey, requestHash);
        if (idem.is_replay) {
            tx.commit();
            return ServiceResponse{idem.replay_status, idem.replay_body, true, std::nullopt};
        }

        auto reserved = payment_repo_.reserveRefundCeiling(tx, paymentId, merchantId, req.amount_minor);
        if (!reserved) {
            auto current = payment_repo_.findPaymentByIdTx(tx, paymentId, merchantId);
            if (!current) {
                tx.rollback();
                throw domain::ApiError::resourceNotFound("Payment not found");
            }
            if (current->status == "REFUNDED" ||
                ((current->status == "CAPTURED" || current->status == "PARTIALLY_REFUNDED") &&
                 current->refunded_minor + req.amount_minor > current->captured_minor)) {
                auto err = domain::ApiError::amountExceedsLimit("Refund amount exceeds remaining refundable balance");
                nlohmann::json errBody = err.toEnvelope(requestId);
                payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 422, errBody);
                tx.commit();
                return ServiceResponse{422, errBody, false, std::nullopt};
            }
            tx.rollback();
            throw domain::ApiError::invalidStateTransition(
                "Payment cannot be refunded from status " + current->status
            );
        }

        reservedPayment = reserved->payment;
        paymentToken = reserved->payment_token;
        prevStatus = (reservedPayment.refunded_minor - req.amount_minor == 0)
                         ? "CAPTURED"
                         : "PARTIALLY_REFUNDED";

        std::string refundId = common::UuidV7::next();
        std::string refundAcqRef = "rf_" + common::UuidV7::next();
        pendingRefund = payment_repo_.insertRefundPending(
            tx,
            refundId,
            paymentId,
            merchantId,
            req.amount_minor,
            reservedPayment.currency,
            refundAcqRef,
            req.reason
        );
        tx.commit();
    }

    // Outside Tx: Call Acquirer /sim/refund
    auto acqRes = acquirer_.refund(
        reservedPayment.acquirer_ref,
        pendingRefund.acquirer_ref,
        req.amount_minor,
        reservedPayment.currency,
        paymentToken,
        traceparent
    );

    // Tx 2: Finalize refund + ledger + outbox, or release reservation on failure
    auto conn = pool_.acquire();
    db::DbTransaction tx(conn);

    if (acqRes.outcome == acquirer::AcquirerOutcome::SUCCESS) {
        auto succeededRefund = payment_repo_.updateRefundStatus(tx, pendingRefund.id, "SUCCEEDED");
        payment_repo_.insertPaymentEvent(
            tx,
            paymentId,
            prevStatus,
            reservedPayment.status,
            "MERCHANT_API",
            req.reason.value_or("Refund succeeded"),
            requestId
        );
        ledger_service_.postTransaction(
            tx,
            ledger::LedgerService::buildRefundTxn(
                paymentId,
                succeededRefund.id,
                merchantId,
                succeededRefund.currency,
                req.amount_minor
            )
        );
        nlohmann::json body = succeededRefund.toJson();
        payment_repo_.insertOutboxEvent(tx, paymentId, merchantId, "payment.refunded", body);
        payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 201, body);
        tx.commit();
        if (metrics_) metrics_->incPaymentsTotal(reservedPayment.status, reservedPayment.capture_method);
        return ServiceResponse{201, body, false, std::nullopt};
    }

    // Release reservation on any non-success outcome
    payment_repo_.releaseRefundReservation(tx, paymentId, req.amount_minor);
    payment_repo_.updateRefundStatus(tx, pendingRefund.id, "FAILED");

    if (acqRes.outcome == acquirer::AcquirerOutcome::DECLINED) {
        auto err = domain::ApiError::cardDeclined(acqRes.error_message);
        nlohmann::json errBody = err.toEnvelope(requestId);
        payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 402, errBody);
        tx.commit();
        return ServiceResponse{402, errBody, false, std::nullopt};
    }
    if (acqRes.outcome == acquirer::AcquirerOutcome::AMOUNT_LIMIT) {
        auto err = domain::ApiError::amountExceedsLimit(acqRes.error_message);
        nlohmann::json errBody = err.toEnvelope(requestId);
        payment_repo_.finalizeIdempotencyCompleted(tx, merchantId, idempotencyKey, 422, errBody);
        tx.commit();
        return ServiceResponse{422, errBody, false, std::nullopt};
    }

    payment_repo_.deleteIdempotencyKey(tx, merchantId, idempotencyKey);
    tx.commit();

    if (acqRes.outcome == acquirer::AcquirerOutcome::NOT_FOUND) {
        throw domain::ApiError::resourceNotFound(acqRes.error_message);
    }
    if (acqRes.outcome == acquirer::AcquirerOutcome::INVALID_STATE) {
        throw domain::ApiError::invalidStateTransition(acqRes.error_message);
    }
    auto err = domain::ApiError::acquirerUnavailable(acqRes.error_message, acquirer_.openWaitSec());
    return ServiceResponse{503, err.toEnvelope(requestId), false, err.retryAfterSec()};
}

domain::PaymentDto PaymentService::getPayment(const std::string& merchantId, const std::string& paymentId) {
    auto conn = pool_.acquire();
    auto found = payment_repo_.findPaymentById(conn, paymentId, merchantId);
    if (!found) {
        throw domain::ApiError::resourceNotFound("Payment not found");
    }
    return *found;
}

domain::PaymentListDto PaymentService::listPayments(
    const std::string& merchantId,
    const std::optional<std::string>& statusFilter,
    int limit,
    const std::optional<std::string>& cursorToken,
    const std::optional<int>& offsetParam
) {
    if (limit < 1 || limit > 100) {
        throw domain::ApiError::validationFailed("limit must be between 1 and 100");
    }
    if (statusFilter.has_value() && !statusFilter->empty()) {
        domain::parsePaymentStatus(*statusFilter);
    }
    auto conn = pool_.acquire();
    if (cfg_.bench_baseline_offset && offsetParam.has_value() && (!cursorToken.has_value() || cursorToken->empty())) {
        if (*offsetParam < 0) {
            throw domain::ApiError::validationFailed("offset must be non-negative");
        }
        return payment_repo_.listPaymentsOffset(conn, merchantId, statusFilter, limit, *offsetParam);
    }
    return payment_repo_.listPaymentsKeyset(conn, merchantId, statusFilter, limit, cursorToken);
}

std::vector<domain::PaymentEventDto> PaymentService::getPaymentEvents(
    const std::string& merchantId,
    const std::string& paymentId
) {
    auto conn = pool_.acquire();
    auto found = payment_repo_.findPaymentById(conn, paymentId, merchantId);
    if (!found) {
        throw domain::ApiError::resourceNotFound("Payment not found");
    }
    return payment_repo_.getPaymentEvents(conn, paymentId);
}

std::vector<ledger::LedgerTxnDto> PaymentService::getPaymentLedger(
    const std::string& merchantId,
    const std::string& paymentId
) {
    auto conn = pool_.acquire();
    auto found = payment_repo_.findPaymentById(conn, paymentId, merchantId);
    if (!found) {
        throw domain::ApiError::resourceNotFound("Payment not found");
    }
    return ledger_repo_.getByPaymentId(conn, paymentId);
}

} // namespace paystream::payment
