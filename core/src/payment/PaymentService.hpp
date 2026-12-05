#pragma once

#include "acquirer/AcquirerClient.hpp"
#include "common/Config.hpp"
#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "db/PgPool.hpp"
#include "domain/PaymentDtos.hpp"
#include "ledger/LedgerDtos.hpp"
#include "ledger/LedgerRepository.hpp"
#include "ledger/LedgerService.hpp"
#include "payment/PaymentRepository.hpp"

#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace paystream::payment {

struct ServiceResponse {
    int status = 200;
    nlohmann::json body;
    bool idempotent_replay = false;
    std::optional<int> retry_after_sec;
};

class PaymentService {
public:
    PaymentService(
        db::PgPool& pool,
        acquirer::AcquirerClient& acquirer,
        ledger::LedgerService& ledgerService,
        ledger::LedgerRepository& ledgerRepo,
        PaymentRepository& paymentRepo,
        const common::Config& cfg,
        common::MetricsRegistry* metrics = nullptr,
        common::Logger* logger = nullptr
    );

    std::optional<domain::ApiKeyLookupDto> lookupAuthKey(const std::string& prefix);

    ServiceResponse createPayment(
        const std::string& merchantId,
        const std::string& idempotencyKey,
        const std::string& requestHash,
        const std::string& requestId,
        const std::string& traceparent,
        const domain::CreatePaymentRequest& req
    );

    ServiceResponse capturePayment(
        const std::string& merchantId,
        const std::string& paymentId,
        const std::string& idempotencyKey,
        const std::string& requestHash,
        const std::string& requestId,
        const std::string& traceparent,
        const domain::CapturePaymentRequest& req
    );

    ServiceResponse voidPayment(
        const std::string& merchantId,
        const std::string& paymentId,
        const std::string& idempotencyKey,
        const std::string& requestHash,
        const std::string& requestId,
        const std::string& traceparent
    );

    ServiceResponse refundPayment(
        const std::string& merchantId,
        const std::string& paymentId,
        const std::string& idempotencyKey,
        const std::string& requestHash,
        const std::string& requestId,
        const std::string& traceparent,
        const domain::RefundPaymentRequest& req
    );

    domain::PaymentDto getPayment(const std::string& merchantId, const std::string& paymentId);

    domain::PaymentListDto listPayments(
        const std::string& merchantId,
        const std::optional<std::string>& statusFilter,
        int limit,
        const std::optional<std::string>& cursorToken,
        const std::optional<int>& offsetParam
    );

    std::vector<domain::PaymentEventDto> getPaymentEvents(
        const std::string& merchantId,
        const std::string& paymentId
    );

    std::vector<ledger::LedgerTxnDto> getPaymentLedger(
        const std::string& merchantId,
        const std::string& paymentId
    );

private:
    ServiceResponse callAcquirerAndFinalizeCreate(
        const std::string& merchantId,
        const std::string& paymentId,
        const std::string& acquirerRef,
        int32_t feeBps,
        const std::string& idempotencyKey,
        const std::string& requestId,
        const std::string& traceparent,
        const domain::CreatePaymentRequest& req
    );

    db::PgPool& pool_;
    acquirer::AcquirerClient& acquirer_;
    ledger::LedgerService& ledger_service_;
    ledger::LedgerRepository& ledger_repo_;
    PaymentRepository& payment_repo_;
    const common::Config& cfg_;
    common::MetricsRegistry* metrics_;
    common::Logger* logger_;
};

} // namespace paystream::payment
