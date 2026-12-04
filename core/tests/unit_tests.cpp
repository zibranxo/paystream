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

} // namespace

int main() {
    testFsmExhaustiveMatrix();
    testMoneyMathHalfEven();
    testRandomizedLedgerConservation200Trials();
    testKeysetCursor();
    testCircuitBreakerStateTransitions();
    testUuidV7AndLoggerAndTrace();
    std::cout << "ALL UNIT TESTS PASSED\n";
    return 0;
}
