#pragma once

#include "db/PgPool.hpp"
#include "ledger/LedgerService.hpp"
#include "settlement/SettlementDtos.hpp"

#include <optional>
#include <string>
#include <vector>

namespace paystream::settlement {

class SettlementService {
public:
    SettlementService(db::PgPool& pool, ledger::LedgerService& ledgerService);

    std::vector<SettlementDto> runForDate(
        const std::string& settlementDate,
        const std::optional<std::string>& merchantIdFilter = std::nullopt
    );

    std::vector<SettlementDto> listByMerchant(const std::string& merchantId);

    static bool isValidIsoDate(const std::string& dateStr);

private:
    db::PgPool& pool_;
    ledger::LedgerService& ledger_service_;
};

} // namespace paystream::settlement
