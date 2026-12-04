#include "settlement/SettlementService.hpp"
#include "common/UuidV7.hpp"
#include "db/DbTransaction.hpp"
#include "domain/Errors.hpp"

#include <cctype>
#include <ctime>
#include <utility>

namespace paystream::settlement {

namespace {

const char* kSettlementColumns =
    "id::text, merchant_id::text, settlement_date::text, currency, "
    "gross_capture_minor, refund_minor, fee_minor, net_payout_minor, status, "
    "to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"'), "
    "to_char(paid_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')";

SettlementDto mapSettlementRow(const db::PgResult& res, int row) {
    SettlementDto dto;
    dto.id = res.getString(row, 0);
    dto.merchant_id = res.getString(row, 1);
    dto.settlement_date = res.getString(row, 2);
    dto.currency = res.getString(row, 3);
    dto.gross_capture_minor = res.getInt64(row, 4);
    dto.refund_minor = res.getInt64(row, 5);
    dto.fee_minor = res.getInt64(row, 6);
    dto.net_payout_minor = res.getInt64(row, 7);
    dto.status = res.getString(row, 8);
    dto.created_at = res.getString(row, 9);
    dto.paid_at = res.getOptString(row, 10);
    return dto;
}

} // namespace

bool SettlementService::isValidIsoDate(const std::string& dateStr) {
    if (dateStr.size() != 10 || dateStr[4] != '-' || dateStr[7] != '-') return false;
    for (int i : {0, 1, 2, 3, 5, 6, 8, 9}) {
        if (!std::isdigit(static_cast<unsigned char>(dateStr[static_cast<size_t>(i)]))) return false;
    }
    int year = std::stoi(dateStr.substr(0, 4));
    int month = std::stoi(dateStr.substr(5, 2));
    int day = std::stoi(dateStr.substr(8, 2));
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > 31) return false;

    static const int kDaysInMonth[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
    int maxDay = kDaysInMonth[month - 1] + ((month == 2 && leap) ? 1 : 0);
    return day <= maxDay;
}

SettlementService::SettlementService(db::PgPool& pool, ledger::LedgerService& ledgerService)
    : pool_(pool), ledger_service_(ledgerService) {}

std::vector<SettlementDto> SettlementService::runForDate(
    const std::string& settlementDate,
    const std::optional<std::string>& merchantIdFilter
) {
    if (!isValidIsoDate(settlementDate)) {
        throw domain::ApiError::validationFailed("settlement_date must be YYYY-MM-DD");
    }

    std::vector<std::pair<std::string, std::string>> pairs;
    {
        auto conn = pool_.acquire();
        auto pairRes = conn.execParams(
            "SELECT DISTINCT la.merchant_id::text, la.currency "
            "FROM ledger_txns lt "
            "JOIN ledger_entries le ON le.txn_id = lt.id "
            "JOIN ledger_accounts la ON la.id = le.account_id "
            "WHERE lt.kind IN ('CAPTURE', 'REFUND') "
            "  AND lt.created_at < (($1::date + interval '1 day') AT TIME ZONE 'UTC') "
            "  AND la.merchant_id IS NOT NULL "
            "  AND ($2::uuid IS NULL OR la.merchant_id = $2::uuid) "
            "  AND NOT EXISTS (SELECT 1 FROM settlement_items si WHERE si.ledger_txn_id = lt.id) "
            "ORDER BY la.merchant_id::text, la.currency",
            {settlementDate, merchantIdFilter}
        );
        for (int r = 0; r < pairRes.rows(); ++r) {
            pairs.emplace_back(pairRes.getString(r, 0), pairRes.getString(r, 1));
        }
    }

    for (const auto& [merchantId, currency] : pairs) {
        auto conn = pool_.acquire();
        db::DbTransaction tx(conn);

        std::string payableCode = ledger::LedgerService::merchantPayableAccount(merchantId, currency);
        std::string feesCode = ledger::LedgerService::platformFeesAccount(currency);

        auto txnRes = tx.execParams(
            "SELECT lt.id::text, lt.payment_id::text, lt.kind, "
            "       COALESCE(SUM(CASE WHEN la.code = $3 AND le.direction = 'C' THEN le.amount_minor "
            "                         WHEN la.code = $3 AND le.direction = 'D' THEN -le.amount_minor "
            "                         ELSE 0 END), 0)::bigint AS payable_net, "
            "       COALESCE(SUM(CASE WHEN lt.kind = 'CAPTURE' AND la.code = $4 AND le.direction = 'C' "
            "                         THEN le.amount_minor ELSE 0 END), 0)::bigint AS fee_amt, "
            "       COALESCE(SUM(CASE WHEN lt.kind = 'REFUND' AND la.code = $3 AND le.direction = 'D' "
            "                         THEN le.amount_minor ELSE 0 END), 0)::bigint AS refund_amt "
            "FROM ledger_txns lt "
            "JOIN ledger_entries le ON le.txn_id = lt.id "
            "JOIN ledger_accounts la ON la.id = le.account_id "
            "WHERE lt.kind IN ('CAPTURE', 'REFUND') "
            "  AND lt.created_at < (($1::date + interval '1 day') AT TIME ZONE 'UTC') "
            "  AND EXISTS ("
            "      SELECT 1 FROM ledger_entries le2 "
            "      JOIN ledger_accounts la2 ON la2.id = le2.account_id "
            "      WHERE le2.txn_id = lt.id AND la2.merchant_id = $2::uuid AND la2.currency = $5"
            "  ) "
            "  AND NOT EXISTS (SELECT 1 FROM settlement_items si WHERE si.ledger_txn_id = lt.id) "
            "GROUP BY lt.id, lt.payment_id, lt.kind "
            "ORDER BY lt.id ASC",
            {settlementDate, merchantId, payableCode, feesCode, currency}
        );

        if (txnRes.rows() == 0) {
            tx.commit();
            continue;
        }

        struct ItemRow {
            std::string txn_id;
            std::optional<std::string> payment_id;
            int64_t net_impact = 0;
        };
        std::vector<ItemRow> items;
        items.reserve(static_cast<size_t>(txnRes.rows()));

        int64_t grossCaptureMinor = 0;
        int64_t refundMinor = 0;
        int64_t feeMinor = 0;
        int64_t netPayoutMinor = 0;

        for (int r = 0; r < txnRes.rows(); ++r) {
            std::string kind = txnRes.getString(r, 2);
            int64_t payableNet = txnRes.getInt64(r, 3);
            int64_t feeAmt = txnRes.getInt64(r, 4);
            int64_t refundAmt = txnRes.getInt64(r, 5);

            netPayoutMinor += payableNet;
            feeMinor += feeAmt;
            refundMinor += refundAmt;
            if (kind == "CAPTURE") {
                grossCaptureMinor += (payableNet + feeAmt);
            }

            items.push_back(ItemRow{
                txnRes.getString(r, 0),
                txnRes.getOptString(r, 1),
                payableNet
            });
        }

        if (netPayoutMinor <= 0) {
            tx.commit();
            continue;
        }

        std::string settlementId = common::UuidV7::next();
        auto insRes = tx.execParams(
            "INSERT INTO settlements "
            "    (id, merchant_id, settlement_date, currency, gross_capture_minor, refund_minor, fee_minor, net_payout_minor, status) "
            "VALUES ($1::uuid, $2::uuid, $3::date, $4, $5::bigint, $6::bigint, $7::bigint, $8::bigint, 'PROCESSING') "
            "ON CONFLICT (merchant_id, settlement_date, currency) DO NOTHING "
            "RETURNING id::text",
            {
                settlementId,
                merchantId,
                settlementDate,
                currency,
                std::to_string(grossCaptureMinor),
                std::to_string(refundMinor),
                std::to_string(feeMinor),
                std::to_string(netPayoutMinor)
            }
        );

        if (insRes.rows() == 0) {
            // Already settled for this (merchant_id, settlement_date, currency)
            tx.commit();
            continue;
        }

        for (const auto& item : items) {
            tx.execParams(
                "INSERT INTO settlement_items (settlement_id, ledger_txn_id, payment_id, net_impact_minor) "
                "VALUES ($1::uuid, $2::uuid, $3::uuid, $4::bigint)",
                {settlementId, item.txn_id, item.payment_id, std::to_string(item.net_impact)}
            );
        }

        int64_t acquirerClearingMinor = grossCaptureMinor - refundMinor;
        if (acquirerClearingMinor > 0) {
            ledger::LedgerTxnRequest acqTxn;
            acqTxn.settlement_id = settlementId;
            acqTxn.kind = "ACQUIRER_SETTLEMENT";
            acqTxn.idempotency_ref = "acq_settle:" + settlementDate + ":" + merchantId + ":" + currency;
            acqTxn.description = "Acquirer settlement clearing for " + settlementDate;
            acqTxn.entries.push_back(ledger::LedgerEntryRequest{
                ledger::LedgerService::platformBankCashAccount(currency),
                'D',
                acquirerClearingMinor,
                currency
            });
            acqTxn.entries.push_back(ledger::LedgerEntryRequest{
                ledger::LedgerService::acquirerReceivableAccount(currency),
                'C',
                acquirerClearingMinor,
                currency
            });
            ledger_service_.postTransaction(tx, acqTxn);
        }

        ledger::LedgerTxnRequest payoutTxn;
        payoutTxn.settlement_id = settlementId;
        payoutTxn.kind = "MERCHANT_PAYOUT";
        payoutTxn.idempotency_ref = "payout:" + settlementId;
        payoutTxn.description = "Merchant payout for " + settlementDate;
        payoutTxn.entries.push_back(ledger::LedgerEntryRequest{
            payableCode,
            'D',
            netPayoutMinor,
            currency
        });
        payoutTxn.entries.push_back(ledger::LedgerEntryRequest{
            ledger::LedgerService::platformBankCashAccount(currency),
            'C',
            netPayoutMinor,
            currency
        });
        ledger_service_.postTransaction(tx, payoutTxn);

        tx.execParams(
            "UPDATE settlements SET status = 'PAID', paid_at = now() WHERE id = $1::uuid",
            {settlementId}
        );

        tx.commit();
    }

    auto conn = pool_.acquire();
    std::string sql = std::string("SELECT ") + kSettlementColumns +
                      " FROM settlements WHERE settlement_date = $1::date "
                      "AND ($2::uuid IS NULL OR merchant_id = $2::uuid) "
                      "ORDER BY created_at ASC, id ASC";
    auto res = conn.execParams(sql.c_str(), {settlementDate, merchantIdFilter});
    std::vector<SettlementDto> out;
    out.reserve(static_cast<size_t>(res.rows()));
    for (int r = 0; r < res.rows(); ++r) {
        out.push_back(mapSettlementRow(res, r));
    }
    return out;
}

std::vector<SettlementDto> SettlementService::listByMerchant(const std::string& merchantId) {
    auto conn = pool_.acquire();
    std::string sql = std::string("SELECT ") + kSettlementColumns +
                      " FROM settlements WHERE merchant_id = $1::uuid "
                      "ORDER BY settlement_date DESC, created_at DESC";
    auto res = conn.execParams(sql.c_str(), {merchantId});
    std::vector<SettlementDto> out;
    out.reserve(static_cast<size_t>(res.rows()));
    for (int r = 0; r < res.rows(); ++r) {
        out.push_back(mapSettlementRow(res, r));
    }
    return out;
}

} // namespace paystream::settlement
