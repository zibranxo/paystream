#include "worker/AuthExpirationJob.hpp"
#include "db/DbTransaction.hpp"
#include "domain/PaymentDtos.hpp"
#include "domain/PaymentStateMachine.hpp"
#include "domain/PaymentStatus.hpp"
#include "outbox/OutboxRepository.hpp"

#include <string>
#include <vector>

namespace paystream::worker {

AuthExpirationJob::AuthExpirationJob(
    db::PgPool& pool,
    payment::PaymentRepository& paymentRepo,
    int expiryHours,
    common::MetricsRegistry* metrics,
    common::Logger* logger
)
    : pool_(pool),
      payment_repo_(paymentRepo),
      expiry_hours_(expiryHours > 0 ? expiryHours : 168),
      metrics_(metrics),
      logger_(logger) {}

int AuthExpirationJob::runOnce() {
    auto conn = pool_.acquire();
    db::DbTransaction tx(conn);

    domain::PaymentStateMachine::assertLegal(
        domain::PaymentStatus::AUTHORIZED,
        domain::PaymentStatus::EXPIRED
    );

    auto res = tx.execParams(
        "WITH due AS ("
        "    SELECT id FROM payments "
        "     WHERE status = 'AUTHORIZED' "
        "       AND created_at <= now() - ($1::int * interval '1 hour') "
        "     ORDER BY created_at ASC, id ASC "
        "     LIMIT 100 "
        "     FOR UPDATE SKIP LOCKED"
        ") "
        "UPDATE payments p "
        "   SET status = 'EXPIRED', version = p.version + 1, updated_at = now() "
        "  FROM due "
        " WHERE p.id = due.id AND p.status = 'AUTHORIZED' "
        "RETURNING p.id::text, p.merchant_id::text, p.order_reference, p.amount_minor, "
        "          p.captured_minor, p.refunded_minor, p.currency, p.capture_method, "
        "          p.status, p.acquirer_ref, p.failure_code, p.failure_message, "
        "          p.metadata::text, p.version, "
        "          to_char(p.created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"'), "
        "          to_char(p.updated_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')",
        {std::to_string(expiry_hours_)}
    );

    std::vector<std::string> captureMethods;
    captureMethods.reserve(static_cast<size_t>(res.rows()));

    for (int r = 0; r < res.rows(); ++r) {
        domain::PaymentDto dto;
        dto.id = res.getString(r, 0);
        dto.merchant_id = res.getString(r, 1);
        dto.order_reference = res.getString(r, 2);
        dto.amount_minor = res.getInt64(r, 3);
        dto.captured_minor = res.getInt64(r, 4);
        dto.refunded_minor = res.getInt64(r, 5);
        dto.currency = res.getString(r, 6);
        dto.capture_method = res.getString(r, 7);
        dto.status = res.getString(r, 8);
        dto.acquirer_ref = res.getString(r, 9);
        dto.failure_code = res.getOptString(r, 10);
        dto.failure_message = res.getOptString(r, 11);
        std::string metaStr = res.getString(r, 12);
        if (!metaStr.empty()) {
            try {
                dto.metadata = nlohmann::json::parse(metaStr);
            } catch (...) {
                dto.metadata = nlohmann::json::object();
            }
        }
        dto.version = res.getInt(r, 13);
        dto.created_at = res.getString(r, 14);
        dto.updated_at = res.getString(r, 15);

        payment_repo_.insertPaymentEvent(
            tx,
            dto.id,
            "AUTHORIZED",
            "EXPIRED",
            "SYSTEM",
            "Authorization hold window elapsed",
            std::nullopt
        );
        outbox::OutboxRepository::insertEvent(
            tx,
            dto.id,
            dto.merchant_id,
            "payment.expired",
            dto.toJson()
        );
        captureMethods.push_back(dto.capture_method);
    }

    tx.commit();

    if (metrics_) {
        for (const auto& cm : captureMethods) {
            metrics_->incPaymentsTotal("EXPIRED", cm);
        }
    }
    if (logger_ && !captureMethods.empty()) {
        logger_->info("auth_expiration_processed", {{"count", captureMethods.size()}});
    }
    return static_cast<int>(captureMethods.size());
}

} // namespace paystream::worker
