#include "acquirer/AcquirerClient.hpp"
#include "common/Config.hpp"
#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "db/MigrationRunner.hpp"
#include "db/PgPool.hpp"
#include "ledger/LedgerRepository.hpp"
#include "ledger/LedgerService.hpp"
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
#include "worker/WorkerHost.hpp"

#include <csignal>
#include <httplib.h>
#include <iostream>

#if defined(_WIN32)
#include <winsock2.h>
#endif

namespace {

httplib::Server* g_server_ptr = nullptr;

void handleSignal(int) {
    if (g_server_ptr) {
        g_server_ptr->stop();
    }
}

#if defined(_WIN32)
struct WinSockGuard {
    WinSockGuard() {
        WSADATA wsaData{};
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
            throw std::runtime_error("WSAStartup failed");
        }
    }
    ~WinSockGuard() {
        WSACleanup();
    }
};
#endif

} // namespace

int main(int argc, char* argv[]) {
    try {
#if defined(_WIN32)
        WinSockGuard wsaGuard;
#endif
        auto cfg = paystream::common::Config::fromEnvAndArgs(argc, argv);
        std::string serviceName = (cfg.mode == "worker") ? "paystream-core-worker" : "paystream-core-api";
        paystream::common::Logger logger(serviceName);
        paystream::common::MetricsRegistry metrics;

        logger.info("starting_paystream_core", {
            {"mode", cfg.mode},
            {"port", cfg.port},
            {"db_pool_size", cfg.db_pool_size},
            {"migrations_dir", cfg.migrations_dir},
            {"apply_optimized_indexes", cfg.apply_optimized_indexes},
            {"apply_dev_seed", cfg.apply_dev_seed},
            {"bench_baseline_offset", cfg.bench_baseline_offset}
        });

        paystream::db::PgPool pool(cfg.database_url, cfg.db_pool_size, cfg.db_connect_timeout_ms);
        auto applied = paystream::db::MigrationRunner::run(
            pool,
            cfg.migrations_dir,
            cfg.apply_optimized_indexes,
            cfg.apply_dev_seed
        );
        logger.info("migrations_complete", {{"applied_count", applied.size()}});

        httplib::Server server;
        server.new_task_queue = [] { return new httplib::ThreadPool(CPPHTTPLIB_THREAD_POOL_COUNT); };
        g_server_ptr = &server;
        std::signal(SIGINT, handleSignal);
        std::signal(SIGTERM, handleSignal);

        paystream::acquirer::AcquirerClient acquirer(cfg, &metrics, &logger);
        paystream::ledger::LedgerService ledgerService;
        paystream::ledger::LedgerRepository ledgerRepo;
        paystream::payment::PaymentRepository paymentRepo;

        if (cfg.mode == "worker") {
            paystream::outbox::OutboxRepository outboxRepo;
            paystream::outbox::WebhookRepository webhookRepo;

            paystream::worker::PendingAcquirerInquiryJob inquiryJob(
                pool, acquirer, ledgerService, paymentRepo, &metrics, &logger
            );
            paystream::worker::OutboxRelayJob outboxJob(pool, outboxRepo, &metrics, &logger);
            paystream::worker::WebhookDispatcherJob webhookJob(pool, webhookRepo, cfg, &metrics, &logger);
            paystream::worker::LedgerBalanceAuditJob auditJob(pool, ledgerRepo, metrics, &logger);
            paystream::worker::AuthExpirationJob authExpiryJob(
                pool, paymentRepo, cfg.auth_expiry_hours, &metrics, &logger
            );

            paystream::worker::WorkerHost workerHost(
                cfg, inquiryJob, outboxJob, webhookJob, auditJob, authExpiryJob, logger
            );

            paystream::payment::PaymentHandlers::registerHealthRoutes(server, pool, serviceName, metrics);
            workerHost.start();
            logger.info("worker_listening", {{"port", cfg.port}});

            bool ok = server.listen("0.0.0.0", cfg.port);
            workerHost.stop();
            if (!ok) {
                logger.error("worker_listen_failed", {{"port", cfg.port}});
                return 1;
            }
            return 0;
        }

        paystream::payment::PaymentService paymentService(
            pool, acquirer, ledgerService, ledgerRepo, paymentRepo, cfg, &metrics, &logger
        );
        paystream::payment::PaymentHandlers paymentHandlers(paymentService, pool, cfg, metrics, logger);
        paymentHandlers.registerRoutes(server);

        paystream::outbox::WebhookRepository webhookRepo;
        paystream::outbox::WebhookHandlers webhookHandlers(webhookRepo, pool, logger);
        webhookHandlers.registerRoutes(server);

        paystream::settlement::SettlementService settlementService(pool, ledgerService);
        paystream::settlement::SettlementHandlers settlementHandlers(settlementService, logger);
        settlementHandlers.registerRoutes(server);

        paystream::reconciliation::ReconciliationService reconService(
            pool, ledgerService, cfg, &metrics, &logger
        );
        paystream::reconciliation::ReconciliationHandlers reconHandlers(reconService, logger);
        reconHandlers.registerRoutes(server);

        logger.info("api_server_listening", {{"port", cfg.port}});
        if (!server.listen("0.0.0.0", cfg.port)) {
            logger.error("api_listen_failed", {{"port", cfg.port}});
            return 1;
        }
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "{\"level\":\"FATAL\",\"msg\":\"" << ex.what() << "\"}\n";
        return 1;
    }
}
