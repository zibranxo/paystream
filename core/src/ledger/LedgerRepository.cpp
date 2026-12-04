#include "ledger/LedgerRepository.hpp"

#include <unordered_map>

namespace paystream::ledger {

std::vector<LedgerTxnDto> LedgerRepository::getByPaymentId(db::PooledConn& conn, const std::string& paymentId) {
    auto txnRes = conn.execParams(
        "SELECT id::text, payment_id::text, settlement_id::text, kind, idempotency_ref, description, "
        "       to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"') "
        "FROM ledger_txns "
        "WHERE payment_id = $1::uuid "
        "ORDER BY created_at ASC, id ASC",
        {paymentId}
    );

    std::vector<LedgerTxnDto> txns;
    txns.reserve(static_cast<size_t>(txnRes.rows()));
    std::unordered_map<std::string, size_t> indexByTxnId;

    for (int r = 0; r < txnRes.rows(); ++r) {
        LedgerTxnDto dto;
        dto.id = txnRes.getString(r, 0);
        dto.payment_id = txnRes.getOptString(r, 1);
        dto.settlement_id = txnRes.getOptString(r, 2);
        dto.kind = txnRes.getString(r, 3);
        dto.idempotency_ref = txnRes.getString(r, 4);
        dto.description = txnRes.getOptString(r, 5);
        dto.created_at = txnRes.getString(r, 6);
        indexByTxnId[dto.id] = txns.size();
        txns.push_back(std::move(dto));
    }

    if (txns.empty()) {
        return txns;
    }

    auto entryRes = conn.execParams(
        "SELECT le.id, le.txn_id::text, la.code, la.account_type, le.direction, le.amount_minor, le.currency, "
        "       to_char(le.created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"') "
        "FROM ledger_entries le "
        "JOIN ledger_accounts la ON la.id = le.account_id "
        "JOIN ledger_txns lt ON lt.id = le.txn_id "
        "WHERE lt.payment_id = $1::uuid "
        "ORDER BY lt.created_at ASC, le.id ASC",
        {paymentId}
    );

    for (int r = 0; r < entryRes.rows(); ++r) {
        LedgerEntryDto e;
        e.id = entryRes.getInt64(r, 0);
        e.txn_id = entryRes.getString(r, 1);
        e.account_code = entryRes.getString(r, 2);
        e.account_type = entryRes.getString(r, 3);
        e.direction = entryRes.getString(r, 4);
        e.amount_minor = entryRes.getInt64(r, 5);
        e.currency = entryRes.getString(r, 6);
        e.created_at = entryRes.getString(r, 7);

        auto it = indexByTxnId.find(e.txn_id);
        if (it != indexByTxnId.end()) {
            txns[it->second].entries.push_back(std::move(e));
        }
    }

    return txns;
}

std::map<std::string, int64_t> LedgerRepository::getImbalanceByCurrency(db::PooledConn& conn) {
    auto res = conn.exec(
        "SELECT currency, "
        "       COALESCE(SUM(CASE WHEN direction = 'D' THEN amount_minor ELSE -amount_minor END), 0)::bigint "
        "FROM ledger_entries "
        "GROUP BY currency"
    );
    std::map<std::string, int64_t> out;
    for (int r = 0; r < res.rows(); ++r) {
        out[res.getString(r, 0)] = res.getInt64(r, 1);
    }
    return out;
}

} // namespace paystream::ledger
