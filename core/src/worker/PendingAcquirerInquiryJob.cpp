#include "worker/PendingAcquirerInquiryJob.hpp"
#include "db/DbTransaction.hpp"
#include "domain/PaymentStateMachine.hpp"
#include "domain/PaymentStatus.hpp"
#include "outbox/OutboxRepository.hpp"

#include <array>
#include <string>
#include <vector>

namespace paystream::worker {

namespace {

struct ClaimedPendingPayment {
    std::string id;
    std::string merchant_id;
    int64_t amount_minor = 0;
    std::string currency;
    std::string capture_method;
    std::string acquirer_ref;
    int inquiry_attempts = 0;
};

constexpr std::array<int, 5> kInquiryBackoffSec = {5, 15, 45, 120, 300};

} // namespace

PendingAcquirerInquiryJob::PendingAcquirerInquiryJob(
    db::PgPool& pool,
    acquirer::AcquirerClient& acquirer,
    ledger::LedgerService& ledgerService,
    payment::PaymentRepository& paymentRepo,
    common::MetricsRegistry* metrics,
    common::Logger* logger
)
    : pool_(pool),
      acquirer_(acquirer),
      ledger_service_(ledgerService),
      payment_repo_(paymentRepo),
      metrics_(metrics),
      logger_(logger) {}

int PendingAcquirerInquiryJob::runOnce() {
    std::vector<ClaimedPendingPayment> claimed;

    // Tx 1: Claim batch with FOR UPDATE SKIP LOCKED and lease next_inquiry_at
    {
        auto conn = pool_.acquire();
        db::DbTransaction tx(conn);
        auto res = tx.exec(
            "SELECT id::text, merchant_id::text, amount_minor, currency, capture_method, "
            "       acquirer_ref, inquiry_attempts "
            "FROM payments "
            "WHERE status = 'PENDING_ACQUIRER' "
            "  AND ((next_inquiry_at IS NOT NULL AND next_inquiry_at <= now()) "
            "       OR (next_inquiry_at IS NULL AND created_at <= now() - interval '15 seconds')) "
            "ORDER BY next_inquiry_at ASC NULLS FIRST, id ASC "
            "LIMIT 50 "
            "FOR UPDATE SKIP LOCKED"
        );
        claimed.reserve(static_cast<size_t>(res.rows()));
        for (int r = 0; r < res.rows(); ++r) {
            ClaimedPendingPayment item;
            item.id = res.getString(r, 0);
            item.merchant_id = res.getString(r, 1);
            item.amount_minor = res.getInt64(r, 2);
            item.currency = res.getString(r, 3);
            item.capture_method = res.getString(r, 4);
            item.acquirer_ref = res.getString(r, 5);
            item.inquiry_attempts = res.getInt(r, 6);

            tx.execParams(
                "UPDATE payments SET next_inquiry_at = now() + interval '30 seconds' WHERE id = $1::uuid",
                {item.id}
            );
            claimed.push_back(std::move(item));
        }
        tx.commit();
    }

    int processed = 0;
    for (const auto& item : claimed) {
        // Outside Tx: inquire acquirer
        auto inqRes = acquirer_.inquireAuthorization(item.acquirer_ref);

        auto conn = pool_.acquire();
        db::DbTransaction tx(conn);

        if (inqRes.outcome == acquirer::AcquirerOutcome::SUCCESS &&
            (inqRes.status == "APPROVED" || inqRes.status == "CAPTURED")) {
            int32_t feeBps = payment_repo_.getMerchantFeeBps(tx, item.merchant_id);

            if (item.capture_method == "AUTOMATIC") {
                domain::PaymentStateMachine::assertLegal(
                    domain::PaymentStatus::PENDING_ACQUIRER,
                    domain::PaymentStatus::CAPTURED
                );
                auto updated = payment_repo_.transitionPendingToCaptured(tx, item.id, item.amount_minor);
                if (updated) {
                    tx.execParams("UPDATE payments SET next_inquiry_at = NULL WHERE id = $1::uuid", {item.id});
                    payment_repo_.insertPaymentEvent(
                        tx, item.id, "PENDING_ACQUIRER", "AUTHORIZED", "INQUIRY_WORKER",
                        "Inquiry confirmed acquirer authorization", std::nullopt
                    );
                    payment_repo_.insertPaymentEvent(
                        tx, item.id, "AUTHORIZED", "CAPTURED", "INQUIRY_WORKER",
                        "Automatic capture confirmed via inquiry", std::nullopt
                    );
                    ledger_service_.postTransaction(
                        tx,
                        ledger::LedgerService::buildCaptureTxn(
                            item.id, item.merchant_id, item.currency, item.amount_minor, feeBps
                        )
                    );
                    outbox::OutboxRepository::insertEvent(
                        tx, item.id, item.merchant_id, "payment.captured", updated->toJson()
                    );
                    if (metrics_) metrics_->incPaymentsTotal("CAPTURED", "AUTOMATIC");
                }
            } else {
                domain::PaymentStateMachine::assertLegal(
                    domain::PaymentStatus::PENDING_ACQUIRER,
                    domain::PaymentStatus::AUTHORIZED
                );
                auto updated = payment_repo_.transitionPendingToAuthorized(tx, item.id);
                if (updated) {
                    tx.execParams("UPDATE payments SET next_inquiry_at = NULL WHERE id = $1::uuid", {item.id});
                    payment_repo_.insertPaymentEvent(
                        tx, item.id, "PENDING_ACQUIRER", "AUTHORIZED", "INQUIRY_WORKER",
                        "Inquiry confirmed acquirer authorization", std::nullopt
                    );
                    outbox::OutboxRepository::insertEvent(
                        tx, item.id, item.merchant_id, "payment.authorized", updated->toJson()
                    );
                    if (metrics_) metrics_->incPaymentsTotal("AUTHORIZED", "MANUAL");
                }
            }
            tx.commit();
            ++processed;
            continue;
        }

        if (inqRes.outcome == acquirer::AcquirerOutcome::SUCCESS && inqRes.status == "DECLINED") {
            domain::PaymentStateMachine::assertLegal(
                domain::PaymentStatus::PENDING_ACQUIRER,
                domain::PaymentStatus::FAILED
            );
            std::string code = inqRes.decline_code.empty() ? "card_declined" : inqRes.decline_code;
            auto updated = payment_repo_.transitionPendingToFailed(
                tx, item.id, code, "Acquirer inquiry reported decline"
            );
            if (updated) {
                tx.execParams("UPDATE payments SET next_inquiry_at = NULL WHERE id = $1::uuid", {item.id});
                payment_repo_.insertPaymentEvent(
                    tx, item.id, "PENDING_ACQUIRER", "FAILED", "INQUIRY_WORKER",
                    "Acquirer inquiry reported decline", std::nullopt
                );
                outbox::OutboxRepository::insertEvent(
                    tx, item.id, item.merchant_id, "payment.failed", updated->toJson()
                );
                if (metrics_) metrics_->incPaymentsTotal("FAILED", item.capture_method);
            }
            tx.commit();
            ++processed;
            continue;
        }

        // NOT_FOUND or transient inquiry error -> backoff or exhaust
        int nextAttempts = item.inquiry_attempts + 1;
        if (nextAttempts >= 5) {
            domain::PaymentStateMachine::assertLegal(
                domain::PaymentStatus::PENDING_ACQUIRER,
                domain::PaymentStatus::FAILED
            );
            auto updated = payment_repo_.transitionPendingToFailed(
                tx, item.id, "acquirer_timeout_unresolved", "Acquirer inquiry attempts exhausted"
            );
            if (updated) {
                tx.execParams(
                    "UPDATE payments SET inquiry_attempts = $2::int, next_inquiry_at = NULL WHERE id = $1::uuid",
                    {item.id, std::to_string(nextAttempts)}
                );
                payment_repo_.insertPaymentEvent(
                    tx, item.id, "PENDING_ACQUIRER", "FAILED", "INQUIRY_WORKER",
                    "Acquirer inquiry attempts exhausted", std::nullopt
                );
                outbox::OutboxRepository::insertEvent(
                    tx, item.id, item.merchant_id, "payment.failed", updated->toJson()
                );
                if (metrics_) metrics_->incPaymentsTotal("FAILED", item.capture_method);
            }
        } else {
            int backoffSec = kInquiryBackoffSec[static_cast<size_t>(std::min(nextAttempts - 1, 4))];
            tx.execParams(
                "UPDATE payments "
                "   SET inquiry_attempts = $2::int, "
                "       next_inquiry_at = now() + ($3::int * interval '1 second'), "
                "       updated_at = now() "
                " WHERE id = $1::uuid AND status = 'PENDING_ACQUIRER'",
                {item.id, std::to_string(nextAttempts), std::to_string(backoffSec)}
            );
        }
        tx.commit();
        ++processed;
    }

    if (logger_ && processed > 0) {
        logger_->info("inquiry_job_processed", {{"count", processed}});
    }
    return processed;
}

} // namespace paystream::worker
