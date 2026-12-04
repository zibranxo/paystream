#include "ledger/LedgerService.hpp"
#include "common/UuidV7.hpp"
#include "domain/Errors.hpp"
#include "domain/MoneyMath.hpp"

#include <sstream>
#include <vector>

namespace paystream::ledger {

namespace {

bool isValidKind(const std::string& kind) {
    return kind == "CAPTURE" ||
           kind == "REFUND" ||
           kind == "ACQUIRER_SETTLEMENT" ||
           kind == "MERCHANT_PAYOUT" ||
           kind == "RECON_ADJUSTMENT";
}

struct ParsedAccountMeta {
    std::string account_type;
    std::optional<std::string> merchant_id;
    std::string currency;
};

ParsedAccountMeta parseAccountCode(const std::string& code, const std::string& expectedCurrency) {
    std::vector<std::string> parts;
    std::stringstream ss(code);
    std::string item;
    while (std::getline(ss, item, ':')) {
        parts.push_back(item);
    }
    if (parts.size() == 3 &&
        (parts[0] == "ASSET" || parts[0] == "REVENUE" || parts[0] == "EXPENSE") &&
        parts[2] == expectedCurrency) {
        return ParsedAccountMeta{parts[0], std::nullopt, parts[2]};
    }
    if (parts.size() == 4 &&
        parts[0] == "LIABILITY" &&
        parts[1] == "MERCHANT_PAYABLE" &&
        common::UuidV7::isValidUuid(parts[2]) &&
        parts[3] == expectedCurrency) {
        return ParsedAccountMeta{"LIABILITY", parts[2], parts[3]};
    }
    throw domain::ApiError::validationFailed("Invalid ledger account code: " + code);
}

} // namespace

std::string LedgerService::acquirerReceivableAccount(const std::string& currency) {
    return "ASSET:ACQUIRER_RECEIVABLE:" + currency;
}

std::string LedgerService::platformBankCashAccount(const std::string& currency) {
    return "ASSET:PLATFORM_BANK_CASH:" + currency;
}

std::string LedgerService::platformFeesAccount(const std::string& currency) {
    return "REVENUE:PLATFORM_FEES:" + currency;
}

std::string LedgerService::reconVarianceAccount(const std::string& currency) {
    return "EXPENSE:RECON_VARIANCE:" + currency;
}

std::string LedgerService::merchantPayableAccount(const std::string& merchantId, const std::string& currency) {
    return "LIABILITY:MERCHANT_PAYABLE:" + merchantId + ":" + currency;
}

int64_t LedgerService::resolveOrProvisionAccount(
    db::DbTransaction& tx,
    const std::string& code,
    const std::string& currency
) {
    auto meta = parseAccountCode(code, currency);
    tx.execParams(
        "INSERT INTO ledger_accounts (code, account_type, merchant_id, currency) "
        "VALUES ($1, $2, $3::uuid, $4) "
        "ON CONFLICT (code) DO NOTHING",
        {code, meta.account_type, meta.merchant_id, meta.currency}
    );

    auto res = tx.execParams(
        "SELECT id FROM ledger_accounts WHERE code = $1",
        {code}
    );
    if (res.rows() == 0) {
        throw domain::ApiError::internalError("Failed to resolve ledger account: " + code);
    }
    return res.getInt64(0, 0);
}

std::string LedgerService::postTransaction(db::DbTransaction& tx, const LedgerTxnRequest& req) {
    if (!tx.isActive()) {
        throw domain::ApiError::internalError("LedgerService::postTransaction requires an active DbTransaction");
    }
    if (!isValidKind(req.kind)) {
        throw domain::ApiError::validationFailed("Invalid ledger transaction kind: " + req.kind);
    }
    if (req.idempotency_ref.empty()) {
        throw domain::ApiError::validationFailed("Ledger idempotency_ref is required");
    }
    if (req.entries.size() < 2) {
        throw domain::ApiError::validationFailed("Ledger transaction must contain at least 2 entries");
    }

    const std::string& currency = req.entries[0].currency;
    domain::MoneyMath::validateCurrency(currency);

    __extension__ using Int128 = __int128;
    Int128 debitSum = 0;
    Int128 creditSum = 0;

    for (const auto& e : req.entries) {
        if (e.currency != currency) {
            throw domain::ApiError::validationFailed("Ledger transaction cannot mix currencies");
        }
        domain::MoneyMath::validatePositiveMinor(e.amount_minor, "ledger entry amount_minor");
        if (e.direction == 'D') {
            debitSum += static_cast<Int128>(e.amount_minor);
        } else if (e.direction == 'C') {
            creditSum += static_cast<Int128>(e.amount_minor);
        } else {
            throw domain::ApiError::validationFailed("Invalid ledger entry direction");
        }
    }

    if (debitSum != creditSum || debitSum <= 0) {
        throw domain::ApiError::internalError("Unbalanced ledger transaction rejected prior to SQL commit");
    }

    std::string newTxnId = common::UuidV7::next();
    auto insTxn = tx.execParams(
        "INSERT INTO ledger_txns (id, payment_id, settlement_id, kind, idempotency_ref, description) "
        "VALUES ($1::uuid, $2::uuid, $3::uuid, $4, $5, $6) "
        "ON CONFLICT (idempotency_ref) DO NOTHING "
        "RETURNING id::text",
        {
            newTxnId,
            req.payment_id,
            req.settlement_id,
            req.kind,
            req.idempotency_ref,
            req.description
        }
    );

    if (insTxn.rows() == 0) {
        auto existing = tx.execParams(
            "SELECT id::text FROM ledger_txns WHERE idempotency_ref = $1",
            {req.idempotency_ref}
        );
        if (existing.rows() > 0) {
            return existing.getString(0, 0);
        }
        throw domain::ApiError::internalError("Failed to insert or lookup ledger_txns for " + req.idempotency_ref);
    }

    std::string txnId = insTxn.getString(0, 0);
    for (const auto& e : req.entries) {
        int64_t accountId = resolveOrProvisionAccount(tx, e.account_code, e.currency);
        std::string dirStr(1, e.direction);
        tx.execParams(
            "INSERT INTO ledger_entries (txn_id, account_id, direction, amount_minor, currency) "
            "VALUES ($1::uuid, $2::bigint, $3, $4::bigint, $5)",
            {
                txnId,
                std::to_string(accountId),
                dirStr,
                std::to_string(e.amount_minor),
                e.currency
            }
        );
    }

    return txnId;
}

LedgerTxnRequest LedgerService::buildCaptureTxn(
    const std::string& paymentId,
    const std::string& merchantId,
    const std::string& currency,
    int64_t capturedMinor,
    int32_t feeBps
) {
    domain::MoneyMath::validatePositiveMinor(capturedMinor, "captured_minor");
    domain::MoneyMath::validateCurrency(currency);

    int64_t feeMinor = domain::MoneyMath::calculateFee(capturedMinor, feeBps);
    int64_t merchantNetMinor = capturedMinor - feeMinor;

    LedgerTxnRequest req;
    req.payment_id = paymentId;
    req.kind = "CAPTURE";
    req.idempotency_ref = "capture:" + paymentId;
    req.description = "Payment capture and platform fee";

    req.entries.push_back(LedgerEntryRequest{
        acquirerReceivableAccount(currency),
        'D',
        capturedMinor,
        currency
    });
    if (merchantNetMinor > 0) {
        req.entries.push_back(LedgerEntryRequest{
            merchantPayableAccount(merchantId, currency),
            'C',
            merchantNetMinor,
            currency
        });
    }
    if (feeMinor > 0) {
        req.entries.push_back(LedgerEntryRequest{
            platformFeesAccount(currency),
            'C',
            feeMinor,
            currency
        });
    }
    return req;
}

LedgerTxnRequest LedgerService::buildRefundTxn(
    const std::string& paymentId,
    const std::string& refundId,
    const std::string& merchantId,
    const std::string& currency,
    int64_t refundAmountMinor
) {
    domain::MoneyMath::validatePositiveMinor(refundAmountMinor, "refund_amount_minor");
    domain::MoneyMath::validateCurrency(currency);

    LedgerTxnRequest req;
    req.payment_id = paymentId;
    req.kind = "REFUND";
    req.idempotency_ref = "refund:" + refundId;
    req.description = "Customer refund (non-refundable platform fee policy)";

    req.entries.push_back(LedgerEntryRequest{
        merchantPayableAccount(merchantId, currency),
        'D',
        refundAmountMinor,
        currency
    });
    req.entries.push_back(LedgerEntryRequest{
        acquirerReceivableAccount(currency),
        'C',
        refundAmountMinor,
        currency
    });
    return req;
}

} // namespace paystream::ledger
