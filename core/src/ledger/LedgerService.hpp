#pragma once

#include "db/DbTransaction.hpp"
#include "ledger/LedgerDtos.hpp"

#include <cstdint>
#include <string>

namespace paystream::ledger {

class LedgerService {
public:
    // Compile-time mandatory active DB transaction (Propagation.MANDATORY equivalent)
    std::string postTransaction(db::DbTransaction& tx, const LedgerTxnRequest& req);

    static LedgerTxnRequest buildCaptureTxn(
        const std::string& paymentId,
        const std::string& merchantId,
        const std::string& currency,
        int64_t capturedMinor,
        int32_t feeBps
    );

    static LedgerTxnRequest buildRefundTxn(
        const std::string& paymentId,
        const std::string& refundId,
        const std::string& merchantId,
        const std::string& currency,
        int64_t refundAmountMinor
    );

    static std::string acquirerReceivableAccount(const std::string& currency);
    static std::string platformBankCashAccount(const std::string& currency);
    static std::string platformFeesAccount(const std::string& currency);
    static std::string reconVarianceAccount(const std::string& currency);
    static std::string merchantPayableAccount(const std::string& merchantId, const std::string& currency);

private:
    int64_t resolveOrProvisionAccount(db::DbTransaction& tx, const std::string& code, const std::string& currency);
};

} // namespace paystream::ledger
