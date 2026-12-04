#include "acquirer/CircuitBreaker.hpp"
#include "common/Logger.hpp"
#include "common/TraceContext.hpp"
#include "common/UuidV7.hpp"
#include "domain/Errors.hpp"
#include "domain/KeysetCursor.hpp"
#include "domain/MoneyMath.hpp"
#include "domain/PaymentStateMachine.hpp"
#include "domain/PaymentStatus.hpp"
#include "ledger/LedgerService.hpp"
#include "outbox/HmacSigner.hpp"
#include "outbox/SsrfGuard.hpp"
#include "reconciliation/CsvParser.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#define PS_CHECK(cond)                                                                             \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond "\n";    \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

using namespace paystream::domain;
using namespace paystream::common;
using namespace paystream::ledger;
using namespace paystream::acquirer;
using namespace paystream::outbox;
using namespace paystream::reconciliation;

namespace {

void testFsmExhaustiveMatrix() {
    const std::vector<PaymentStatus> allStatuses = {
        PaymentStatus::CREATED,
        PaymentStatus::PENDING_ACQUIRER,
        PaymentStatus::AUTHORIZED,
        PaymentStatus::FAILED,
        PaymentStatus::CAPTURED,
        PaymentStatus::VOIDED,
        PaymentStatus::EXPIRED,
        PaymentStatus::PARTIALLY_REFUNDED,
        PaymentStatus::REFUNDED
    };

    const std::set<std::pair<PaymentStatus, PaymentStatus>> legalTransitions = {
        {PaymentStatus::PENDING_ACQUIRER, PaymentStatus::AUTHORIZED},
        {PaymentStatus::PENDING_ACQUIRER, PaymentStatus::CAPTURED},
        {PaymentStatus::PENDING_ACQUIRER, PaymentStatus::FAILED},
        {PaymentStatus::AUTHORIZED, PaymentStatus::CAPTURED},
        {PaymentStatus::AUTHORIZED, PaymentStatus::VOIDED},
        {PaymentStatus::AUTHORIZED, PaymentStatus::EXPIRED},
        {PaymentStatus::CAPTURED, PaymentStatus::PARTIALLY_REFUNDED},
        {PaymentStatus::CAPTURED, PaymentStatus::REFUNDED},
        {PaymentStatus::PARTIALLY_REFUNDED, PaymentStatus::PARTIALLY_REFUNDED},
        {PaymentStatus::PARTIALLY_REFUNDED, PaymentStatus::REFUNDED}
    };

    int legalCount = 0;
    int illegalCount = 0;

    for (auto from : allStatuses) {
        for (auto to : allStatuses) {
            bool expectedLegal = legalTransitions.count({from, to}) > 0;
            PS_CHECK(PaymentStateMachine::canTransition(from, to) == expectedLegal);
            if (expectedLegal) {
                PaymentStateMachine::assertLegal(from, to);
                ++legalCount;
            } else {
                bool threw = false;
                try {
                    PaymentStateMachine::assertLegal(from, to);
                } catch (const ApiError& err) {
                    threw = true;
                    PS_CHECK(err.httpStatus() == 409);
                    PS_CHECK(err.code() == "invalid_state_transition");
                }
                PS_CHECK(threw);
                ++illegalCount;
            }
        }
    }

    PS_CHECK(legalCount == 10);
    PS_CHECK(illegalCount == 71);
    std::cout << "[PASS] testFsmExhaustiveMatrix (81 pairs verified)\n";
}

void testMoneyMathHalfEven() {
    // Ties to even at 200 bps (2%)
    // 25 * 200 / 10000 = 0.5 -> 0 (even)
    PS_CHECK(MoneyMath::calculateFee(25, 200) == 0);
    // 75 * 200 / 10000 = 1.5 -> 2 (even)
    PS_CHECK(MoneyMath::calculateFee(75, 200) == 2);
    // 125 * 200 / 10000 = 2.5 -> 2 (even)
    PS_CHECK(MoneyMath::calculateFee(125, 200) == 2);
    // 175 * 200 / 10000 = 3.5 -> 4 (even)
    PS_CHECK(MoneyMath::calculateFee(175, 200) == 4);

    // Non-ties
    PS_CHECK(MoneyMath::calculateFee(24, 200) == 0);
    PS_CHECK(MoneyMath::calculateFee(26, 200) == 1);
    PS_CHECK(MoneyMath::calculateFee(100000, 200) == 2000);
    PS_CHECK(MoneyMath::calculateFee(100000, 250) == 2500);
    PS_CHECK(MoneyMath::calculateFee(1, 200) == 0);
    PS_CHECK(MoneyMath::calculateFee(0, 200) == 0);
    PS_CHECK(MoneyMath::calculateFee(50000, 0) == 0);

    // Overflow safety with __int128: 10^14 * 250 / 10000 = 2.5 * 10^12
    PS_CHECK(MoneyMath::calculateFee(100000000000000LL, 250) == 2500000000000LL);

    // Validation failures
    bool threwNeg = false;
    try {
        MoneyMath::validatePositiveMinor(0);
    } catch (const ApiError& e) {
        threwNeg = (e.httpStatus() == 400 && e.code() == "validation_failed");
    }
    PS_CHECK(threwNeg);

    PS_CHECK(MoneyMath::isValidCurrency("INR"));
    PS_CHECK(MoneyMath::isValidCurrency("USD"));
    PS_CHECK(!MoneyMath::isValidCurrency("inr"));
    PS_CHECK(!MoneyMath::isValidCurrency("IN"));
    PS_CHECK(!MoneyMath::isValidCurrency("INRX"));

    std::cout << "[PASS] testMoneyMathHalfEven\n";
}

void testRandomizedLedgerConservation200Trials() {
    std::mt19937_64 rng(42);
    std::uniform_int_distribution<int64_t> amountDist(100, 1000000);
    std::uniform_int_distribution<int> feeDist(0, 500);
    std::uniform_int_distribution<int> boolDist(0, 1);
    std::uniform_int_distribution<int> refundStepsDist(1, 6);

    __extension__ using Int128 = __int128;
    Int128 globalDebits = 0;
    Int128 globalCredits = 0;
    int totalLedgerTxnsChecked = 0;

    for (int trial = 0; trial < 200; ++trial) {
        std::string paymentId = UuidV7::next();
        std::string merchantId = "01900000-0000-7000-8000-000000000001";
        std::string currency = (trial % 2 == 0) ? "INR" : "USD";
        int64_t amountMinor = amountDist(rng);
        int32_t feeBps = feeDist(rng);
        bool isAuto = boolDist(rng) == 1;

        PaymentStatus status = PaymentStatus::PENDING_ACQUIRER;
        int64_t capturedMinor = 0;
        int64_t refundedMinor = 0;

        auto verifyTxnBalanced = [&](const LedgerTxnRequest& txn) {
            Int128 d = 0;
            Int128 c = 0;
            PS_CHECK(txn.entries.size() >= 2);
            for (const auto& e : txn.entries) {
                PS_CHECK(e.amount_minor > 0);
                PS_CHECK(e.currency == currency);
                if (e.direction == 'D') d += e.amount_minor;
                else if (e.direction == 'C') c += e.amount_minor;
                else PS_CHECK(false);
            }
            PS_CHECK(d == c);
            globalDebits += d;
            globalCredits += c;
            ++totalLedgerTxnsChecked;
        };

        if (isAuto) {
            PaymentStateMachine::assertLegal(status, PaymentStatus::CAPTURED);
            status = PaymentStatus::CAPTURED;
            capturedMinor = amountMinor;
            auto txn = LedgerService::buildCaptureTxn(paymentId, merchantId, currency, capturedMinor, feeBps);
            verifyTxnBalanced(txn);
        } else {
            PaymentStateMachine::assertLegal(status, PaymentStatus::AUTHORIZED);
            status = PaymentStatus::AUTHORIZED;

            if (boolDist(rng) == 0) {
                // Void
                PaymentStateMachine::assertLegal(status, PaymentStatus::VOIDED);
                status = PaymentStatus::VOIDED;
            } else {
                // Full or partial capture
                std::uniform_int_distribution<int64_t> capDist(1, amountMinor);
                int64_t capAmt = (trial % 3 == 0) ? amountMinor : capDist(rng);
                PaymentStateMachine::assertLegal(status, PaymentStatus::CAPTURED);
                status = PaymentStatus::CAPTURED;
                capturedMinor = capAmt;
                auto txn = LedgerService::buildCaptureTxn(paymentId, merchantId, currency, capturedMinor, feeBps);
                verifyTxnBalanced(txn);
            }
        }

        PS_CHECK(capturedMinor <= amountMinor);
        PS_CHECK(refundedMinor <= capturedMinor);

        if (status == PaymentStatus::CAPTURED) {
            int steps = refundStepsDist(rng);
            for (int s = 0; s < steps && refundedMinor < capturedMinor; ++s) {
                int64_t remaining = capturedMinor - refundedMinor;
                std::uniform_int_distribution<int64_t> refDist(1, remaining + 50);
                int64_t reqRef = (s == steps - 1 && trial % 4 == 0) ? remaining : refDist(rng);
                if (reqRef > remaining) {
                    // Would exceed limit; verify conservation holds untouched
                    PS_CHECK(refundedMinor + reqRef > capturedMinor);
                    continue;
                }
                PaymentStatus nextSt = (refundedMinor + reqRef == capturedMinor)
                                           ? PaymentStatus::REFUNDED
                                           : PaymentStatus::PARTIALLY_REFUNDED;
                PaymentStateMachine::assertLegal(status, nextSt);
                status = nextSt;
                refundedMinor += reqRef;
                auto txn = LedgerService::buildRefundTxn(paymentId, UuidV7::next(), merchantId, currency, reqRef);
                verifyTxnBalanced(txn);
                PS_CHECK(refundedMinor <= capturedMinor);
            }
        }
    }

    PS_CHECK(globalDebits == globalCredits);
    PS_CHECK(totalLedgerTxnsChecked > 200);
    std::cout << "[PASS] testRandomizedLedgerConservation200Trials (txns=" << totalLedgerTxnsChecked << ")\n";
}

void testKeysetCursor() {
    std::string ts = "2026-12-04T12:34:56.123456Z";
    std::string id = "01900000-0000-7000-8000-000000000001";
    std::string encoded = KeysetCursor::encode(ts, id);
    auto decoded = KeysetCursor::decode(encoded);
    PS_CHECK(decoded.created_at_iso == ts);
    PS_CHECK(decoded.id == id);

    // Invalid cursors must throw 400 validation_failed
    std::vector<std::string> badTokens = {
        "",
        "not!base64url",
        "e30", // {}
        "eyJjIjoiYmFkIiwiaSI6IjAxOTAwMDAwLTAwMDAtNzAwMC04MDAwLTAwMDAwMDAwMDAwMSJ9", // bad ts
        "eyJjIjoiMjAyNi0xMi0wNFQxMjozNDo1Ni4xMjM0NTZaIiwiaSI6Im5vdC1hLXV1aWQifQ" // bad uuid
    };
    for (const auto& tok : badTokens) {
        bool threw = false;
        try {
            KeysetCursor::decode(tok);
        } catch (const ApiError& e) {
            threw = (e.httpStatus() == 400 && e.code() == "validation_failed");
        }
        PS_CHECK(threw);
    }

    // Calendar date & leap-year validation
    PS_CHECK(KeysetCursor::isValidIsoUtcTimestamp("2024-02-29T12:00:00Z"));
    PS_CHECK(!KeysetCursor::isValidIsoUtcTimestamp("2025-02-29T12:00:00Z"));
    PS_CHECK(!KeysetCursor::isValidIsoUtcTimestamp("2026-02-31T12:00:00Z"));
    PS_CHECK(!KeysetCursor::isValidIsoUtcTimestamp("2026-04-31T12:00:00Z"));
    std::string feb31Token = KeysetCursor::encode("2026-02-31T12:00:00Z", id);
    bool threwFeb31 = false;
    try {
        KeysetCursor::decode(feb31Token);
    } catch (const ApiError& e) {
        threwFeb31 = (e.httpStatus() == 400 && e.code() == "validation_failed");
    }
    PS_CHECK(threwFeb31);

    std::cout << "[PASS] testKeysetCursor\n";
}

void testCircuitBreakerStateTransitions() {
    auto fakeNow = std::chrono::steady_clock::time_point{};
    auto clock = [&fakeNow]() { return fakeNow; };

    CircuitBreakerConfig cfg;
    cfg.window_size = 20;
    cfg.min_calls = 10;
    cfg.failure_rate_pct = 50;
    cfg.slow_call_ms = 1200;
    cfg.slow_rate_pct = 60;
    cfg.open_wait_sec = 15;
    cfg.half_open_calls = 5;

    std::vector<std::string> stateLog;
    CircuitBreaker cb(cfg, clock, [&](const std::string& st) { stateLog.push_back(st); });
    PS_CHECK(cb.state() == CircuitState::CLOSED);

    // 4 successes + 6 failures -> 10 calls, 60% failure rate -> trips OPEN
    for (int i = 0; i < 4; ++i) {
        PS_CHECK(cb.allowRequest());
        cb.recordOutcome(false, 50);
        PS_CHECK(cb.state() == CircuitState::CLOSED);
    }
    for (int i = 0; i < 6; ++i) {
        PS_CHECK(cb.allowRequest());
        cb.recordOutcome(true, 50);
    }
    PS_CHECK(cb.state() == CircuitState::OPEN);
    PS_CHECK(!cb.allowRequest());

    // Advance 14s -> still OPEN
    fakeNow += std::chrono::seconds(14);
    PS_CHECK(cb.state() == CircuitState::OPEN);
    PS_CHECK(!cb.allowRequest());

    // Advance +1s (15s total) -> transitions to HALF_OPEN on allowRequest
    fakeNow += std::chrono::seconds(1);
    PS_CHECK(cb.state() == CircuitState::HALF_OPEN);

    // Test HALF_OPEN -> OPEN on probe failures
    for (int i = 0; i < 5; ++i) {
        PS_CHECK(cb.allowRequest());
    }
    // 6th call in HALF_OPEN rejected before probes finish
    PS_CHECK(!cb.allowRequest());
    for (int i = 0; i < 5; ++i) {
        cb.recordOutcome(i < 3, 50); // 3/5 = 60% fail -> re-opens
    }
    PS_CHECK(cb.state() == CircuitState::OPEN);

    // Wait 15s again -> HALF_OPEN -> 5 healthy probes -> CLOSED
    fakeNow += std::chrono::seconds(15);
    for (int i = 0; i < 5; ++i) {
        PS_CHECK(cb.allowRequest());
        cb.recordOutcome(false, 40);
    }
    PS_CHECK(cb.state() == CircuitState::CLOSED);
    PS_CHECK(cb.allowRequest());

    std::cout << "[PASS] testCircuitBreakerStateTransitions\n";
}

void testUuidV7AndLoggerAndTrace() {
    std::string prev;
    for (int i = 0; i < 5000; ++i) {
        std::string cur = UuidV7::next();
        PS_CHECK(UuidV7::isValidUuid(cur));
        PS_CHECK(cur[14] == '7'); // version 7
        char var = cur[19];
        PS_CHECK(var == '8' || var == '9' || var == 'a' || var == 'b');
        if (!prev.empty()) {
            PS_CHECK(cur > prev);
        }
        prev = cur;
    }

    auto redacted = Logger::redactSensitive(nlohmann::json{
        {"secret_current", "whsec_123"},
        {"secret_previous", "whsec_old"},
        {"authorization", "Bearer sk_test_m01_secret"},
        {"key_hash", "abc123"},
        {"password", "hunter2"},
        {"order_reference", "ord_1"}
    });
    PS_CHECK(redacted["secret_current"] == "[REDACTED]");
    PS_CHECK(redacted["secret_previous"] == "[REDACTED]");
    PS_CHECK(redacted["authorization"] == "[REDACTED]");
    PS_CHECK(redacted["key_hash"] == "[REDACTED]");
    PS_CHECK(redacted["password"] == "[REDACTED]");
    PS_CHECK(redacted["order_reference"] == "ord_1");

    auto tc = TraceContext::parseOrCreate("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01");
    PS_CHECK(tc.trace_id == "4bf92f3577b34da6a3ce929d0e0e4736");
    PS_CHECK(tc.span_id == "00f067aa0ba902b7");

    auto generated = TraceContext::parseOrCreate("invalid");
    PS_CHECK(generated.trace_id.size() == 32);
    PS_CHECK(generated.span_id.size() == 16);

    std::cout << "[PASS] testUuidV7AndLoggerAndTrace\n";
}

void testHmacSigner() {
    const std::string body = R"({"id":"evt_123","type":"payment.captured","data":{"amount":1000}})";
    const std::string secret1 = "whsec_current_secret_123456";
    const std::string secret2 = "whsec_previous_secret_654321";
    const int64_t ts = 1700000000;

    std::string sig = HmacSigner::sign(body, secret1, ts);
    PS_CHECK(sig.rfind("t=1700000000,v1=", 0) == 0);

    // Valid at t and t+300
    PS_CHECK(HmacSigner::verify(body, sig, secret1, "", ts, 300));
    PS_CHECK(HmacSigner::verify(body, sig, secret1, "", ts + 300, 300));

    // 1-byte body tamper fails
    std::string tamperedBody = body;
    tamperedBody[10] = '9';
    PS_CHECK(!HmacSigner::verify(tamperedBody, sig, secret1, "", ts, 300));

    // 1-byte signature tamper fails
    std::string tamperedSig = sig;
    tamperedSig.back() = (tamperedSig.back() == 'a') ? 'b' : 'a';
    PS_CHECK(!HmacSigner::verify(body, tamperedSig, secret1, "", ts, 300));

    // Stale (> 300s) fails
    PS_CHECK(!HmacSigner::verify(body, sig, secret1, "", ts + 301, 300));
    PS_CHECK(!HmacSigner::verify(body, sig, secret1, "", ts - 301, 300));

    // Secret rotation: signed with secret2 (previous), verified with secret1 (current) + secret2 (previous)
    std::string rotatedSig = HmacSigner::sign(body, secret2, ts);
    PS_CHECK(!HmacSigner::verify(body, rotatedSig, secret1, "", ts, 300));
    PS_CHECK(HmacSigner::verify(body, rotatedSig, secret1, secret2, ts, 300));

    std::cout << "[PASS] testHmacSigner\n";
}

void testSsrfGuard() {
    std::string reason;
    // Blocked IPv4 ranges
    PS_CHECK(SsrfGuard::isBlockedIpString("169.254.169.254", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("127.0.0.1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("127.255.255.1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("10.0.0.1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("172.16.0.1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("172.31.255.254", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("192.168.1.10", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("100.64.0.1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("0.0.0.0", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("224.0.0.1", reason));

    // Blocked IPv6 & IPv4-mapped IPv6
    PS_CHECK(SsrfGuard::isBlockedIpString("::1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("::", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("fc00::1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("fe80::1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("ff02::1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("::ffff:127.0.0.1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("::ffff:169.254.169.254", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("::ffff:10.0.0.1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("::127.0.0.1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("::169.254.169.254", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("64:ff9b::127.0.0.1", reason));
    PS_CHECK(SsrfGuard::isBlockedIpString("64:ff9b::169.254.169.254", reason));

    // Public IPs allowed
    PS_CHECK(!SsrfGuard::isBlockedIpString("93.184.216.34", reason));
    PS_CHECK(!SsrfGuard::isBlockedIpString("8.8.8.8", reason));
    PS_CHECK(!SsrfGuard::isBlockedIpString("172.32.0.1", reason));
    PS_CHECK(!SsrfGuard::isBlockedIpString("2606:2800:220:1:248:1893:25c8:1946", reason));

    // URL validation & resolution
    auto meta = SsrfGuard::validateAndResolve("http://169.254.169.254/latest/meta-data");
    PS_CHECK(!meta.allowed);
    PS_CHECK(meta.reason.find("ssrf_blocked") != std::string::npos);

    auto loop = SsrfGuard::validateAndResolve("http://127.0.0.1:8080/hook");
    PS_CHECK(!loop.allowed);

    auto v6Mapped = SsrfGuard::validateAndResolve("http://[::ffff:127.0.0.1]:8080/hook");
    PS_CHECK(!v6Mapped.allowed);

    auto v6Compat = SsrfGuard::validateAndResolve("http://[::127.0.0.1]:8080/hook");
    PS_CHECK(!v6Compat.allowed);

    auto v6CompatMeta = SsrfGuard::validateAndResolve("http://[::169.254.169.254]/latest/meta-data");
    PS_CHECK(!v6CompatMeta.allowed);

    auto nat64Loop = SsrfGuard::validateAndResolve("http://[64:ff9b::127.0.0.1]:8080/hook");
    PS_CHECK(!nat64Loop.allowed);

    auto nat64Meta = SsrfGuard::validateAndResolve("http://[64:ff9b::169.254.169.254]/latest/meta-data");
    PS_CHECK(!nat64Meta.allowed);

    auto badPortSuffix = SsrfGuard::validateAndResolve("http://93.184.216.34:80abc/hook");
    PS_CHECK(!badPortSuffix.allowed);

    auto badScheme = SsrfGuard::validateAndResolve("ftp://93.184.216.34/hook");
    PS_CHECK(!badScheme.allowed);

    // Explicit allowlist overrides localhost block for test environments
    auto allowedLocal = SsrfGuard::validateAndResolve("http://127.0.0.1:9999/hook", {"127.0.0.1"});
    PS_CHECK(allowedLocal.allowed);
    PS_CHECK(allowedLocal.resolved_ip == "127.0.0.1");
    PS_CHECK(allowedLocal.port == 9999);
    PS_CHECK(allowedLocal.path == "/hook");

    std::cout << "[PASS] testSsrfGuard\n";
}

void testCsvParser() {
    std::string csv =
        "acquirer_ref,type,amount_minor,currency,fee_minor,settled_at\n"
        "acq_1,CAPTURE,100000,INR,2000,2026-12-04T12:00:00.000Z\n"
        "acq_1,REFUND,30000,INR,0,2026-12-04T12:05:00.000Z\n";
    auto rows = CsvParser::parseSettlementCsv(csv);
    PS_CHECK(rows.size() == 2);
    PS_CHECK(rows[0].acquirer_ref == "acq_1");
    PS_CHECK(rows[0].type == "CAPTURE");
    PS_CHECK(rows[0].amount_minor == 100000);
    PS_CHECK(rows[0].fee_minor == 2000);
    PS_CHECK(rows[0].settled_date == "2026-12-04");
    PS_CHECK(rows[1].type == "REFUND");
    PS_CHECK(rows[1].fee_minor == 0);

    // Whitespace-only lines skipped
    std::string wsCsv =
        "acquirer_ref,type,amount_minor,currency,fee_minor,settled_at\r\n"
        "   \r\n"
        "acq_ws,CAPTURE,500,INR,10,2026-12-04T12:00:00Z\r\n"
        " \t \r\n";
    auto wsRows = CsvParser::parseSettlementCsv(wsCsv);
    PS_CHECK(wsRows.size() == 1);
    PS_CHECK(wsRows[0].amount_minor == 500);

    // Trailing garbage in integer columns rejected
    bool threwTrailing = false;
    try {
        CsvParser::parseSettlementCsv(
            "acquirer_ref,type,amount_minor,currency,fee_minor,settled_at\n"
            "acq_bad,CAPTURE,100abc,INR,0,2026-12-04T12:00:00Z\n"
        );
    } catch (const std::runtime_error&) {
        threwTrailing = true;
    }
    PS_CHECK(threwTrailing);

    bool threwFeeTrailing = false;
    try {
        CsvParser::parseSettlementCsv(
            "acquirer_ref,type,amount_minor,currency,fee_minor,settled_at\n"
            "acq_bad2,CAPTURE,100,INR,10xyz,2026-12-04T12:00:00Z\n"
        );
    } catch (const std::runtime_error&) {
        threwFeeTrailing = true;
    }
    PS_CHECK(threwFeeTrailing);

    std::cout << "[PASS] testCsvParser\n";
}

} // namespace

int main() {
    testFsmExhaustiveMatrix();
    testMoneyMathHalfEven();
    testRandomizedLedgerConservation200Trials();
    testKeysetCursor();
    testCircuitBreakerStateTransitions();
    testUuidV7AndLoggerAndTrace();
    testHmacSigner();
    testSsrfGuard();
    testCsvParser();
    std::cout << "ALL UNIT TESTS PASSED\n";
    return 0;
}
