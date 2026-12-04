#pragma once

#include "domain/PaymentStatus.hpp"

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace paystream::domain {

struct CreatePaymentRequest {
    std::string order_reference;
    int64_t amount_minor = 0;
    std::string currency;
    CaptureMethod capture_method = CaptureMethod::MANUAL;
    std::string payment_token;
    nlohmann::json metadata = nlohmann::json::object();
};

struct CapturePaymentRequest {
    std::optional<int64_t> amount_minor;
};

struct RefundPaymentRequest {
    int64_t amount_minor = 0;
    std::optional<std::string> reason;
};

struct PaymentDto {
    std::string id;
    std::string merchant_id;
    std::string order_reference;
    int64_t amount_minor = 0;
    int64_t captured_minor = 0;
    int64_t refunded_minor = 0;
    std::string currency;
    std::string capture_method;
    std::string status;
    std::string acquirer_ref;
    std::optional<std::string> failure_code;
    std::optional<std::string> failure_message;
    nlohmann::json metadata = nlohmann::json::object();
    int version = 0;
    std::string created_at;
    std::string updated_at;

    nlohmann::json toJson() const {
        return nlohmann::json{
            {"id", id},
            {"merchant_id", merchant_id},
            {"order_reference", order_reference},
            {"amount_minor", amount_minor},
            {"captured_minor", captured_minor},
            {"refunded_minor", refunded_minor},
            {"currency", currency},
            {"capture_method", capture_method},
            {"status", status},
            {"acquirer_ref", acquirer_ref},
            {"failure_code", failure_code.has_value() ? nlohmann::json(*failure_code) : nlohmann::json(nullptr)},
            {"failure_message", failure_message.has_value() ? nlohmann::json(*failure_message) : nlohmann::json(nullptr)},
            {"metadata", metadata.is_object() ? metadata : nlohmann::json::object()},
            {"version", version},
            {"created_at", created_at},
            {"updated_at", updated_at}
        };
    }
};

struct RefundDto {
    std::string id;
    std::string payment_id;
    std::string merchant_id;
    int64_t amount_minor = 0;
    std::string currency;
    std::string status;
    std::string acquirer_ref;
    std::optional<std::string> reason;
    std::string created_at;

    nlohmann::json toJson() const {
        return nlohmann::json{
            {"id", id},
            {"payment_id", payment_id},
            {"merchant_id", merchant_id},
            {"amount_minor", amount_minor},
            {"currency", currency},
            {"status", status},
            {"acquirer_ref", acquirer_ref},
            {"reason", reason.has_value() ? nlohmann::json(*reason) : nlohmann::json(nullptr)},
            {"created_at", created_at}
        };
    }
};

struct PaymentListDto {
    std::vector<PaymentDto> data;
    std::optional<std::string> next_cursor;
    bool has_more = false;

    nlohmann::json toJson() const {
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& item : data) {
            arr.push_back(item.toJson());
        }
        return nlohmann::json{
            {"data", arr},
            {"next_cursor", next_cursor.has_value() ? nlohmann::json(*next_cursor) : nlohmann::json(nullptr)},
            {"has_more", has_more}
        };
    }
};

struct PaymentEventDto {
    int64_t id = 0;
    std::string payment_id;
    std::optional<std::string> from_status;
    std::string to_status;
    std::string actor;
    std::optional<std::string> reason;
    std::optional<std::string> request_id;
    std::string created_at;

    nlohmann::json toJson() const {
        return nlohmann::json{
            {"id", id},
            {"payment_id", payment_id},
            {"from_status", from_status.has_value() ? nlohmann::json(*from_status) : nlohmann::json(nullptr)},
            {"to_status", to_status},
            {"actor", actor},
            {"reason", reason.has_value() ? nlohmann::json(*reason) : nlohmann::json(nullptr)},
            {"request_id", request_id.has_value() ? nlohmann::json(*request_id) : nlohmann::json(nullptr)},
            {"created_at", created_at}
        };
    }
};

struct ApiKeyLookupDto {
    std::string api_key_id;
    std::string merchant_id;
    std::string key_prefix;
    std::string key_hash;
    std::string mode;
    int rate_limit_rps = 50;
    int burst_capacity = 100;
    int fee_bps = 200;
    std::optional<std::string> revoked_at;

    nlohmann::json toJson() const {
        return nlohmann::json{
            {"api_key_id", api_key_id},
            {"merchant_id", merchant_id},
            {"key_prefix", key_prefix},
            {"key_hash", key_hash},
            {"mode", mode},
            {"rate_limit_rps", rate_limit_rps},
            {"burst_capacity", burst_capacity},
            {"fee_bps", fee_bps},
            {"revoked_at", revoked_at.has_value() ? nlohmann::json(*revoked_at) : nlohmann::json(nullptr)}
        };
    }
};

} // namespace paystream::domain
