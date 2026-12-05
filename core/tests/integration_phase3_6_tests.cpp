#include "acquirer/AcquirerClient.hpp"
#include "common/Config.hpp"
#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "common/UuidV7.hpp"
#include "db/DbTransaction.hpp"
#include "db/MigrationRunner.hpp"
#include "db/PgPool.hpp"
#include "ledger/LedgerRepository.hpp"
#include "ledger/LedgerService.hpp"
#include "outbox/HmacSigner.hpp"
#include "outbox/OutboxRepository.hpp"
#include "outbox/WebhookHandlers.hpp"
#include "outbox/WebhookRepository.hpp"
#include "payment/PaymentHandlers.hpp"
#include "payment/PaymentRepository.hpp"
#include "payment/PaymentService.hpp"
#include "reconciliation/ReconciliationHandlers.hpp"
#include "reconciliation/ReconciliationService.hpp"
#include "settlement/SettlementHandlers.hpp"
#include "settlement/SettlementService.hpp"
#include "worker/AuthExpirationJob.hpp"
#include "worker/LedgerBalanceAuditJob.hpp"
#include "worker/OutboxRelayJob.hpp"
#include "worker/PendingAcquirerInquiryJob.hpp"
#include "worker/WebhookDispatcherJob.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <httplib.h>
#include <iostream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#endif

#define PS_CHECK(cond)                                                                             \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond "\n";    \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

using namespace paystream;

namespace {

constexpr const char* kMerchant1Id = "01900000-0000-7000-8000-000000000001";

struct MockTx {
    std::string acquirer_ref;
    int64_t amount_minor = 0;
    int64_t captured_minor = 0;
    std::string currency;
    std::string capture_method;
    std::string status; // APPROVED, CAPTURED, DECLINED
    int charge_count = 0;
};

struct MockSim {
    std::mutex mu;
    std::unordered_map<std::string, MockTx> txs;
    std::unordered_map<std::string, std::string> csvByDate;
    std::atomic<int> authorizeCalls{0};
    std::atomic<bool> force500{false};

    void attach(httplib::Server& srv) {
        srv.Get("/healthz", [](const httplib::Request&, httplib::Response& res) {
            res.status = 200;
            res.set_content(R"({"status":"ok"})", "application/json");
        });

        srv.Post("/sim/authorize", [this](const httplib::Request& req, httplib::Response& res) {
            ++authorizeCalls;
            if (force500.load()) {
                res.status = 500;
                res.set_content(R"({"error":"acquirer_internal_error","message":"Injected 500"})", "application/json");
                return;
            }
            auto j = nlohmann::json::parse(req.body);
            std::string ref = j.at("acquirer_ref").get<std::string>();
            int64_t amt = j.at("amount_minor").get<int64_t>();
            std::string ccy = j.at("currency").get<std::string>();
            std::string tok = j.at("payment_token").get<std::string>();
            std::string cm = j.value("capture_method", "MANUAL");

            {
                std::lock_guard<std::mutex> lock(mu);
                auto it = txs.find(ref);
                if (it != txs.end()) {
                    res.status = (it->second.status == "DECLINED") ? 402 : 200;
                    res.set_content(nlohmann::json{
                        {"acquirer_ref", ref},
                        {"status", it->second.status},
                        {"captured_minor", it->second.captured_minor},
                        {"charge_count", it->second.charge_count}
                    }.dump(), "application/json");
                    return;
                }
            }

            if (tok == "tok_decline") {
                std::lock_guard<std::mutex> lock(mu);
                txs[ref] = MockTx{ref, amt, 0, ccy, cm, "DECLINED", 0};
                res.status = 402;
                res.set_content(R"({"status":"DECLINED","decline_code":"card_declined","decline_message":"Declined"})", "application/json");
                return;
            }

            bool isAuto = (cm == "AUTOMATIC");
            std::string st = isAuto ? "CAPTURED" : "APPROVED";
            int64_t cap = isAuto ? amt : 0;

            {
                std::lock_guard<std::mutex> lock(mu);
                txs[ref] = MockTx{ref, amt, cap, ccy, cm, st, 1};
            }

            if (tok == "tok_timeout_after") {
                // Simulate read timeout on client (client read timeout = 400ms in test)
                std::this_thread::sleep_for(std::chrono::milliseconds(800));
                res.status = 504;
                return;
            }

            res.status = 200;
            res.set_content(nlohmann::json{
                {"acquirer_ref", ref},
                {"status", st},
                {"captured_minor", cap},
                {"charge_count", 1}
            }.dump(), "application/json");
        });

        srv.Post("/sim/capture", [this](const httplib::Request& req, httplib::Response& res) {
            auto j = nlohmann::json::parse(req.body);
            std::string ref = j.at("acquirer_ref").get<std::string>();
            std::lock_guard<std::mutex> lock(mu);
            auto it = txs.find(ref);
            if (it == txs.end()) {
                res.status = 404;
                res.set_content(R"({"error":"not_found"})", "application/json");
                return;
            }
            if (it->second.status != "APPROVED") {
                res.status = 409;
                res.set_content(R"({"error":"invalid_state"})", "application/json");
                return;
            }
            int64_t cap = j.contains("amount_minor") && !j["amount_minor"].is_null()
                              ? j["amount_minor"].get<int64_t>()
                              : it->second.amount_minor;
            it->second.status = "CAPTURED";
            it->second.captured_minor = cap;
            res.status = 200;
            res.set_content(nlohmann::json{{"acquirer_ref", ref}, {"status", "CAPTURED"}, {"captured_minor", cap}}.dump(), "application/json");
        });

        srv.Post("/sim/void", [this](const httplib::Request& req, httplib::Response& res) {
            auto j = nlohmann::json::parse(req.body);
            std::string ref = j.at("acquirer_ref").get<std::string>();
            std::lock_guard<std::mutex> lock(mu);
            auto it = txs.find(ref);
            if (it == txs.end() || it->second.status != "APPROVED") {
                res.status = 409;
                res.set_content(R"({"error":"invalid_state"})", "application/json");
                return;
            }
            it->second.status = "VOIDED";
            res.status = 200;
            res.set_content(nlohmann::json{{"acquirer_ref", ref}, {"status", "VOIDED"}}.dump(), "application/json");
        });

        srv.Post("/sim/refund", [this](const httplib::Request& req, httplib::Response& res) {
            auto j = nlohmann::json::parse(req.body);
            std::string ref = j.at("acquirer_ref").get<std::string>();
            int64_t amt = j.at("amount_minor").get<int64_t>();
            std::lock_guard<std::mutex> lock(mu);
            auto it = txs.find(ref);
            if (it == txs.end() || it->second.status != "CAPTURED") {
                res.status = 409;
                res.set_content(R"({"error":"invalid_state"})", "application/json");
                return;
            }
            res.status = 200;
            res.set_content(nlohmann::json{{"acquirer_ref", ref}, {"status", "SUCCEEDED"}, {"amount_minor", amt}}.dump(), "application/json");
        });

        srv.Get(R"(/sim/authorizations/([^/]+))", [this](const httplib::Request& req, httplib::Response& res) {
            std::string ref = req.matches[1].str();
            std::lock_guard<std::mutex> lock(mu);
            auto it = txs.find(ref);
            if (it == txs.end()) {
                res.status = 200;
                res.set_content(nlohmann::json{{"acquirer_ref", ref}, {"status", "NOT_FOUND"}, {"charge_count", 0}}.dump(), "application/json");
                return;
            }
            res.status = 200;
            res.set_content(nlohmann::json{
                {"acquirer_ref", ref},
                {"status", it->second.status},
                {"captured_minor", it->second.captured_minor},
                {"charge_count", it->second.charge_count}
            }.dump(), "application/json");
        });

        srv.Get(R"(/sim/settlements/([0-9]{4}-[0-9]{2}-[0-9]{2})\.csv)", [this](const httplib::Request& req, httplib::Response& res) {
            std::string date = req.matches[1].str();
            std::lock_guard<std::mutex> lock(mu);
            auto it = csvByDate.find(date);
            std::string body = (it != csvByDate.end())
                                   ? it->second
                                   : "acquirer_ref,type,amount_minor,currency,fee_minor,settled_at\n";
            res.status = 200;
            res.set_content(body, "text/csv; charset=utf-8");
        });
    }
};

struct ServerHandle {
    httplib::Server server;
    int port = 0;
    std::thread thread;

    void start() {
        port = server.bind_to_any_port("127.0.0.1");
        PS_CHECK(port > 0);
        thread = std::thread([this]() {
            server.listen_after_bind();
        });
        for (int i = 0; i < 50; ++i) {
            httplib::Client cli("127.0.0.1", port);
            if (cli.Get("/healthz")) break;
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
    cfg.acquirer_connect_timeout_ms = 500;
    cfg.acquirer_read_timeout_ms = 400;
    cfg.webhook_timeout_ms = 1000;
    cfg.webhook_retry_delays_ms = "50,50,50,50,50";
    cfg.webhook_allow_hosts = "localhost"; // 127.0.0.1 and 169.254.169.254 remain blocked!

    common::Logger logger("paystream-core-phase3-6-test", true);
    common::MetricsRegistry metrics;

    db::PgPool pool(cfg.database_url, cfg.db_pool_size, cfg.db_connect_timeout_ms);
    PS_CHECK(pool.ping());
    db::MigrationRunner::run(pool, cfg.migrations_dir, true, true);
    resetTestTables(pool);

    ServerHandle simHandle;
    MockSim mockSim;
    mockSim.attach(simHandle.server);
    simHandle.start();
    cfg.acquirer_base_url = "http://127.0.0.1:" + std::to_string(simHandle.port);

    acquirer::AcquirerClient acquirer(cfg, &metrics, &logger);
    ledger::LedgerService ledgerService;
    ledger::LedgerRepository ledgerRepo;
    payment::PaymentRepository paymentRepo;
    payment::PaymentService paymentService(pool, acquirer, ledgerService, ledgerRepo, paymentRepo, cfg, &metrics, &logger);
    payment::PaymentHandlers paymentHandlers(paymentService, pool, cfg, metrics, logger);

    outbox::OutboxRepository outboxRepo;
    outbox::WebhookRepository webhookRepo;
    outbox::WebhookHandlers webhookHandlers(webhookRepo, pool, logger);

    settlement::SettlementService settlementService(pool, ledgerService);
    settlement::SettlementHandlers settlementHandlers(settlementService, logger);

    reconciliation::ReconciliationService reconService(pool, ledgerService, cfg, &metrics, &logger);
    reconciliation::ReconciliationHandlers reconHandlers(reconService, logger);

    ServerHandle coreHandle;
    coreHandle.server.new_task_queue = [] { return new httplib::ThreadPool(64); };
    paymentHandlers.registerRoutes(coreHandle.server);
    webhookHandlers.registerRoutes(coreHandle.server);
    settlementHandlers.registerRoutes(coreHandle.server);
    reconHandlers.registerRoutes(coreHandle.server);
    coreHandle.start();

    auto makeClient = [&]() {
        auto cli = std::make_unique<httplib::Client>("127.0.0.1", coreHandle.port);
        cli->set_connection_timeout(2, 0);
        cli->set_read_timeout(5, 0);
        return cli;
    };

    // =========================================================================
    // 1. Tier-2 Durable Postgres Idempotency (Parallel, Mismatch 422, Stale IN_PROGRESS, Error Matrix)
    // =========================================================================
    {
        mockSim.authorizeCalls = 0;
        std::atomic<int> cnt201{0};
        std::atomic<int> cnt409{0};
        std::atomic<int> other{0};
        std::mutex idMu;
        std::set<std::string> seenIds;

        std::vector<std::thread> threads;
        for (int i = 0; i < 20; ++i) {
            threads.emplace_back([&]() {
                auto cli = makeClient();
                httplib::Headers h = {
                    {"X-Merchant-Id", kMerchant1Id},
                    {"X-Request-Id", "req_idem_storm"},
                    {"X-Idempotency-Key", "idem_storm_key_1"},
                    {"X-Request-Hash", std::string(64, 'a')}
                };
                auto r = cli->Post("/internal/v1/payments", h,
                                   R"({"order_reference":"ord_idem_1","amount_minor":10000,"currency":"INR","capture_method":"MANUAL","payment_token":"tok_approve"})",
                                   "application/json");
                if (r && r->status == 201) {
                    ++cnt201;
                    auto j = nlohmann::json::parse(r->body);
                    std::lock_guard<std::mutex> lock(idMu);
                    seenIds.insert(j["id"].get<std::string>());
                } else if (r && r->status == 409) {
                    auto j = nlohmann::json::parse(r->body);
                    PS_CHECK(j["error"]["code"] == "idempotency_in_progress");
                    PS_CHECK(r->has_header("Retry-After"));
                    ++cnt409;
                } else {
                    ++other;
                }
            });
        }
        for (auto& t : threads) t.join();
        PS_CHECK(other == 0);
        PS_CHECK(cnt201 >= 1 && (cnt201 + cnt409) == 20);
        PS_CHECK(seenIds.size() == 1);
        PS_CHECK(mockSim.authorizeCalls.load() == 1);

        // Replay returns 201 + X-Idempotent-Replay: true
        auto cli = makeClient();
        httplib::Headers hReplay = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_idem_replay"},
            {"X-Idempotency-Key", "idem_storm_key_1"},
            {"X-Request-Hash", std::string(64, 'a')}
        };
        auto rRep = cli->Post("/internal/v1/payments", hReplay,
                              R"({"order_reference":"ord_idem_1","amount_minor":10000,"currency":"INR","capture_method":"MANUAL","payment_token":"tok_approve"})",
                              "application/json");
        PS_CHECK(rRep && rRep->status == 201);
        PS_CHECK(rRep->get_header_value("X-Idempotent-Replay") == "true");
        PS_CHECK(mockSim.authorizeCalls.load() == 1);

        // Payload mismatch -> 422 idempotency_key_reuse
        httplib::Headers hMismatch = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_idem_mismatch"},
            {"X-Idempotency-Key", "idem_storm_key_1"},
            {"X-Request-Hash", std::string(64, 'b')}
        };
        auto rMis = cli->Post("/internal/v1/payments", hMismatch,
                              R"({"order_reference":"ord_idem_1","amount_minor":20000,"currency":"INR","capture_method":"MANUAL","payment_token":"tok_approve"})",
                              "application/json");
        PS_CHECK(rMis && rMis->status == 422);
        PS_CHECK(nlohmann::json::parse(rMis->body)["error"]["code"] == "idempotency_key_reuse");

        // Error matrix: 503 deletes idempotency_keys so retry succeeds
        mockSim.force500 = true;
        httplib::Headers hRetry = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_503_first"},
            {"X-Idempotency-Key", "idem_retry_after_503"}
        };
        auto r503 = cli->Post("/internal/v1/payments", hRetry,
                              R"({"order_reference":"ord_503","amount_minor":4000,"currency":"INR","capture_method":"MANUAL","payment_token":"tok_approve"})",
                              "application/json");
        PS_CHECK(r503 && r503->status == 503);
        mockSim.force500 = false;
        auto rOkAfter503 = cli->Post("/internal/v1/payments", hRetry,
                                     R"({"order_reference":"ord_503","amount_minor":4000,"currency":"INR","capture_method":"MANUAL","payment_token":"tok_approve"})",
                                     "application/json");
        PS_CHECK(rOkAfter503 && rOkAfter503->status == 201);

        // 402 card_declined persists COMPLETED 402 and replays without calling acquirer again
        int callsBefore402 = mockSim.authorizeCalls.load();
        httplib::Headers h402 = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_402"},
            {"X-Idempotency-Key", "idem_402_key"}
        };
        auto r402a = cli->Post("/internal/v1/payments", h402,
                               R"({"order_reference":"ord_402","amount_minor":3000,"currency":"INR","capture_method":"MANUAL","payment_token":"tok_decline"})",
                               "application/json");
        PS_CHECK(r402a && r402a->status == 402);
        PS_CHECK(mockSim.authorizeCalls.load() == callsBefore402 + 1);
        auto r402b = cli->Post("/internal/v1/payments", h402,
                               R"({"order_reference":"ord_402","amount_minor":3000,"currency":"INR","capture_method":"MANUAL","payment_token":"tok_decline"})",
                               "application/json");
        PS_CHECK(r402b && r402b->status == 402);
        PS_CHECK(r402b->get_header_value("X-Idempotent-Replay") == "true");
        PS_CHECK(mockSim.authorizeCalls.load() == callsBefore402 + 1);

        std::cout << "[PASS] Tier-2 durable Postgres idempotency & unified error matrix\n";
    }

    // =========================================================================
    // 2. PendingAcquirerInquiryJob (MANUAL & AUTOMATIC)
    // =========================================================================
    {
        auto cli = makeClient();
        httplib::Headers hMan = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_to_man"},
            {"X-Idempotency-Key", "idem_to_man"}
        };
        auto rMan = cli->Post("/internal/v1/payments", hMan,
                              R"({"order_reference":"ord_to_man","amount_minor":25000,"currency":"INR","capture_method":"MANUAL","payment_token":"tok_timeout_after"})",
                              "application/json");
        PS_CHECK(rMan && rMan->status == 202);
        auto manJ = nlohmann::json::parse(rMan->body);
        PS_CHECK(manJ["status"] == "PENDING_ACQUIRER");
        std::string manPid = manJ["id"];
        std::string manAcq = manJ["acquirer_ref"];

        httplib::Headers hAuto = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_to_auto"},
            {"X-Idempotency-Key", "idem_to_auto"}
        };
        auto rAuto = cli->Post("/internal/v1/payments", hAuto,
                               R"({"order_reference":"ord_to_auto","amount_minor":50000,"currency":"INR","capture_method":"AUTOMATIC","payment_token":"tok_timeout_after"})",
                               "application/json");
        PS_CHECK(rAuto && rAuto->status == 202);
        auto autoJ = nlohmann::json::parse(rAuto->body);
        PS_CHECK(autoJ["status"] == "PENDING_ACQUIRER");
        std::string autoPid = autoJ["id"];
        std::string autoAcq = autoJ["acquirer_ref"];

        {
            auto conn = pool.acquire();
            db::DbTransaction tx(conn);
            domain::CreatePaymentRequest freshReq;
            freshReq.order_reference = "ord_inflight_guard";
            freshReq.amount_minor = 1234;
            freshReq.currency = "INR";
            freshReq.capture_method = domain::CaptureMethod::MANUAL;
            freshReq.payment_token = "tok_approve";
            std::string freshPid = common::UuidV7::next();
            std::string freshAcq = "acq_" + common::UuidV7::next();
            paymentRepo.insertPendingPayment(tx, freshPid, kMerchant1Id, freshReq, freshAcq);
            tx.commit();

            // Must NOT claim newly inserted PENDING_ACQUIRER payment before 15s grace window
            worker::PendingAcquirerInquiryJob guardJob(pool, acquirer, ledgerService, paymentRepo, &metrics, &logger);
            {
                auto conn2 = pool.acquire();
                // Push manPid/autoPid back to future temporarily so only freshPid could match if unguarded
                conn2.execParams(
                    "UPDATE payments SET next_inquiry_at = now() + interval '1 hour' WHERE id IN ($1::uuid, $2::uuid)",
                    {manPid, autoPid}
                );
            }
            PS_CHECK(guardJob.runOnce() == 0);

            // Simulate schedulePendingInquiry + expired next_inquiry_at -> MUST claim now
            {
                auto conn2 = pool.acquire();
                conn2.execParams("DELETE FROM payments WHERE id = $1::uuid", {freshPid});
                conn2.execParams(
                    "UPDATE payments SET next_inquiry_at = now() - interval '1 second' WHERE id IN ($1::uuid, $2::uuid)",
                    {manPid, autoPid}
                );
            }
        }

        worker::PendingAcquirerInquiryJob inquiryJob(pool, acquirer, ledgerService, paymentRepo, &metrics, &logger);
        int processed = inquiryJob.runOnce();
        PS_CHECK(processed == 2);

        auto gMan = cli->Get(("/internal/v1/payments/" + manPid).c_str(), hMan);
        PS_CHECK(gMan && gMan->status == 200);
        PS_CHECK(nlohmann::json::parse(gMan->body)["status"] == "AUTHORIZED");

        auto gAuto = cli->Get(("/internal/v1/payments/" + autoPid).c_str(), hAuto);
        PS_CHECK(gAuto && gAuto->status == 200);
        auto gAutoJ = nlohmann::json::parse(gAuto->body);
        PS_CHECK(gAutoJ["status"] == "CAPTURED");
        PS_CHECK(gAutoJ["captured_minor"] == 50000);

        auto evAuto = cli->Get(("/internal/v1/payments/" + autoPid + "/events").c_str(), hAuto);
        PS_CHECK(evAuto && evAuto->status == 200);
        PS_CHECK(nlohmann::json::parse(evAuto->body).size() == 3);

        auto ledAuto = cli->Get(("/internal/v1/payments/" + autoPid + "/ledger").c_str(), hAuto);
        PS_CHECK(ledAuto && ledAuto->status == 200);
        PS_CHECK(nlohmann::json::parse(ledAuto->body).size() == 1);

        {
            std::lock_guard<std::mutex> lock(mockSim.mu);
            PS_CHECK(mockSim.txs.at(manAcq).charge_count == 1);
            PS_CHECK(mockSim.txs.at(autoAcq).charge_count == 1);
        }

        std::cout << "[PASS] PendingAcquirerInquiryJob (MANUAL & AUTOMATIC, charge_count == 1)\n";
    }

    // =========================================================================
    // 3. OutboxRelayJob + WebhookDispatcherJob + SsrfGuard + HMAC + Replay
    // =========================================================================
    {
        std::atomic<int> blockedLoopbackHits{0};
        ServerHandle blockedLoopbackServer;
        blockedLoopbackServer.server.Get("/healthz", [](const httplib::Request&, httplib::Response& res) {
            res.status = 200;
            res.set_content(R"({"status":"ok"})", "application/json");
        });
        blockedLoopbackServer.server.Post("/blocked", [&](const httplib::Request&, httplib::Response& res) {
            ++blockedLoopbackHits;
            res.status = 200;
        });
        blockedLoopbackServer.start();

        std::atomic<int> receiverStatus{200};
        std::mutex recvMu;
        std::vector<std::string> recvEventIds;
        std::vector<std::string> recvBodies;
        std::vector<std::string> recvSigs;
        const std::string whSecret = "whsec_test_merchant_1_secret";

        ServerHandle allowedReceiver;
        allowedReceiver.server.Get("/healthz", [](const httplib::Request&, httplib::Response& res) {
            res.status = 200;
            res.set_content(R"({"status":"ok"})", "application/json");
        });
        allowedReceiver.server.Post("/webhook", [&](const httplib::Request& req, httplib::Response& res) {
            int st = receiverStatus.load();
            if (st == 200) {
                std::lock_guard<std::mutex> lock(recvMu);
                recvEventIds.push_back(req.get_header_value("X-PayStream-Event-Id"));
                recvBodies.push_back(req.body);
                recvSigs.push_back(req.get_header_value("PayStream-Signature"));
            }
            res.status = st;
            res.set_content(R"({"received":true})", "application/json");
        });
        allowedReceiver.start();

        auto cli = makeClient();
        httplib::Headers hWh = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_wh"}
        };

        // Endpoint A: 169.254.169.254 (blocked)
        auto rEpA = cli->Post("/internal/v1/webhook-endpoints", hWh,
                              nlohmann::json{{"url", "http://169.254.169.254/latest/meta-data"}, {"secret_current", whSecret}}.dump(),
                              "application/json");
        PS_CHECK(rEpA && rEpA->status == 201);

        // Endpoint B: 127.0.0.1 (blocked — zero socket connects!)
        auto rEpB = cli->Post("/internal/v1/webhook-endpoints", hWh,
                              nlohmann::json{{"url", "http://127.0.0.1:" + std::to_string(blockedLoopbackServer.port) + "/blocked"}, {"secret_current", whSecret}}.dump(),
                              "application/json");
        PS_CHECK(rEpB && rEpB->status == 201);

        // Endpoint C: localhost (explicitly allowlisted for test receiver)
        auto rEpC = cli->Post("/internal/v1/webhook-endpoints", hWh,
                              nlohmann::json{{"url", "http://localhost:" + std::to_string(allowedReceiver.port) + "/webhook"}, {"secret_current", whSecret}}.dump(),
                              "application/json");
        PS_CHECK(rEpC && rEpC->status == 201);
        std::string epCId = nlohmann::json::parse(rEpC->body)["id"];

        worker::OutboxRelayJob outboxJob(pool, outboxRepo, &metrics, &logger);
        outboxJob.runOnce();

        worker::WebhookDispatcherJob webhookJob(pool, webhookRepo, cfg, &metrics, &logger);
        webhookJob.runOnce();

        PS_CHECK(blockedLoopbackHits.load() == 0);

        {
            std::lock_guard<std::mutex> lock(recvMu);
            PS_CHECK(!recvBodies.empty());
            int64_t nowSec = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()
            ).count();
            for (size_t i = 0; i < recvBodies.size(); ++i) {
                PS_CHECK(outbox::HmacSigner::verify(recvBodies[i], recvSigs[i], whSecret, "", nowSec, 300));
            }
        }

        // Verify SSRF blocked deliveries are DEAD_LETTERED with last_error == 'ssrf_blocked'
        {
            auto conn = pool.acquire();
            auto ssrfCnt = conn.exec(
                "SELECT COUNT(*) FROM webhook_deliveries WHERE status = 'DEAD_LETTERED' AND last_error = 'ssrf_blocked'"
            );
            PS_CHECK(ssrfCnt.getInt64(0, 0) >= 2);
        }

        // Test dead-letter -> manual replay preserves identical event.id
        receiverStatus = 500;
        {
            auto conn = pool.acquire();
            db::DbTransaction tx(conn);
            outbox::OutboxRepository::insertEvent(
                tx, common::UuidV7::next(), kMerchant1Id, "payment.captured", nlohmann::json{{"test", "replay"}}
            );
            tx.commit();
        }
        outboxJob.runOnce();

        // Find the new delivery for epC
        std::string replayDeliveryId;
        std::string originalEventId;
        {
            auto conn = pool.acquire();
            auto res = conn.execParams(
                "SELECT id::text, payload->>'id' FROM webhook_deliveries "
                "WHERE endpoint_id = $1::uuid AND status = 'PENDING' ORDER BY created_at DESC LIMIT 1",
                {epCId}
            );
            PS_CHECK(res.rows() == 1);
            replayDeliveryId = res.getString(0, 0);
            originalEventId = res.getString(0, 1);
        }

        for (int attempt = 0; attempt < 5; ++attempt) {
            {
                auto conn = pool.acquire();
                conn.execParams("UPDATE webhook_deliveries SET next_attempt_at = now() WHERE id = $1::uuid", {replayDeliveryId});
            }
            webhookJob.runOnce();
        }

        {
            auto conn = pool.acquire();
            auto stRes = conn.execParams("SELECT status, attempts FROM webhook_deliveries WHERE id = $1::uuid", {replayDeliveryId});
            PS_CHECK(stRes.getString(0, 0) == "DEAD_LETTERED");
            PS_CHECK(stRes.getInt(0, 1) == 5);
        }

        // Now switch receiver to 200 and replay via API
        receiverStatus = 200;
        size_t beforeReplayCount = 0;
        {
            std::lock_guard<std::mutex> lock(recvMu);
            beforeReplayCount = recvEventIds.size();
        }
        auto rReplay = cli->Post(("/internal/v1/webhook-deliveries/" + replayDeliveryId + "/replay").c_str(), hWh, "", "application/json");
        PS_CHECK(rReplay && rReplay->status == 202);
        PS_CHECK(nlohmann::json::parse(rReplay->body)["status"] == "PENDING");

        webhookJob.runOnce();
        {
            std::lock_guard<std::mutex> lock(recvMu);
            PS_CHECK(recvEventIds.size() == beforeReplayCount + 1);
            PS_CHECK(recvEventIds.back() == originalEventId);
        }

        std::cout << "[PASS] OutboxRelayJob, WebhookDispatcherJob, SsrfGuard, HMAC & Replay\n";
    }

    // =========================================================================
    // 4. SettlementService Idempotency + Ledger Conservation
    // =========================================================================
    std::string todayUtc;
    {
        auto conn = pool.acquire();
        todayUtc = conn.exec("SELECT (now() AT TIME ZONE 'UTC')::date::text").getString(0, 0);
    }

    {
        auto cli = makeClient();
        httplib::Headers hSet = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_settle"}
        };
        std::string body = nlohmann::json{{"settlement_date", todayUtc}}.dump();
        auto r1 = cli->Post("/internal/v1/settlements/run", hSet, body, "application/json");
        PS_CHECK(r1 && r1->status == 200);
        auto j1 = nlohmann::json::parse(r1->body);
        PS_CHECK(j1.size() == 1);
        PS_CHECK(j1[0]["status"] == "PAID");
        PS_CHECK(j1[0]["net_payout_minor"].get<int64_t>() > 0);

        auto r2 = cli->Post("/internal/v1/settlements/run", hSet, body, "application/json");
        PS_CHECK(r2 && r2->status == 200);
        auto j2 = nlohmann::json::parse(r2->body);
        PS_CHECK(j2.size() == 1);
        PS_CHECK(j2[0]["id"] == j1[0]["id"]);

        auto conn = pool.acquire();
        auto payoutCnt = conn.exec("SELECT COUNT(*) FROM ledger_txns WHERE kind = 'MERCHANT_PAYOUT'");
        PS_CHECK(payoutCnt.getInt64(0, 0) == 1);

        auto listRes = cli->Get("/internal/v1/settlements", hSet);
        PS_CHECK(listRes && listRes->status == 200);
        PS_CHECK(nlohmann::json::parse(listRes->body).size() == 1);

        std::cout << "[PASS] SettlementService idempotency & double-entry postings\n";
    }

    // =========================================================================
    // 5. ReconciliationService: All 6 Break Types + Zero Duplicates + Resolve Adjustment
    // =========================================================================
    {
        resetTestTables(pool);
        auto cli = makeClient();

        auto createAndCapture = [&](const std::string& orderRef, int64_t amt) -> std::pair<std::string, std::string> {
            httplib::Headers h = {
                {"X-Merchant-Id", kMerchant1Id},
                {"X-Request-Id", "req_" + orderRef},
                {"X-Idempotency-Key", "idem_" + orderRef}
            };
            auto r = cli->Post("/internal/v1/payments", h,
                               nlohmann::json{
                                   {"order_reference", orderRef},
                                   {"amount_minor", amt},
                                   {"currency", "INR"},
                                   {"capture_method", "AUTOMATIC"},
                                   {"payment_token", "tok_approve"}
                               }.dump(),
                               "application/json");
            PS_CHECK(r && r->status == 201);
            auto j = nlohmann::json::parse(r->body);
            return {j["id"].get<std::string>(), j["acquirer_ref"].get<std::string>()};
        };

        auto [pidMatch, acqMatch] = createAndCapture("ord_recon_match", 10000);
        auto [pidMissAcq, acqMissAcq] = createAndCapture("ord_recon_miss_acq", 20000);
        auto [pidAmtMis, acqAmtMis] = createAndCapture("ord_recon_amt_mis", 30000);
        auto [pidFeeMis, acqFeeMis] = createAndCapture("ord_recon_fee_mis", 40000);
        auto [pidDup, acqDup] = createAndCapture("ord_recon_dup", 50000);
        auto [pidTiming, acqTiming] = createAndCapture("ord_recon_timing", 60000);

        // 2 partial refunds of different amounts on 1 payment ordered differently in CSV vs DB
        {
            httplib::Headers hRef1 = {
                {"X-Merchant-Id", kMerchant1Id},
                {"X-Request-Id", "req_ref_recon_1"},
                {"X-Idempotency-Key", "idem_ref_recon_1"}
            };
            auto rRef1 = cli->Post(("/internal/v1/payments/" + pidMatch + "/refunds").c_str(),
                                   hRef1, R"({"amount_minor":2500})", "application/json");
            PS_CHECK(rRef1 && rRef1->status == 201);

            httplib::Headers hRef2 = {
                {"X-Merchant-Id", kMerchant1Id},
                {"X-Request-Id", "req_ref_recon_2"},
                {"X-Idempotency-Key", "idem_ref_recon_2"}
            };
            auto rRef2 = cli->Post(("/internal/v1/payments/" + pidMatch + "/refunds").c_str(),
                                   hRef2, R"({"amount_minor":1500})", "application/json");
            PS_CHECK(rRef2 && rRef2->status == 201);
        }

        std::string nextUtc = reconciliation::ReconciliationService::shiftIsoDate(todayUtc, 1);
        {
            std::lock_guard<std::mutex> lock(mockSim.mu);
            mockSim.csvByDate[todayUtc] =
                "acquirer_ref,type,amount_minor,currency,fee_minor,settled_at\n" +
                acqMatch + ",CAPTURE,10000,INR,200," + todayUtc + "T10:00:00.000Z\n" +
                // Intentionally reversed order (1500 before 2500) vs DB creation order (2500 then 1500)
                acqMatch + ",REFUND,1500,INR,0," + todayUtc + "T10:06:00.000Z\n" +
                acqMatch + ",REFUND,2500,INR,0," + todayUtc + "T10:05:00.000Z\n" +
                // acqMissAcq intentionally omitted -> MISSING_AT_ACQUIRER
                acqAmtMis + ",CAPTURE,30500,INR,600," + todayUtc + "T10:10:00.000Z\n" +
                acqFeeMis + ",CAPTURE,40000,INR,999," + todayUtc + "T10:15:00.000Z\n" +
                acqDup + ",CAPTURE,50000,INR,1000," + todayUtc + "T10:20:00.000Z\n" +
                acqDup + ",CAPTURE,50000,INR,1000," + todayUtc + "T10:20:00.000Z\n" +
                "acq_phantom_999,CAPTURE,70000,INR,1400," + todayUtc + "T10:25:00.000Z\n" +
                "acq_stale_001,STALE_PENDING,80000,INR,0," + todayUtc + "T00:00:00.000Z\n";
            // acqTiming appears on nextUtc -> TIMING_DIFFERENCE via +/-1 day lookup
            mockSim.csvByDate[nextUtc] =
                "acquirer_ref,type,amount_minor,currency,fee_minor,settled_at\n" +
                acqTiming + ",CAPTURE,60000,INR,1200," + nextUtc + "T01:00:00.000Z\n";
        }

        httplib::Headers hRec = {
            {"X-Merchant-Id", kMerchant1Id},
            {"X-Request-Id", "req_recon_1"}
        };
        std::string recBody = nlohmann::json{{"settlement_date", todayUtc}}.dump();
        auto rRun1 = cli->Post("/internal/v1/reconciliation/run", hRec, recBody, "application/json");
        PS_CHECK(rRun1 && rRun1->status == 200);
        auto run1 = nlohmann::json::parse(rRun1->body);
        PS_CHECK(run1["status"] == "COMPLETED");
        PS_CHECK(run1["matched_count"] == 3); // CAPTURE + 2 partial REFUNDs on acqMatch
        PS_CHECK(run1["break_count"] == 7);   // 6 types (TIMING_DIFFERENCE has both STALE_PENDING + next-day)
        std::string run1Id = run1["id"];

        auto rBreaks = cli->Get(("/internal/v1/reconciliation/runs/" + run1Id + "/breaks").c_str(), hRec);
        PS_CHECK(rBreaks && rBreaks->status == 200);
        auto breaksArr = nlohmann::json::parse(rBreaks->body);
        PS_CHECK(breaksArr.size() == 7);

        std::set<std::string> foundTypes;
        std::string amtBreakId;
        for (const auto& b : breaksArr) {
            std::string bt = b["break_type"].get<std::string>();
            foundTypes.insert(bt);
            if (bt == "AMOUNT_MISMATCH") {
                amtBreakId = b["id"].get<std::string>();
            }
        }
        PS_CHECK(foundTypes.count("MISSING_AT_ACQUIRER") == 1);
        PS_CHECK(foundTypes.count("MISSING_INTERNALLY") == 1);
        PS_CHECK(foundTypes.count("AMOUNT_MISMATCH") == 1);
        PS_CHECK(foundTypes.count("FEE_MISMATCH") == 1);
        PS_CHECK(foundTypes.count("DUPLICATE") == 1);
        PS_CHECK(foundTypes.count("TIMING_DIFFERENCE") == 1);

        // Rerun produces zero duplicate breaks and run2 breaks endpoint displays them cleanly
        auto rRun2 = cli->Post("/internal/v1/reconciliation/run", hRec, recBody, "application/json");
        PS_CHECK(rRun2 && rRun2->status == 200);
        auto run2 = nlohmann::json::parse(rRun2->body);
        PS_CHECK(run2["break_count"] == 7);
        std::string run2Id = run2["id"];
        auto rBreaks2 = cli->Get(("/internal/v1/reconciliation/runs/" + run2Id + "/breaks").c_str(), hRec);
        PS_CHECK(rBreaks2 && rBreaks2->status == 200);
        PS_CHECK(nlohmann::json::parse(rBreaks2->body).size() == 7);

        // resolveBreak validation & RECON_ADJUSTMENT ledger posting
        auto rBadResolve = cli->Post(("/internal/v1/reconciliation/breaks/" + amtBreakId + "/resolve").c_str(),
                                     hRec,
                                     R"({"status":"RESOLVED","create_adjustment":true})",
                                     "application/json");
        PS_CHECK(rBadResolve && rBadResolve->status == 400);

        auto rGoodResolve = cli->Post(("/internal/v1/reconciliation/breaks/" + amtBreakId + "/resolve").c_str(),
                                      hRec,
                                      R"({"status":"RESOLVED","resolution_note":"Adjusted variance","create_adjustment":true,"adjustment_amount_minor":500,"currency":"INR"})",
                                      "application/json");
        PS_CHECK(rGoodResolve && rGoodResolve->status == 200);
        auto resBreakJ = nlohmann::json::parse(rGoodResolve->body);
        PS_CHECK(resBreakJ["status"] == "RESOLVED");
        PS_CHECK(!resBreakJ["adjustment_txn_id"].is_null());

        std::string promAfterResolve = metrics.renderPrometheus();
        PS_CHECK(promAfterResolve.find("paystream_recon_open_breaks{break_type=\"AMOUNT_MISMATCH\"} 0\n") != std::string::npos);

        std::cout << "[PASS] ReconciliationService all 6 break types, zero duplicates, RECON_ADJUSTMENT\n";
    }

    // =========================================================================
    // 6. LedgerBalanceAuditJob & Global Ledger Imbalance == 0
    // =========================================================================
    {
        worker::LedgerBalanceAuditJob auditJob(pool, ledgerRepo, metrics, &logger);
        auditJob.runOnce();
        auto conn = pool.acquire();
        auto imbalances = ledgerRepo.getImbalanceByCurrency(conn);
        for (const auto& [ccy, imb] : imbalances) {
            (void)ccy;
            PS_CHECK(imb == 0);
        }
        std::cout << "[PASS] LedgerBalanceAuditJob & global ledger imbalance == 0\n";
    }

    // =========================================================================
    // 7. AuthExpirationJob (AUTHORIZED -> EXPIRED after auth TTL)
    // =========================================================================
    {
        auto staleAuth = paymentService.createPayment(
            kMerchant1Id,
            "idem_stale_auth_1",
            "hash_stale_auth_1",
            "req_stale_auth_1",
            "00-00000000000000000000000000000071-0000000000000071-01",
            domain::CreatePaymentRequest{"ord_stale_auth", 12000, "INR", domain::CaptureMethod::MANUAL, "tok_approve", {}}
        );
        PS_CHECK(staleAuth.status == 201);
        std::string staleId = staleAuth.body["id"];

        auto freshAuth = paymentService.createPayment(
            kMerchant1Id,
            "idem_fresh_auth_1",
            "hash_fresh_auth_1",
            "req_fresh_auth_1",
            "00-00000000000000000000000000000072-0000000000000072-01",
            domain::CreatePaymentRequest{"ord_fresh_auth", 12000, "INR", domain::CaptureMethod::MANUAL, "tok_approve", {}}
        );
        PS_CHECK(freshAuth.status == 201);
        std::string freshId = freshAuth.body["id"];

        {
            auto conn = pool.acquire();
            conn.execParams(
                "UPDATE payments SET created_at = now() - interval '8 days' WHERE id = $1::uuid",
                {staleId}
            );
        }

        worker::AuthExpirationJob expiryJob(pool, paymentRepo, 168, &metrics, &logger);
        int expiredCount = expiryJob.runOnce();
        PS_CHECK(expiredCount == 1);

        auto staleAfter = paymentService.getPayment(kMerchant1Id, staleId);
        auto freshAfter = paymentService.getPayment(kMerchant1Id, freshId);
        PS_CHECK(staleAfter.status == "EXPIRED");
        PS_CHECK(freshAfter.status == "AUTHORIZED");

        {
            auto conn = pool.acquire();
            auto obRes = conn.execParams(
                "SELECT event_type FROM outbox_events WHERE aggregate_id = $1::uuid ORDER BY id DESC LIMIT 1",
                {staleId}
            );
            PS_CHECK(obRes.rows() == 1 && obRes.getString(0, 0) == "payment.expired");
        }
        std::cout << "[PASS] AuthExpirationJob transitions stale AUTHORIZED -> EXPIRED + outbox\n";
    }

    std::cout << "ALL PHASE 3-6 INTEGRATION TESTS PASSED\n";
    return 0;
}
