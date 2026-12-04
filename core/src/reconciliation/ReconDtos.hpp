#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

namespace paystream::reconciliation {

struct ReconRunDto {
    std::string id;
    std::string settlement_date;
    std::string status;
    int total_internal_rows = 0;
    int total_acquirer_rows = 0;
    int matched_count = 0;
    int break_count = 0;
    std::string started_at;
    std::optional<std::string> completed_at;

    nlohmann::json toJson() const {
        return nlohmann::json{
            {"id", id},
            {"settlement_date", settlement_date},
            {"status", status},
            {"total_internal_rows", total_internal_rows},
            {"total_acquirer_rows", total_acquirer_rows},
            {"matched_count", matched_count},
            {"break_count", break_count},
            {"started_at", started_at},
            {"completed_at", completed_at.has_value() ? nlohmann::json(*completed_at) : nlohmann::json(nullptr)}
        };
    }
};

struct ReconBreakDto {
    std::string id;
    std::string recon_run_id;
    std::string settlement_date;
    std::optional<std::string> acquirer_ref;
    std::optional<std::string> payment_id;
    std::string break_type;
    std::optional<int64_t> internal_amount_minor;
    std::optional<int64_t> acquirer_amount_minor;
    std::optional<int64_t> internal_fee_minor;
    std::optional<int64_t> acquirer_fee_minor;
    std::string status;
    std::optional<std::string> resolution_note;
    std::optional<std::string> adjustment_txn_id;
    std::string created_at;
    std::optional<std::string> resolved_at;

    nlohmann::json toJson() const {
        return nlohmann::json{
            {"id", id},
            {"recon_run_id", recon_run_id},
            {"settlement_date", settlement_date},
            {"acquirer_ref", acquirer_ref.has_value() ? nlohmann::json(*acquirer_ref) : nlohmann::json(nullptr)},
            {"payment_id", payment_id.has_value() ? nlohmann::json(*payment_id) : nlohmann::json(nullptr)},
            {"break_type", break_type},
            {"internal_amount_minor", internal_amount_minor.has_value() ? nlohmann::json(*internal_amount_minor) : nlohmann::json(nullptr)},
            {"acquirer_amount_minor", acquirer_amount_minor.has_value() ? nlohmann::json(*acquirer_amount_minor) : nlohmann::json(nullptr)},
            {"internal_fee_minor", internal_fee_minor.has_value() ? nlohmann::json(*internal_fee_minor) : nlohmann::json(nullptr)},
            {"acquirer_fee_minor", acquirer_fee_minor.has_value() ? nlohmann::json(*acquirer_fee_minor) : nlohmann::json(nullptr)},
            {"status", status},
            {"resolution_note", resolution_note.has_value() ? nlohmann::json(*resolution_note) : nlohmann::json(nullptr)},
            {"adjustment_txn_id", adjustment_txn_id.has_value() ? nlohmann::json(*adjustment_txn_id) : nlohmann::json(nullptr)},
            {"created_at", created_at},
            {"resolved_at", resolved_at.has_value() ? nlohmann::json(*resolved_at) : nlohmann::json(nullptr)}
        };
    }
};

struct ResolveBreakRequest {
    std::string status;
    std::optional<std::string> resolution_note;
    bool create_adjustment = false;
    std::optional<int64_t> adjustment_amount_minor;
    std::optional<std::string> currency;
};

} // namespace paystream::reconciliation
