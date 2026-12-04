#pragma once

#include "acquirer/Bulkhead.hpp"
#include "acquirer/CircuitBreaker.hpp"
#include "common/Config.hpp"
#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace paystream::acquirer {

enum class AcquirerOutcome {
    SUCCESS,
    DECLINED,
    READ_TIMEOUT,
    INVALID_STATE,
    AMOUNT_LIMIT,
    NOT_FOUND,
    CIRCUIT_OPEN,
    BULKHEAD_FULL,
    HARD_ERROR
};

struct AcquirerAuthorizeResult {
    AcquirerOutcome outcome = AcquirerOutcome::HARD_ERROR;
    std::string status; // APPROVED, CAPTURED, DECLINED
    std::string error_code;
    std::string error_message;
    int64_t captured_minor = 0;
};

struct AcquirerCaptureResult {
    AcquirerOutcome outcome = AcquirerOutcome::HARD_ERROR;
    int64_t captured_minor = 0;
    std::string error_code;
    std::string error_message;
};

struct AcquirerVoidResult {
    AcquirerOutcome outcome = AcquirerOutcome::HARD_ERROR;
    std::string error_code;
    std::string error_message;
};

struct AcquirerRefundResult {
    AcquirerOutcome outcome = AcquirerOutcome::HARD_ERROR;
    std::string status; // SUCCEEDED, DECLINED
    std::string error_code;
    std::string error_message;
};

struct AcquirerInquiryResult {
    AcquirerOutcome outcome = AcquirerOutcome::HARD_ERROR;
    std::string status; // APPROVED, CAPTURED, DECLINED, VOIDED, NOT_FOUND
    int64_t captured_minor = 0;
    std::string decline_code;
};

// Note: Never accepts DbTransaction or PooledConn — zero DB locks held across HTTP calls.
class AcquirerClient {
public:
    AcquirerClient(
        const common::Config& cfg,
        common::MetricsRegistry* metrics = nullptr,
        common::Logger* logger = nullptr
    );

    AcquirerAuthorizeResult authorize(
        const std::string& acquirerRef,
        int64_t amountMinor,
        const std::string& currency,
        const std::string& paymentToken,
        const std::string& captureMethod,
        int32_t feeBps,
        const std::string& traceparent = ""
    );

    AcquirerCaptureResult capture(
        const std::string& acquirerRef,
        std::optional<int64_t> amountMinor,
        int32_t feeBps,
        const std::string& traceparent = ""
    );

    AcquirerVoidResult voidAuth(
        const std::string& acquirerRef,
        const std::string& traceparent = ""
    );

    AcquirerRefundResult refund(
        const std::string& acquirerRef,
        const std::string& refundRef,
        int64_t amountMinor,
        const std::string& currency,
        const std::string& paymentToken,
        const std::string& traceparent = ""
    );

    AcquirerInquiryResult inquireAuthorization(
        const std::string& acquirerRef,
        const std::string& traceparent = ""
    );

    CircuitState circuitState() const { return cb_.state(); }
    int openWaitSec() const noexcept { return cb_.openWaitSec(); }

private:
    struct HttpCallResult {
        bool transport_ok = false;
        bool read_timeout = false;
        bool connect_failure = false;
        int status = 0;
        std::string body;
        int64_t duration_ms = 0;
    };

    HttpCallResult postJsonWithRetries(
        const std::string& path,
        const std::string& jsonBody,
        const std::string& traceparent
    );

    HttpCallResult postJsonOnce(
        const std::string& path,
        const std::string& jsonBody,
        const std::string& traceparent
    ) const;

    HttpCallResult getOnce(
        const std::string& path,
        const std::string& traceparent
    ) const;

    std::string base_url_;
    bool is_https_ = false;
    std::string host_;
    int port_ = 80;
    std::string base_path_;

    int connect_timeout_ms_ = 500;
    int read_timeout_ms_ = 1500;
    Bulkhead bulkhead_;
    CircuitBreaker cb_;
    common::MetricsRegistry* metrics_;
    common::Logger* logger_;
};

} // namespace paystream::acquirer
