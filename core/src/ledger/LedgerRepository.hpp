#pragma once

#include "db/PgPool.hpp"
#include "ledger/LedgerDtos.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace paystream::ledger {

class LedgerRepository {
public:
    std::vector<LedgerTxnDto> getByPaymentId(db::PooledConn& conn, const std::string& paymentId);
    std::map<std::string, int64_t> getImbalanceByCurrency(db::PooledConn& conn);
};

} // namespace paystream::ledger
