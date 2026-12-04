#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace paystream::ledger {

struct LedgerEntryRequest {
    std::string account_code;
    char direction = 'D'; // 'D' or 'C'
    int64_t amount_minor = 0;
    std::string currency;
};

struct LedgerTxnRequest {
    std::optional<std::string> payment_id;
    std::optional<std::string> settlement_id;
    std::string kind; // CAPTURE, REFUND, ACQUIRER_SETTLEMENT, MERCHANT_PAYOUT, RECON_ADJUSTMENT
    std::string idempotency_ref;
    std::optional<std::string> description;
    std::vector<LedgerEntryRequest> entries;
};

struct LedgerEntryDto {
    int64_t id = 0;
    std::string txn_id;
    std::string account_code;
    std::string account_type;
    std::string direction;
    int64_t amount_minor = 0;
    std::string currency;
    std::string created_at;

    nlohmann::json toJson() const {
        return nlohmann::json{
            {"id", id},
            {"txn_id", txn_id},
            {"account_code", account_code},
            {"account_type", account_type},
            {"direction", direction},
            {"amount_minor", amount_minor},
            {"currency", currency},
            {"created_at", created_at}
        };
    }
};

struct LedgerTxnDto {
    std::string id;
    std::optional<std::string> payment_id;
    std::optional<std::string> settlement_id;
    std::string kind;
    std::string idempotency_ref;
    std::optional<std::string> description;
    std::string created_at;
    std::vector<LedgerEntryDto> entries;

    nlohmann::json toJson() const {
        nlohmann::json entriesJson = nlohmann::json::array();
        for (const auto& e : entries) {
            entriesJson.push_back(e.toJson());
        }
        return nlohmann::json{
            {"id", id},
            {"payment_id", payment_id.has_value() ? nlohmann::json(*payment_id) : nlohmann::json(nullptr)},
            {"settlement_id", settlement_id.has_value() ? nlohmann::json(*settlement_id) : nlohmann::json(nullptr)},
            {"kind", kind},
            {"idempotency_ref", idempotency_ref},
            {"description", description.has_value() ? nlohmann::json(*description) : nlohmann::json(nullptr)},
            {"created_at", created_at},
            {"entries", entriesJson}
        };
    }
};

} // namespace paystream::ledger
