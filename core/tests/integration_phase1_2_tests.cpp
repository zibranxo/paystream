#include "acquirer/AcquirerClient.hpp"
#include "common/Config.hpp"
#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "common/UuidV7.hpp"
#include "db/DbTransaction.hpp"
#include "db/MigrationRunner.hpp"
#include "db/PgPool.hpp"
#include "domain/MoneyMath.hpp"
#include "ledger/LedgerRepository.hpp"
#include "ledger/LedgerService.hpp"
#include "payment/PaymentHandlers.hpp"
#include "payment/PaymentRepository.hpp"
#include "payment/PaymentService.hpp"

#include <atomic>
#include <cstdlib>
#include <httplib.h>
#include <iostream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#define PS_CHECK(cond)                                                                             \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond "\n";    \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

#if defined(_WIN32)
#include <winsock2.h>
#endif

using namespace paystream;

namespace {

constexpr const char* kMerchant1Id = "01900000-0000-7000-8000-000000000001";
constexpr const char* kMerchant2Id = "01900000-0000-7000-8000-000000000002";

struct MockTx {
    std::string acquirer_ref;
    int64_t amount_minor = 0;
    int64_t captured_minor = 0;
    int64_t refunded_minor = 0;
    std::string currency;
    std::string capture_method;
    std::string status; // APPROVED, CAPTURED, VOIDED, DECLINED
    int fee_bps = 200;
};

struct MockSimulator {
    std::mutex mu;
    std::unordered_map<std::string, MockTx> txs;
    std::unordered_map<std::string, int> refundResults; // refund_ref -> 200
    std::atomic<int> authorizeCalls{0};
    std::atomic<int> captureCalls{0};
    std::atomic<int> refundCalls{0};

    void attach(httplib::Server& srv) {
        srv.Post("/sim/authorize", [this](const httplib::Request& req, httplib::Response& res) {
            ++authorizeCalls;
            auto j = nlohmann::json::parse(req.body);
            std::string ref = j.at("acquirer_ref").get<std::string>();
            int64_t amt = j.at("amount_minor").get<int64_t>();
            std::string ccy = j.at("currency").get<std::string>();
            std::string tok = j.at("payment_token").get<std::string>();
            std::string cm = j.value("capture_method", "MANUAL");
            int feeBps = j.value("fee_bps", 200);

            std::lock_guard<std::mutex> lock(mu);
            auto it = txs.find(ref);
            if (it != txs.end()) {
                res.status = (it->second.status == "DECLINED") ? 402 : 200;
                res.set_content(nlohmann::json{
                    {"acquirer_ref", ref},
                    {"status", it->second.status},
                    {"captured_minor", it->second.captured_minor},
                    {"idempotent_replay", true}
                }.dump(), "application/json");
                return;
            }

            if (tok == "tok_decline") {
                txs[ref] = MockTx{ref, amt, 0, 0, ccy, cm, "DECLINED", feeBps};
                res.status = 402;
                res.set_content(nlohmann::json{
                    {"acquirer_ref", ref},
                    {"status", "DECLINED"},
                    {"decline_code", "card_declined"},
                    {"decline_message", "Card declined by mock acquirer"}
                }.dump(), "application/json");
                return;
            }

            bool isAuto = (cm == "AUTOMATIC");
            std::string st = isAuto ? "CAPTURED" : "APPROVED";
            int64_t cap = isAuto ? amt : 0;
            txs[ref] = MockTx{ref, amt, cap, 0, ccy, cm, st, feeBps};
            res.status = 200;
            res.set_content(nlohmann::json{
                {"acquirer_ref", ref},
                {"status", st},
                {"amount_minor", amt},
                {"captured_minor", cap},
                {"currency", ccy},
                {"capture_method", cm},
                {"charge_count", 1}
            }.dump(), "application/json");
        });

        srv.Post("/sim/capture", [this](const httplib::Request& req, httplib::Response& res) {
            ++captureCalls;
            auto j = nlohmann::json::parse(req.body);
            std::string ref = j.at("acquirer_ref").get<std::string>();
            std::optional<int64_t> reqAmt;
            if (j.contains("amount_minor") && !j["amount_minor"].is_null()) {
                reqAmt = j["amount_minor"].get<int64_t>();
            }

            std::lock_guard<std::mutex> lock(mu);
            auto it = txs.find(ref);
            if (it == txs.end()) {
                res.status = 404;
                res.set_content(R"({"error":"not_found","message":"Transaction not found"})", "application/json");
                return;
            }
            if (it->second.status == "CAPTURED") {
                if (reqAmt.has_value() && *reqAmt != it->second.captured_minor) {
                    res.status = 409;
                    res.set_content(R"({"error":"capture_amount_mismatch","message":"Already captured"})", "application/json");
                    return;
                }
                res.status = 200;
                res.set_content(nlohmann::json{
                    {"acquirer_ref", ref},
                    {"status", "CAPTURED"},
                    {"captured_minor", it->second.captured_minor},
                    {"idempotent_replay", true}
                }.dump(), "application/json");
                return;
            }
            if (it->second.status != "APPROVED") {
                res.status = 409;
                res.set_content(R"({"error":"invalid_state","message":"Invalid state for capture"})", "application/json");
                return;
            }
            int64_t target = reqAmt.value_or(it->second.amount_minor);
            if (target <= 0 || target > it->second.amount_minor) {
                res.status = 422;
                res.set_content(R"({"error":"amount_exceeds_limit","message":"Exceeds auth"})", "application/json");
                return;
            }
            it->second.status = "CAPTURED";
            it->second.captured_minor = target;
            res.status = 200;
            res.set_content(nlohmann::json{
                {"acquirer_ref", ref},
                {"status", "CAPTURED"},
                {"captured_minor", target},
                {"idempotent_replay", false}
            }.dump(), "application/json");
        });

        srv.Post("/sim/void", [this](const httplib::Request& req, httplib::Response& res) {
            auto j = nlohmann::json::parse(req.body);
            std::string ref = j.at("acquirer_ref").get<std::string>();
            std::lock_guard<std::mutex> lock(mu);
            auto it = txs.find(ref);
            if (it == txs.end()) {
                res.status = 404;
                res.set_content(R"({"error":"not_found","message":"Not found"})", "application/json");
                return;
            }
            if (it->second.status == "VOIDED") {
                res.status = 200;
                res.set_content(nlohmann::json{{"acquirer_ref", ref}, {"status", "VOIDED"}}.dump(), "application/json");
                return;
            }
            if (it->second.status != "APPROVED") {
                res.status = 409;
                res.set_content(R"({"error":"invalid_state","message":"Cannot void"})", "application/json");
                return;
            }
            it->second.status = "VOIDED";
            res.status = 200;
            res.set_content(nlohmann::json{{"acquirer_ref", ref}, {"status", "VOIDED"}}.dump(), "application/json");
        });

        srv.Post("/sim/refund", [this](const httplib::Request& req, httplib::Response& res) {
            ++refundCalls;
            auto j = nlohmann::json::parse(req.body);
            std::string ref = j.at("acquirer_ref").get<std::string>();
            std::string rfRef = j.value("refund_ref", "");
            int64_t amt = j.at("amount_minor").get<int64_t>();
            std::string tok = j.value("payment_token", "tok_approve");

            std::lock_guard<std::mutex> lock(mu);
            auto it = txs.find(ref);
            if (it == txs.end()) {
                res.status = 404;
                res.set_content(R"({"error":"not_found","message":"Not found"})", "application/json");
                return;
            }
            if (!rfRef.empty() && refundResults.count(rfRef)) {
                res.status = 200;
                res.set_content(nlohmann::json{
                    {"acquirer_ref", ref},
                    {"refund_ref", rfRef},
                    {"status", "SUCCEEDED"},
                    {"amount_minor", amt}
                }.dump(), "application/json");
                return;
            }
            if (it->second.status != "CAPTURED") {
                res.status = 409;
                res.set_content(R"({"error":"invalid_state","message":"Cannot refund"})", "application/json");
                return;
            }
            if (tok == "tok_decline") {
                res.status = 402;
                res.set_content(R"({"error":"card_declined","decline_code":"refund_declined","message":"Declined"})", "application/json");
                return;
            }
            if (it->second.refunded_minor + amt > it->second.captured_minor) {
                res.status = 422;
                res.set_content(R"({"error":"amount_exceeds_limit","message":"Refund limit exceeded"})", "application/json");
                return;
            }
            it->second.refunded_minor += amt;
            if (!rfRef.empty()) refundResults[rfRef] = 200;
            res.status = 200;
            res.set_content(nlohmann::json{
                {"acquirer_ref", ref},
                {"refund_ref", rfRef},
                {"status", "SUCCEEDED"},
                {"amount_minor", amt}
            }.dump(), "application/json");
        });
    }
};

struct ServerHandle {
    httplib::Server server;
    int port = 0;
    std::thread thread;

    void start(const char* name) {
        port = server.bind_to_any_port("127.0.0.1");
        PS_CHECK(port > 0);
        thread = std::thread([this, name]() {
            server.listen_after_bind();
            (void)name;
        });
        // Wait until listening
        for (int i = 0; i < 50; ++i) {
            httplib::Client cli("127.0.0.1", port);
            if (auto r = cli.Get("/healthz")) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    ~ServerHandle() {
        server.stop();
        if (thread.joinable()) thread.join();
    }
};

std::string getTestDatabaseUrl() {
    const char* envUrl = std::getenv("TEST_DATABASE_URL");
    if (envUrl && *envUrl) return std::string(envUrl);
    return "postgresql://paystream:paystream@127.0.0.1:5432/paystream_test";
}

void resetTestTables(db::PgPool& pool) {
    auto conn = pool.acquire();
    conn.exec(
        "TRUNCATE TABLE "
        "    recon_breaks, recon_runs, settlement_items, settlements, "
        "    webhook_deliveries, webhook_endpoints, outbox_events, "
        "    ledger_entries, ledger_txns, idempotency_keys, refunds, payment_events, payments "
        "RESTART IDENTITY CASCADE"
    );
}

} // namespace

int main() {
#if defined(_WIN32)
    WSADATA wsaData{};
    PS_CHECK(WSAStartup(MAKEWORD(2, 2), &wsaData) == 0);
#endif

    common::Config cfg;
    cfg.database_url = getTestDatabaseUrl();
    cfg.db_pool_size = 32;
    cfg.db_connect_timeout_ms = 5000;
    cfg.migrations_dir = common::Config::resolveMigrationsDir("");
    cfg.apply_optimized_indexes = true;
    cfg.apply_dev_seed = true;

    common::Logger logger("paystream-core-integration-test", true);
    common::MetricsRegistry metrics;

    db::PgPool pool(cfg.database_url, cfg.db_pool_size, cfg.db_connect_timeout_ms);
    PS_CHECK(pool.ping());

    // 1. Run V001..V005 migrations cleanly and verify idempotency
    db::MigrationRunner::run(pool, cfg.migrations_dir, true, true);
    auto secondRun = db::MigrationRunner::run(pool, cfg.migrations_dir, true, true);
    PS_CHECK(secondRun.empty());
    resetTestTables(pool);
    std::cout << "[PASS] Migrations V001..V005 applied & idempotent\n";

    // Start mock simulator
    ServerHandle simHandle;
    MockSimulator mockSim;
    mockSim.attach(simHandle.server);
    simHandle.server.Get("/healthz", [](const httplib::Request&, httplib::Response& res) {
        res.status = 200;
        res.set_content(R"({"status":"ok"})", "application/json");
    });
    simHandle.start("mock_sim");

    cfg.acquirer_base_url = "http://127.0.0.1:" + std::to_string(simHandle.port);
    cfg.acquirer_max_concurrent = 100;
    cfg.acquirer_bulkhead_wait_ms = 2000;

    acquirer::AcquirerClient acquirer(cfg, &metrics, &logger);
    ledger::LedgerService ledgerService;
    ledger::LedgerRepository ledgerRepo;
    payment::PaymentRepository paymentRepo;
    payment::PaymentService paymentService(pool, acquirer, ledgerService, ledgerRepo, paymentRepo, cfg, &metrics, &logger);
    payment::PaymentHandlers handlers(paymentService, pool, cfg, metrics, logger);

    ServerHandle coreHandle;
    coreHandle.server.new_task_queue = [] { return new httplib::ThreadPool(64); };
    handlers.registerRoutes(coreHandle.server);
    coreHandle.start("core_api");

    auto makeClient = [&]() {
        auto cli = std::make_unique<httplib::Client>("127.0.0.1", coreHandle.port);
        cli->set_connection_timeout(2, 0);
        cli->set_read_timeout(5, 0);
        return cli;
    };

    // 2. Auth lookup + healthz/readyz/metrics
    {
        auto cli = makeClient();
        auto hz = cli->Get("/healthz");
        PS_CHECK(hz && hz->status == 200);
        auto rz = cli->Get("/readyz");
        PS_CHECK(rz && rz->status == 200);
        auto lk = cli->Get("/internal/v1/auth/keys/lookup?prefix=sk_test_m01");
        PS_CHECK(lk && lk->status == 200);
        auto lkJson = nlohmann::json::parse(lk->body);
        PS_CHECK(lkJson["merchant_id"] == kMerchant1Id);
        PS_CHECK(lkJson["fee_bps"] == 200);
        auto lk404 = cli->Get("/internal/v1/auth/keys/lookup?prefix=sk_test_unknown");
        PS_CHECK(lk404 && lk404->status == 404);
        std::cout << "[PASS] Health & Auth Lookup\n";
    }

    // 3. AUTOMATIC capture + Ledger + Events + List Keyset + Decline 402
    {
        auto cli = makeClient();
        httplib::Headers h = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_auto_1"},
            {"X-Idempotency-Key", "idem_auto_1"}
        };
        auto r1 = cli->Post("/internal/v1/payments", h,
                            R"({"order_reference":"ord_auto_1","amount_minor":100000,"currency":"INR","capture_method":"AUTOMATIC","payment_token":"tok_approve"})",
                            "application/json");
        PS_CHECK(r1 && r1->status == 201);
        auto p1 = nlohmann::json::parse(r1->body);
        PS_CHECK(p1["status"] == "CAPTURED");
        PS_CHECK(p1["captured_minor"] == 100000);
        std::string pid = p1["id"];

        auto evRes = cli->Get(("/internal/v1/payments/" + pid + "/events").c_str(), h);
        PS_CHECK(evRes && evRes->status == 200);
        auto evs = nlohmann::json::parse(evRes->body);
        PS_CHECK(evs.size() == 3); // null->PENDING_ACQUIRER, PENDING_ACQUIRER->AUTHORIZED, AUTHORIZED->CAPTURED

        auto ledRes = cli->Get(("/internal/v1/payments/" + pid + "/ledger").c_str(), h);
        PS_CHECK(ledRes && ledRes->status == 200);
        auto txns = nlohmann::json::parse(ledRes->body);
        PS_CHECK(txns.size() == 1);
        PS_CHECK(txns[0]["kind"] == "CAPTURE");
        PS_CHECK(txns[0]["entries"].size() == 3);
        int64_t feeEntry = 0;
        for (const auto& e : txns[0]["entries"]) {
            if (e["account_type"] == "REVENUE") feeEntry = e["amount_minor"];
        }
        PS_CHECK(feeEntry == 2000);

        // Decline 402
        httplib::Headers hDec = {
            {"X-Merchant-Id", kMerchant2Id},
            {"X-Request-Id", "req_dec_1"},
            {"X-Idempotency-Key", "idem_dec_1"}
        };
        auto rDec = cli->Post("/internal/v1/payments", hDec,
                              R"({"order_reference":"ord_dec_1","amount_minor":5000,"currency":"USD","capture_method":"MANUAL","payment_token":"tok_decline"})",
                              "application/json");
        PS_CHECK(rDec && rDec->status == 402);
        auto errJ = nlohmann::json::parse(rDec->body);
        PS_CHECK(errJ["error"]["code"] == "card_declined");

        // Bad UUID & bad cursor -> 400 validation_failed
        auto badUuid = cli->Get("/internal/v1/payments/not-a-uuid", h);
        PS_CHECK(badUuid && badUuid->status == 400);
        auto badCursor = cli->Get("/internal/v1/payments?cursor=bad!!!", h);
        PS_CHECK(badCursor && badCursor->status == 400);

        // MANUAL create + void
        httplib::Headers hVoidInit = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_void_init"},
            {"X-Idempotency-Key", "idem_void_init"}
        };
        auto rAuth = cli->Post("/internal/v1/payments", hVoidInit,
                               R"({"order_reference":"ord_void_1","amount_minor":1200,"currency":"INR","capture_method":"MANUAL","payment_token":"tok_approve"})",
                               "application/json");
        PS_CHECK(rAuth && rAuth->status == 201);
        std::string voidPid = nlohmann::json::parse(rAuth->body)["id"];
        httplib::Headers hVoidExec = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_void_exec"},
            {"X-Idempotency-Key", "idem_void_exec"}
        };
        auto rVoid = cli->Post(("/internal/v1/payments/" + voidPid + "/void").c_str(), hVoidExec, "", "application/json");
        PS_CHECK(rVoid && rVoid->status == 200);
        PS_CHECK(nlohmann::json::parse(rVoid->body)["status"] == "VOIDED");

        // Keyset cursor pagination (Merchant 1 now has 2 payments: p1 and voidPid)
        auto page1 = cli->Get("/internal/v1/payments?limit=1", h);
        PS_CHECK(page1 && page1->status == 200);
        auto p1Json = nlohmann::json::parse(page1->body);
        PS_CHECK(p1Json["data"].size() == 1);
        PS_CHECK(p1Json["has_more"] == true);
        std::string cur = p1Json["next_cursor"];
        auto page2 = cli->Get(("/internal/v1/payments?limit=1&cursor=" + cur).c_str(), h);
        PS_CHECK(page2 && page2->status == 200);
        auto p2Json = nlohmann::json::parse(page2->body);
        PS_CHECK(p2Json["data"].size() == 1);
        PS_CHECK(p2Json["data"][0]["id"] != p1Json["data"][0]["id"]);
        PS_CHECK(p2Json["has_more"] == false);

        // BENCH_BASELINE_OFFSET toggle verification
        {
            common::Config offsetCfg = cfg;
            offsetCfg.bench_baseline_offset = true;
            payment::PaymentService offsetSvc(pool, acquirer, ledgerService, ledgerRepo, paymentRepo, offsetCfg, &metrics, &logger);
            auto offRes = offsetSvc.listPayments(kMerchant1Id, std::nullopt, 1, std::nullopt, 1);
            PS_CHECK(offRes.data.size() == 1);
            PS_CHECK(offRes.data[0].id == p2Json["data"][0]["id"].get<std::string>());
        }

        // Verify fee_bps=250 passed to mock simulator for Merchant 2
        {
            httplib::Headers hM2 = {
                {"X-Merchant-Id", kMerchant2Id},
                {"X-Request-Id", "req_m2_fee"},
                {"X-Idempotency-Key", "idem_m2_fee"}
            };
            auto rM2 = cli->Post("/internal/v1/payments", hM2,
                                 R"({"order_reference":"ord_m2_fee","amount_minor":10000,"currency":"USD","capture_method":"AUTOMATIC","payment_token":"tok_approve"})",
                                 "application/json");
            PS_CHECK(rM2 && rM2->status == 201);
            auto m2Json = nlohmann::json::parse(rM2->body);
            std::string acqRefM2 = m2Json["acquirer_ref"];
            std::lock_guard<std::mutex> lock(mockSim.mu);
            PS_CHECK(mockSim.txs.at(acqRefM2).fee_bps == 250);
        }

        std::cout << "[PASS] AUTOMATIC capture, void, keyset cursor, offset toggle, fee_bps, ledger, events, decline 402 & validation\n";
    }

    // 4. 50 Concurrent Captures on 1 AUTHORIZED payment -> 1x 200 + 49x 409 invalid_state_transition
    {
        auto cli = makeClient();
        httplib::Headers hCreate = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_race_cap_init"},
            {"X-Idempotency-Key", "idem_race_cap_init"}
        };
        auto rCreate = cli->Post("/internal/v1/payments", hCreate,
                                 R"({"order_reference":"ord_cap_race","amount_minor":50000,"currency":"INR","capture_method":"MANUAL","payment_token":"tok_approve"})",
                                 "application/json");
        PS_CHECK(rCreate && rCreate->status == 201);
        std::string paymentId = nlohmann::json::parse(rCreate->body)["id"];

        std::atomic<int> count200{0};
        std::atomic<int> count409{0};
        std::atomic<int> other{0};
        std::vector<std::thread> threads;
        threads.reserve(50);

        for (int i = 0; i < 50; ++i) {
            threads.emplace_back([&, i]() {
                auto c = makeClient();
                httplib::Headers h = {
                    {"X-Merchant-Id", kMerchant1Id},
                    {"X-Request-Id", "req_cap_" + std::to_string(i)},
                    {"X-Idempotency-Key", "idem_cap_race_" + std::to_string(i)}
                };
                // Empty body tests CapturePaymentRequest omitted amount_minor defaulting to payment.amount_minor
                auto resp = c->Post(("/internal/v1/payments/" + paymentId + "/capture").c_str(), h, "", "application/json");
                if (resp && resp->status == 200) {
                    ++count200;
                } else if (resp && resp->status == 409) {
                    auto j = nlohmann::json::parse(resp->body);
                    PS_CHECK(j["error"]["code"] == "invalid_state_transition");
                    ++count409;
                } else {
                    ++other;
                }
            });
        }
        for (auto& t : threads) t.join();

        PS_CHECK(other == 0);
        PS_CHECK(count200 == 1);
        PS_CHECK(count409 == 49);

        auto conn = pool.acquire();
        auto cntRes = conn.execParams(
            "SELECT COUNT(*) FROM ledger_txns WHERE payment_id = $1::uuid AND kind = 'CAPTURE'",
            {paymentId}
        );
        PS_CHECK(cntRes.getInt64(0, 0) == 1);
        std::cout << "[PASS] 50 concurrent captures -> 1x 200, 49x 409, 1 CAPTURE ledger_txn\n";
    }

    // 5. 100 Concurrent 1-minor Refunds on 50-minor Capture -> 50x 201 + 50x 422, refunded_minor=50, status=REFUNDED
    {
        auto cli = makeClient();
        httplib::Headers hCreate = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_race_ref_init"},
            {"X-Idempotency-Key", "idem_race_ref_init"}
        };
        auto rCreate = cli->Post("/internal/v1/payments", hCreate,
                                 R"({"order_reference":"ord_ref_race","amount_minor":50,"currency":"INR","capture_method":"AUTOMATIC","payment_token":"tok_approve"})",
                                 "application/json");
        PS_CHECK(rCreate && rCreate->status == 201);
        std::string paymentId = nlohmann::json::parse(rCreate->body)["id"];

        std::atomic<int> count201{0};
        std::atomic<int> count422{0};
        std::atomic<int> other{0};
        std::vector<std::thread> threads;
        threads.reserve(100);

        for (int i = 0; i < 100; ++i) {
            threads.emplace_back([&, i]() {
                auto c = makeClient();
                httplib::Headers h = {
                    {"X-Merchant-Id", kMerchant1Id},
                    {"X-Request-Id", "req_ref_" + std::to_string(i)},
                    {"X-Idempotency-Key", "idem_ref_race_" + std::to_string(i)}
                };
                auto resp = c->Post(("/internal/v1/payments/" + paymentId + "/refunds").c_str(),
                                    h, R"({"amount_minor":1})", "application/json");
                if (resp && resp->status == 201) {
                    ++count201;
                } else if (resp && resp->status == 422) {
                    auto j = nlohmann::json::parse(resp->body);
                    PS_CHECK(j["error"]["code"] == "amount_exceeds_limit");
                    ++count422;
                } else {
                    ++other;
                }
            });
        }
        for (auto& t : threads) t.join();

        PS_CHECK(other == 0);
        PS_CHECK(count201 == 50);
        PS_CHECK(count422 == 50);

        auto getRes = cli->Get(("/internal/v1/payments/" + paymentId).c_str(), hCreate);
        PS_CHECK(getRes && getRes->status == 200);
        auto pj = nlohmann::json::parse(getRes->body);
        PS_CHECK(pj["refunded_minor"] == 50);
        PS_CHECK(pj["status"] == "REFUNDED");

        auto conn = pool.acquire();
        auto cntRes = conn.execParams(
            "SELECT COUNT(*) FROM ledger_txns WHERE payment_id = $1::uuid AND kind = 'REFUND'",
            {paymentId}
        );
        PS_CHECK(cntRes.getInt64(0, 0) == 50);
        std::cout << "[PASS] 100 concurrent 1-minor refunds -> 50x 201, 50x 422, refunded_minor=50, status=REFUNDED\n";
    }

    // 6. SQL Unbalanced Ledger Trigger Fails at COMMIT
    {
        auto conn = pool.acquire();
        db::DbTransaction tx(conn);
        std::string txnId = common::UuidV7::next();
        tx.execParams(
            "INSERT INTO ledger_txns (id, kind, idempotency_ref) VALUES ($1::uuid, 'CAPTURE', $2)",
            {txnId, "test_unbalanced:" + txnId}
        );
        auto accRes = tx.exec("SELECT id FROM ledger_accounts ORDER BY id ASC LIMIT 2");
        PS_CHECK(accRes.rows() == 2);
        std::string acc1 = accRes.getString(0, 0);
        std::string acc2 = accRes.getString(1, 0);

        tx.execParams(
            "INSERT INTO ledger_entries (txn_id, account_id, direction, amount_minor, currency) "
            "VALUES ($1::uuid, $2::bigint, 'D', 1000, 'INR')",
            {txnId, acc1}
        );
        tx.execParams(
            "INSERT INTO ledger_entries (txn_id, account_id, direction, amount_minor, currency) "
            "VALUES ($1::uuid, $2::bigint, 'C', 900, 'INR')",
            {txnId, acc2}
        );

        bool commitFailed = false;
        try {
            tx.commit();
        } catch (const db::DbSqlError& err) {
            commitFailed = true;
            std::string msg = err.what();
            PS_CHECK(msg.find("unbalanced") != std::string::npos);
        }
        PS_CHECK(commitFailed);
        std::cout << "[PASS] SQL unbalanced ledger trigger rejected COMMIT\n";
    }

    // 7. SQL Immutability Triggers on ledger_entries & payment_events
    {
        auto conn = pool.acquire();
        auto expectTriggerFail = [&](const char* sql) {
            bool threw = false;
            try {
                conn.exec(sql);
            } catch (const db::DbSqlError& err) {
                threw = true;
                std::string msg = err.what();
                PS_CHECK(msg.find("append-only") != std::string::npos);
            }
            PS_CHECK(threw);
        };

        expectTriggerFail("UPDATE ledger_entries SET amount_minor = 1 WHERE id = (SELECT id FROM ledger_entries LIMIT 1)");
        expectTriggerFail("DELETE FROM ledger_entries WHERE id = (SELECT id FROM ledger_entries LIMIT 1)");
        expectTriggerFail("UPDATE payment_events SET actor = 'HACK' WHERE id = (SELECT id FROM payment_events LIMIT 1)");
        expectTriggerFail("DELETE FROM payment_events WHERE id = (SELECT id FROM payment_events LIMIT 1)");
        std::cout << "[PASS] SQL immutability triggers rejected UPDATE/DELETE on ledger_entries & payment_events\n";
    }

    // 8. Global Ledger Imbalance == 0
    {
        auto conn = pool.acquire();
        auto imbalances = ledgerRepo.getImbalanceByCurrency(conn);
        PS_CHECK(!imbalances.empty());
        for (const auto& [ccy, imb] : imbalances) {
            PS_CHECK(imb == 0);
        }
        std::cout << "[PASS] Global ledger imbalance == 0 across all currencies\n";
    }

    std::cout << "ALL PHASE 1-2 INTEGRATION TESTS PASSED\n";
    return 0;
}
