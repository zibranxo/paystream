#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

namespace paystream::settlement {

struct SettlementDto {
    std::string id;
    std::string merchant_id;
    std::string settlement_date;
    std::string currency;
    int64_t gross_capture_minor = 0;
    int64_t refund_minor = 0;
    int64_t fee_minor = 0;
    int64_t net_payout_minor = 0;
    std::string status;
    std::string created_at;
    std::optional<std::string> paid_at;

    nlohmann::json toJson() const {
        return nlohmann::json{
            {"id", id},
            {"merchant_id", merchant_id},
            {"settlement_date", settlement_date},
            {"currency", currency},
            {"gross_capture_minor", gross_capture_minor},
            {"refund_minor", refund_minor},
            {"fee_minor", fee_minor},
            {"net_payout_minor", net_payout_minor},
            {"status", status},
            {"created_at", created_at},
            {"paid_at", paid_at.has_value() ? nlohmann::json(*paid_at) : nlohmann::json(nullptr)}
        };
    }
};

} // namespace paystream::settlement
