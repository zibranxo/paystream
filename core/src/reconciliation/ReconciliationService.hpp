#pragma once

#include "common/Config.hpp"
#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "db/PgPool.hpp"
#include "ledger/LedgerService.hpp"
#include "reconciliation/CsvParser.hpp"
#include "reconciliation/ReconDtos.hpp"

#include <string>
#include <vector>

namespace paystream::reconciliation {

class ReconciliationService {
public:
    ReconciliationService(
        db::PgPool& pool,
        ledger::LedgerService& ledgerService,
        const common::Config& cfg,
        common::MetricsRegistry* metrics = nullptr,
        common::Logger* logger = nullptr
    );

    ReconRunDto runForDate(const std::string& settlementDate);
    std::vector<ReconRunDto> listRuns();
    std::vector<ReconBreakDto> listBreaksForRun(const std::string& runId);
    ReconBreakDto resolveBreak(const std::string& breakId, const ResolveBreakRequest& req);

    static std::string shiftIsoDate(const std::string& dateStr, int deltaDays);

private:
    std::vector<AcquirerCsvRow> fetchCsvForDate(const std::string& dateStr, bool required) const;

    db::PgPool& pool_;
    ledger::LedgerService& ledger_service_;
    std::string acquirer_base_url_;
    int connect_timeout_ms_;
    int read_timeout_ms_;
    common::MetricsRegistry* metrics_;
    common::Logger* logger_;
};

} // namespace paystream::reconciliation
