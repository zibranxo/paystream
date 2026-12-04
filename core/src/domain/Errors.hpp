#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>

namespace paystream::domain {

class ApiError : public std::runtime_error {
public:
    ApiError(int httpStatus, std::string type, std::string code, std::string message, std::optional<int> retryAfterSec = std::nullopt)
        : std::runtime_error(message),
          http_status_(httpStatus),
          type_(std::move(type)),
          code_(std::move(code)),
          message_(std::move(message)),
          retry_after_sec_(retryAfterSec) {}

    int httpStatus() const noexcept { return http_status_; }
    const std::string& type() const noexcept { return type_; }
    const std::string& code() const noexcept { return code_; }
    const std::string& message() const noexcept { return message_; }
    const std::optional<int>& retryAfterSec() const noexcept { return retry_after_sec_; }

    nlohmann::json toEnvelope(const std::string& requestId) const {
        return nlohmann::json{
            {"error", {
                {"type", type_},
                {"code", code_},
                {"message", message_},
                {"request_id", requestId}
            }}
        };
    }

    static ApiError validationFailed(const std::string& msg) {
        return ApiError(400, "invalid_request", "validation_failed", msg);
    }
    static ApiError unauthenticated(const std::string& msg) {
        return ApiError(401, "authentication_error", "unauthenticated", msg);
    }
    static ApiError cardDeclined(const std::string& msg) {
        return ApiError(402, "card_error", "card_declined", msg);
    }
    static ApiError resourceNotFound(const std::string& msg) {
        return ApiError(404, "invalid_request", "resource_not_found", msg);
    }
    static ApiError idempotencyInProgress(const std::string& msg) {
        return ApiError(409, "invalid_request", "idempotency_in_progress", msg, 1);
    }
    static ApiError invalidStateTransition(const std::string& msg) {
        return ApiError(409, "invalid_request", "invalid_state_transition", msg);
    }
    static ApiError idempotencyKeyReuse(const std::string& msg) {
        return ApiError(422, "invalid_request", "idempotency_key_reuse", msg);
    }
    static ApiError amountExceedsLimit(const std::string& msg) {
        return ApiError(422, "invalid_request", "amount_exceeds_limit", msg);
    }
    static ApiError acquirerUnavailable(const std::string& msg, int retryAfterSec = 15) {
        return ApiError(503, "api_error", "acquirer_unavailable", msg, retryAfterSec);
    }
    static ApiError internalError(const std::string& msg) {
        return ApiError(500, "api_error", "internal_error", msg);
    }

private:
    int http_status_;
    std::string type_;
    std::string code_;
    std::string message_;
    std::optional<int> retry_after_sec_;
};

} // namespace paystream::domain
