#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace paystream::reconciliation {

struct AcquirerCsvRow {
    std::string acquirer_ref;
    std::string type; // CAPTURE, REFUND, STALE_PENDING
    int64_t amount_minor = 0;
    std::string currency;
    int64_t fee_minor = 0;
    std::string settled_at;
    std::string settled_date; // YYYY-MM-DD
};

class CsvParser {
public:
    static std::vector<AcquirerCsvRow> parseSettlementCsv(const std::string& csvText);
};

} // namespace paystream::reconciliation
