#include "reconciliation/ReconciliationService.hpp"
#include "common/UuidV7.hpp"
#include "db/DbTransaction.hpp"
#include "domain/Errors.hpp"
#include "domain/MoneyMath.hpp"
#include "settlement/SettlementService.hpp"

#include <algorithm>
#include <ctime>
#include <httplib.h>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace paystream::reconciliation {

namespace {

void parseHttpBaseUrl(const std::string& url, bool& isHttps, std::string& host, int& port, std::string& basePath) {
    std::string rest = url;
    if (rest.rfind("https://", 0) == 0) {
        isHttps = true;
        rest = rest.substr(8);
        port = 443;
    } else if (rest.rfind("http://", 0) == 0) {
        isHttps = false;
        rest = rest.substr(7);
        port = 80;
    } else {
        throw std::invalid_argument("Unsupported ACQUIRER_BASE_URL scheme: " + url);
    }

    size_t slashPos = rest.find('/');
    std::string hostPort = (slashPos == std::string::npos) ? rest : rest.substr(0, slashPos);
    basePath = (slashPos == std::string::npos) ? "" : rest.substr(slashPos);
    while (!basePath.empty() && basePath.back() == '/') basePath.pop_back();

    size_t colonPos = hostPort.rfind(':');
    if (colonPos != std::string::npos && hostPort.find(']') == std::string::npos) {
        host = hostPort.substr(0, colonPos);
        port = std::stoi(hostPort.substr(colonPos + 1));
    } else {
        host = hostPort;
    }
}

const char* kRunColumns =
    "id::text, settlement_date::text, status, total_internal_rows, total_acquirer_rows, "
    "matched_count, break_count, "
    "to_char(started_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"'), "
    "to_char(completed_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')";

const char* kBreakColumns =
    "id::text, recon_run_id::text, settlement_date::text, acquirer_ref, payment_id::text, "
    "break_type, internal_amount_minor, acquirer_amount_minor, internal_fee_minor, acquirer_fee_minor, "
    "status, resolution_note, adjustment_txn_id::text, "
    "to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"'), "
    "to_char(resolved_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.US\"Z\"')";

ReconRunDto mapRunRow(const db::PgResult& res, int row) {
    ReconRunDto dto;
    dto.id = res.getString(row, 0);
    dto.settlement_date = res.getString(row, 1);
    dto.status = res.getString(row, 2);
    dto.total_internal_rows = res.getInt(row, 3);
    dto.total_acquirer_rows = res.getInt(row, 4);
    dto.matched_count = res.getInt(row, 5);
    dto.break_count = res.getInt(row, 6);
    dto.started_at = res.getString(row, 7);
    dto.completed_at = res.getOptString(row, 8);
    return dto;
}

ReconBreakDto mapBreakRow(const db::PgResult& res, int row) {
    ReconBreakDto dto;
    dto.id = res.getString(row, 0);
    dto.recon_run_id = res.getString(row, 1);
    dto.settlement_date = res.getString(row, 2);
    dto.acquirer_ref = res.getOptString(row, 3);
    dto.payment_id = res.getOptString(row, 4);
    dto.break_type = res.getString(row, 5);
    if (!res.isNull(row, 6)) dto.internal_amount_minor = res.getInt64(row, 6);
    if (!res.isNull(row, 7)) dto.acquirer_amount_minor = res.getInt64(row, 7);
    if (!res.isNull(row, 8)) dto.internal_fee_minor = res.getInt64(row, 8);
    if (!res.isNull(row, 9)) dto.acquirer_fee_minor = res.getInt64(row, 9);
    dto.status = res.getString(row, 10);
    dto.resolution_note = res.getOptString(row, 11);
    dto.adjustment_txn_id = res.getOptString(row, 12);
    dto.created_at = res.getString(row, 13);
    dto.resolved_at = res.getOptString(row, 14);
    return dto;
}

struct InternalReconRow {
    std::string payment_id;
    std::string acquirer_ref;
    std::string type; // CAPTURE or REFUND
    int64_t amount_minor = 0;
    std::string currency;
    int64_t fee_minor = 0;
    bool matched = false;
};

struct PendingBreakInsert {
    std::optional<std::string> acquirer_ref;
    std::optional<std::string> payment_id;
    std::string break_type;
    std::optional<int64_t> internal_amount_minor;
    std::optional<int64_t> acquirer_amount_minor;
    std::optional<int64_t> internal_fee_minor;
    std::optional<int64_t> acquirer_fee_minor;
};

void refreshOpenBreaksMetrics(db::DbTransaction& tx, common::MetricsRegistry* metrics) {
    if (!metrics) return;
    static const char* kAllBreakTypes[] = {
        "MISSING_AT_ACQUIRER",
        "MISSING_INTERNALLY",
        "AMOUNT_MISMATCH",
        "DUPLICATE",
        "TIMING_DIFFERENCE",
        "FEE_MISMATCH"
    };
    for (const char* bt : kAllBreakTypes) {
        metrics->setReconOpenBreaks(bt, 0);
    }
    auto metricRes = tx.exec(
        "SELECT break_type, COUNT(*)::bigint FROM recon_breaks WHERE status = 'OPEN' GROUP BY break_type"
    );
    for (int r = 0; r < metricRes.rows(); ++r) {
        metrics->setReconOpenBreaks(metricRes.getString(r, 0), metricRes.getInt64(r, 1));
    }
}

} // namespace

std::string ReconciliationService::shiftIsoDate(const std::string& dateStr, int deltaDays) {
    int year = std::stoi(dateStr.substr(0, 4));
    int month = std::stoi(dateStr.substr(5, 2));
    int day = std::stoi(dateStr.substr(8, 2));
    std::tm tmVal{};
    tmVal.tm_year = year - 1900;
    tmVal.tm_mon = month - 1;
    tmVal.tm_mday = day + deltaDays;
    tmVal.tm_hour = 12;
#if defined(_WIN32)
    std::time_t tt = _mkgmtime(&tmVal);
    std::tm outTm{};
    gmtime_s(&outTm, &tt);
#else
    std::time_t tt = timegm(&tmVal);
    std::tm outTm{};
    gmtime_r(&tt, &outTm);
#endif
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                  outTm.tm_year + 1900, outTm.tm_mon + 1, outTm.tm_mday);
    return std::string(buf);
}

ReconciliationService::ReconciliationService(
    db::PgPool& pool,
    ledger::LedgerService& ledgerService,
    const common::Config& cfg,
    common::MetricsRegistry* metrics,
    common::Logger* logger
)
    : pool_(pool),
      ledger_service_(ledgerService),
      acquirer_base_url_(cfg.acquirer_base_url),
      connect_timeout_ms_(cfg.acquirer_connect_timeout_ms),
      read_timeout_ms_(cfg.acquirer_read_timeout_ms),
      metrics_(metrics),
      logger_(logger) {}

std::vector<AcquirerCsvRow> ReconciliationService::fetchCsvForDate(const std::string& dateStr, bool required) const {
    bool isHttps = false;
    std::string host;
    int port = 80;
    std::string basePath;
    parseHttpBaseUrl(acquirer_base_url_, isHttps, host, port, basePath);

    std::unique_ptr<httplib::Client> cli;
    if (isHttps) {
        cli = std::make_unique<httplib::Client>("https://" + host + ":" + std::to_string(port));
    } else {
        cli = std::make_unique<httplib::Client>(host, port);
    }
    cli->set_connection_timeout(connect_timeout_ms_ / 1000, (connect_timeout_ms_ % 1000) * 1000);
    cli->set_read_timeout(read_timeout_ms_ / 1000, (read_timeout_ms_ % 1000) * 1000);
    cli->set_keep_alive(false);

    std::string path = basePath + "/sim/settlements/" + dateStr + ".csv";
    auto res = cli->Get(path);
    if (!res || res->status != 200) {
        if (required) {
            throw domain::ApiError::acquirerUnavailable("Failed to fetch acquirer settlement CSV for " + dateStr, 5);
        }
        return {};
    }
    return CsvParser::parseSettlementCsv(res->body);
}

ReconRunDto ReconciliationService::runForDate(const std::string& settlementDate) {
    if (!settlement::SettlementService::isValidIsoDate(settlementDate)) {
        throw domain::ApiError::validationFailed("settlement_date must be YYYY-MM-DD");
    }

    auto targetCsv = fetchCsvForDate(settlementDate, true);
    auto prevCsv = fetchCsvForDate(shiftIsoDate(settlementDate, -1), false);
    auto nextCsv = fetchCsvForDate(shiftIsoDate(settlementDate, 1), false);

    std::set<std::pair<std::string, std::string>> adjacentKeys;
    for (const auto& row : prevCsv) {
        if (row.type != "STALE_PENDING") {
            adjacentKeys.insert({row.acquirer_ref, row.type});
        }
    }
    for (const auto& row : nextCsv) {
        if (row.type != "STALE_PENDING") {
            adjacentKeys.insert({row.acquirer_ref, row.type});
        }
    }

    std::vector<InternalReconRow> internalRows;
    std::unordered_map<std::string, std::string> paymentIdByAcqRef;

    {
        auto conn = pool_.acquire();

        // Load CAPTURE transactions in UTC day window
        auto capRes = conn.execParams(
            "SELECT p.id::text, p.acquirer_ref, p.captured_minor, p.currency, "
            "       COALESCE(("
            "           SELECT SUM(le.amount_minor) "
            "           FROM ledger_entries le "
            "           JOIN ledger_accounts la ON la.id = le.account_id "
            "           WHERE le.txn_id = lt.id AND la.account_type = 'REVENUE' AND le.direction = 'C'"
            "       ), 0)::bigint AS fee_minor "
            "FROM payments p "
            "JOIN ledger_txns lt ON lt.idempotency_ref = 'capture:' || p.id::text "
            "WHERE lt.created_at >= ($1::date AT TIME ZONE 'UTC') "
            "  AND lt.created_at < (($1::date + interval '1 day') AT TIME ZONE 'UTC') "
            "ORDER BY lt.created_at ASC, p.id ASC",
            {settlementDate}
        );
        for (int r = 0; r < capRes.rows(); ++r) {
            InternalReconRow row;
            row.payment_id = capRes.getString(r, 0);
            row.acquirer_ref = capRes.getString(r, 1);
            row.type = "CAPTURE";
            row.amount_minor = capRes.getInt64(r, 2);
            row.currency = capRes.getString(r, 3);
            row.fee_minor = capRes.getInt64(r, 4);
            paymentIdByAcqRef[row.acquirer_ref] = row.payment_id;
            internalRows.push_back(std::move(row));
        }

        // Load REFUND transactions joining refunds r JOIN payments p on p.id = r.payment_id (match on p.acquirer_ref)
        auto refRes = conn.execParams(
            "SELECT p.id::text, p.acquirer_ref, r.amount_minor, r.currency "
            "FROM refunds r "
            "JOIN payments p ON p.id = r.payment_id "
            "JOIN ledger_txns lt ON lt.idempotency_ref = 'refund:' || r.id::text "
            "WHERE r.status = 'SUCCEEDED' "
            "  AND lt.created_at >= ($1::date AT TIME ZONE 'UTC') "
            "  AND lt.created_at < (($1::date + interval '1 day') AT TIME ZONE 'UTC') "
            "ORDER BY r.created_at ASC, r.amount_minor ASC, r.id ASC",
            {settlementDate}
        );
        for (int r = 0; r < refRes.rows(); ++r) {
            InternalReconRow row;
            row.payment_id = refRes.getString(r, 0);
            row.acquirer_ref = refRes.getString(r, 1);
            row.type = "REFUND";
            row.amount_minor = refRes.getInt64(r, 2);
            row.currency = refRes.getString(r, 3);
            row.fee_minor = 0;
            paymentIdByAcqRef[row.acquirer_ref] = row.payment_id;
            internalRows.push_back(std::move(row));
        }
    }

    auto resolvePaymentId = [&](const std::string& acqRef) -> std::optional<std::string> {
        auto it = paymentIdByAcqRef.find(acqRef);
        if (it != paymentIdByAcqRef.end()) return it->second;
        auto conn = pool_.acquire();
        auto res = conn.execParams("SELECT id::text FROM payments WHERE acquirer_ref = $1", {acqRef});
        if (res.rows() > 0) {
            std::string pid = res.getString(0, 0);
            paymentIdByAcqRef[acqRef] = pid;
            return pid;
        }
        return std::nullopt;
    };

    std::vector<PendingBreakInsert> breaks;
    int matchedCount = 0;

    // 1. Separate STALE_PENDING CSV rows and group remaining CSV rows by (acquirer_ref, type)
    std::map<std::pair<std::string, std::string>, std::vector<AcquirerCsvRow>> csvByKey;
    for (const auto& csvRow : targetCsv) {
        if (csvRow.type == "STALE_PENDING") {
            auto pid = resolvePaymentId(csvRow.acquirer_ref);
            breaks.push_back(PendingBreakInsert{
                csvRow.acquirer_ref,
                pid,
                "TIMING_DIFFERENCE",
                std::nullopt,
                csvRow.amount_minor,
                std::nullopt,
                csvRow.fee_minor
            });
            continue;
        }
        csvByKey[{csvRow.acquirer_ref, csvRow.type}].push_back(csvRow);
    }

    // Group internal rows by (acquirer_ref, type)
    std::map<std::pair<std::string, std::string>, std::vector<size_t>> internalIdxByKey;
    for (size_t i = 0; i < internalRows.size(); ++i) {
        internalIdxByKey[{internalRows[i].acquirer_ref, internalRows[i].type}].push_back(i);
    }

    std::map<std::pair<std::string, std::string>, std::vector<bool>> csvUsedByKey;

    // 2. & 3. Match CSV groups against internal groups
    for (const auto& [key, csvGroup] : csvByKey) {
        auto intIt = internalIdxByKey.find(key);
        size_t intCount = (intIt == internalIdxByKey.end()) ? 0 : intIt->second.size();

        if (csvGroup.size() > 1 && csvGroup.size() > intCount) {
            // DUPLICATE detected in acquirer CSV
            std::optional<std::string> pid;
            std::optional<int64_t> intAmt;
            std::optional<int64_t> intFee;
            if (intCount > 0) {
                for (size_t idx : intIt->second) {
                    internalRows[idx].matched = true;
                }
                const auto& firstInt = internalRows[intIt->second[0]];
                pid = firstInt.payment_id;
                intAmt = firstInt.amount_minor;
                intFee = firstInt.fee_minor;
            } else {
                pid = resolvePaymentId(key.first);
            }
            breaks.push_back(PendingBreakInsert{
                key.first,
                pid,
                "DUPLICATE",
                intAmt,
                csvGroup[0].amount_minor,
                intFee,
                csvGroup[0].fee_minor
            });
            csvUsedByKey[key] = std::vector<bool>(csvGroup.size(), true);
            continue;
        }

        if (intCount == 0) {
            csvUsedByKey[key] = std::vector<bool>(csvGroup.size(), false);
            continue;
        }

        std::vector<bool> intUsed(intCount, false);
        std::vector<bool> csvUsed(csvGroup.size(), false);

        // Pass 1: Greedy exact match on (amount_minor, fee_minor, settled_date)
        for (size_t ii = 0; ii < intCount; ++ii) {
            auto& intRow = internalRows[intIt->second[ii]];
            for (size_t ci = 0; ci < csvGroup.size(); ++ci) {
                if (csvUsed[ci]) continue;
                const auto& csvRow = csvGroup[ci];
                if (intRow.amount_minor == csvRow.amount_minor &&
                    intRow.fee_minor == csvRow.fee_minor &&
                    csvRow.settled_date == settlementDate) {
                    intUsed[ii] = true;
                    csvUsed[ci] = true;
                    intRow.matched = true;
                    ++matchedCount;
                    break;
                }
            }
        }

        // Pass 2: Greedy exact match on (amount_minor, fee_minor) where settled_date differs -> TIMING_DIFFERENCE
        for (size_t ii = 0; ii < intCount; ++ii) {
            if (intUsed[ii]) continue;
            auto& intRow = internalRows[intIt->second[ii]];
            for (size_t ci = 0; ci < csvGroup.size(); ++ci) {
                if (csvUsed[ci]) continue;
                const auto& csvRow = csvGroup[ci];
                if (intRow.amount_minor == csvRow.amount_minor &&
                    intRow.fee_minor == csvRow.fee_minor) {
                    intUsed[ii] = true;
                    csvUsed[ci] = true;
                    intRow.matched = true;
                    breaks.push_back(PendingBreakInsert{
                        intRow.acquirer_ref,
                        intRow.payment_id,
                        "TIMING_DIFFERENCE",
                        intRow.amount_minor,
                        csvRow.amount_minor,
                        intRow.fee_minor,
                        csvRow.fee_minor
                    });
                    break;
                }
            }
        }

        // Pass 3: Pair remaining unmatched items in order -> AMOUNT_MISMATCH / FEE_MISMATCH
        size_t ci = 0;
        for (size_t ii = 0; ii < intCount; ++ii) {
            if (intUsed[ii]) continue;
            while (ci < csvGroup.size() && csvUsed[ci]) ++ci;
            if (ci >= csvGroup.size()) break;

            auto& intRow = internalRows[intIt->second[ii]];
            const auto& csvRow = csvGroup[ci];
            intUsed[ii] = true;
            csvUsed[ci] = true;
            intRow.matched = true;

            if (intRow.amount_minor != csvRow.amount_minor) {
                breaks.push_back(PendingBreakInsert{
                    intRow.acquirer_ref,
                    intRow.payment_id,
                    "AMOUNT_MISMATCH",
                    intRow.amount_minor,
                    csvRow.amount_minor,
                    intRow.fee_minor,
                    csvRow.fee_minor
                });
            } else {
                breaks.push_back(PendingBreakInsert{
                    intRow.acquirer_ref,
                    intRow.payment_id,
                    "FEE_MISMATCH",
                    intRow.amount_minor,
                    csvRow.amount_minor,
                    intRow.fee_minor,
                    csvRow.fee_minor
                });
            }
        }

        csvUsedByKey[key] = std::move(csvUsed);
    }

    // 4. Unmatched internal rows -> adjacent +/-1 day TIMING_DIFFERENCE or MISSING_AT_ACQUIRER
    for (const auto& intRow : internalRows) {
        if (intRow.matched) continue;
        if (adjacentKeys.count({intRow.acquirer_ref, intRow.type}) > 0) {
            breaks.push_back(PendingBreakInsert{
                intRow.acquirer_ref,
                intRow.payment_id,
                "TIMING_DIFFERENCE",
                intRow.amount_minor,
                std::nullopt,
                intRow.fee_minor,
                std::nullopt
            });
        } else {
            breaks.push_back(PendingBreakInsert{
                intRow.acquirer_ref,
                intRow.payment_id,
                "MISSING_AT_ACQUIRER",
                intRow.amount_minor,
                std::nullopt,
                intRow.fee_minor,
                std::nullopt
            });
        }
    }

    // 5. Unmatched remaining CSV rows -> MISSING_INTERNALLY
    for (const auto& [key, csvGroup] : csvByKey) {
        const auto& used = csvUsedByKey[key];
        for (size_t ci = 0; ci < csvGroup.size(); ++ci) {
            if (ci < used.size() && used[ci]) continue;
            const auto& csvRow = csvGroup[ci];
            breaks.push_back(PendingBreakInsert{
                csvRow.acquirer_ref,
                resolvePaymentId(csvRow.acquirer_ref),
                "MISSING_INTERNALLY",
                std::nullopt,
                csvRow.amount_minor,
                std::nullopt,
                csvRow.fee_minor
            });
        }
    }

    // Persist recon_runs + recon_breaks idempotently
    auto conn = pool_.acquire();
    db::DbTransaction tx(conn);

    std::string runId = common::UuidV7::next();
    tx.execParams(
        "INSERT INTO recon_runs (id, settlement_date, status, total_internal_rows, total_acquirer_rows) "
        "VALUES ($1::uuid, $2::date, 'RUNNING', $3::int, $4::int)",
        {
            runId,
            settlementDate,
            std::to_string(internalRows.size()),
            std::to_string(targetCsv.size())
        }
    );

    for (const auto& b : breaks) {
        std::string breakId = common::UuidV7::next();
        tx.execParams(
            "INSERT INTO recon_breaks "
            "    (id, recon_run_id, settlement_date, acquirer_ref, payment_id, break_type, "
            "     internal_amount_minor, acquirer_amount_minor, internal_fee_minor, acquirer_fee_minor, status) "
            "VALUES ($1::uuid, $2::uuid, $3::date, $4, $5::uuid, $6, "
            "        $7::bigint, $8::bigint, $9::bigint, $10::bigint, 'OPEN') "
            "ON CONFLICT (settlement_date, break_type, COALESCE(acquirer_ref, ''), COALESCE(payment_id::TEXT, '')) DO NOTHING",
            {
                breakId,
                runId,
                settlementDate,
                b.acquirer_ref,
                b.payment_id,
                b.break_type,
                b.internal_amount_minor.has_value() ? std::optional<std::string>(std::to_string(*b.internal_amount_minor)) : std::nullopt,
                b.acquirer_amount_minor.has_value() ? std::optional<std::string>(std::to_string(*b.acquirer_amount_minor)) : std::nullopt,
                b.internal_fee_minor.has_value() ? std::optional<std::string>(std::to_string(*b.internal_fee_minor)) : std::nullopt,
                b.acquirer_fee_minor.has_value() ? std::optional<std::string>(std::to_string(*b.acquirer_fee_minor)) : std::nullopt
            }
        );
    }

    auto cntRes = tx.execParams(
        "SELECT COUNT(*) FROM recon_breaks WHERE settlement_date = $1::date",
        {settlementDate}
    );
    int totalBreaksForDate = cntRes.rows() > 0 ? cntRes.getInt(0, 0) : 0;

    std::string updSql = std::string(
        "UPDATE recon_runs "
        "   SET status = 'COMPLETED', "
        "       matched_count = $2::int, "
        "       break_count = $3::int, "
        "       completed_at = now() "
        " WHERE id = $1::uuid "
        "RETURNING "
    ) + kRunColumns;
    auto runRes = tx.execParams(
        updSql.c_str(),
        {runId, std::to_string(matchedCount), std::to_string(totalBreaksForDate)}
    );
    ReconRunDto result = mapRunRow(runRes, 0);

    refreshOpenBreaksMetrics(tx, metrics_);

    tx.commit();
    return result;
}

std::vector<ReconRunDto> ReconciliationService::listRuns() {
    auto conn = pool_.acquire();
    std::string sql = std::string("SELECT ") + kRunColumns +
                      " FROM recon_runs ORDER BY started_at DESC, id DESC LIMIT 100";
    auto res = conn.exec(sql.c_str());
    std::vector<ReconRunDto> out;
    out.reserve(static_cast<size_t>(res.rows()));
    for (int r = 0; r < res.rows(); ++r) {
        out.push_back(mapRunRow(res, r));
    }
    return out;
}

std::vector<ReconBreakDto> ReconciliationService::listBreaksForRun(const std::string& runId) {
    auto conn = pool_.acquire();
    auto runCheck = conn.execParams(
        "SELECT settlement_date::text FROM recon_runs WHERE id = $1::uuid",
        {runId}
    );
    if (runCheck.rows() == 0) {
        throw domain::ApiError::resourceNotFound("Reconciliation run not found");
    }
    std::string settlementDate = runCheck.getString(0, 0);

    std::string sql = std::string("SELECT ") + kBreakColumns +
                      " FROM recon_breaks WHERE settlement_date = $1::date "
                      "ORDER BY created_at ASC, id ASC";
    auto res = conn.execParams(sql.c_str(), {settlementDate});
    std::vector<ReconBreakDto> out;
    out.reserve(static_cast<size_t>(res.rows()));
    for (int r = 0; r < res.rows(); ++r) {
        out.push_back(mapBreakRow(res, r));
    }
    return out;
}

ReconBreakDto ReconciliationService::resolveBreak(const std::string& breakId, const ResolveBreakRequest& req) {
    if (req.status != "RESOLVED" && req.status != "WRITTEN_OFF") {
        throw domain::ApiError::validationFailed("status must be RESOLVED or WRITTEN_OFF");
    }
    if (req.resolution_note.has_value() && req.resolution_note->size() > 500) {
        throw domain::ApiError::validationFailed("resolution_note must be at most 500 characters");
    }
    if (req.create_adjustment) {
        if (!req.adjustment_amount_minor.has_value() || *req.adjustment_amount_minor <= 0) {
            throw domain::ApiError::validationFailed("adjustment_amount_minor must be a positive integer when create_adjustment is true");
        }
        if (!req.currency.has_value() || !domain::MoneyMath::isValidCurrency(*req.currency)) {
            throw domain::ApiError::validationFailed("currency must be a 3-letter uppercase ISO-4217 code when create_adjustment is true");
        }
    }

    auto conn = pool_.acquire();
    db::DbTransaction tx(conn);

    std::string selSql = std::string("SELECT ") + kBreakColumns +
                         " FROM recon_breaks WHERE id = $1::uuid FOR UPDATE";
    auto existingRes = tx.execParams(selSql.c_str(), {breakId});
    if (existingRes.rows() == 0) {
        throw domain::ApiError::resourceNotFound("Reconciliation break not found");
    }
    ReconBreakDto existing = mapBreakRow(existingRes, 0);

    std::optional<std::string> adjTxnId = existing.adjustment_txn_id;
    if (req.create_adjustment && !adjTxnId.has_value()) {
        std::string ccy = *req.currency;
        int64_t amt = *req.adjustment_amount_minor;

        ledger::LedgerTxnRequest adjReq;
        adjReq.payment_id = existing.payment_id;
        adjReq.kind = "RECON_ADJUSTMENT";
        adjReq.idempotency_ref = "recon_adj:" + breakId;
        adjReq.description = "Reconciliation variance adjustment (" + existing.break_type + ")";
        adjReq.entries.push_back(ledger::LedgerEntryRequest{
            ledger::LedgerService::reconVarianceAccount(ccy),
            'D',
            amt,
            ccy
        });
        adjReq.entries.push_back(ledger::LedgerEntryRequest{
            ledger::LedgerService::platformBankCashAccount(ccy),
            'C',
            amt,
            ccy
        });
        adjTxnId = ledger_service_.postTransaction(tx, adjReq);
    }

    std::string updSql = std::string(
        "UPDATE recon_breaks "
        "   SET status = $2, "
        "       resolution_note = $3, "
        "       adjustment_txn_id = $4::uuid, "
        "       resolved_at = now() "
        " WHERE id = $1::uuid "
        "RETURNING "
    ) + kBreakColumns;

    auto updRes = tx.execParams(
        updSql.c_str(),
        {breakId, req.status, req.resolution_note, adjTxnId}
    );
    ReconBreakDto updated = mapBreakRow(updRes, 0);
    refreshOpenBreaksMetrics(tx, metrics_);
    tx.commit();
    return updated;
}

} // namespace paystream::reconciliation
