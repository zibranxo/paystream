#include "acquirer/AcquirerClient.hpp"
#include "common/Config.hpp"
#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "db/MigrationRunner.hpp"
#include "db/PgPool.hpp"
#include "ledger/LedgerRepository.hpp"
#include "ledger/LedgerService.hpp"
#include "payment/PaymentHandlers.hpp"
#include "payment/PaymentRepository.hpp"
#include "payment/PaymentService.hpp"

#include <atomic>
#include <csignal>
#include <httplib.h>
#include <iostream>
#include <memory>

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
        server.new_task_queue = [] { return new httplib::ThreadPool(64); };
        g_server_ptr = &server;
        std::signal(SIGINT, handleSignal);
        std::signal(SIGTERM, handleSignal);

        if (cfg.mode == "worker") {
            paystream::payment::PaymentHandlers::registerHealthRoutes(server, pool, serviceName, metrics);
            logger.info("worker_skeleton_listening", {{"port", cfg.port}});
            if (!server.listen("0.0.0.0", cfg.port)) {
                logger.error("worker_listen_failed", {{"port", cfg.port}});
                return 1;
            }
            return 0;
        }

        paystream::acquirer::AcquirerClient acquirer(cfg, &metrics, &logger);
        paystream::ledger::LedgerService ledgerService;
        paystream::ledger::LedgerRepository ledgerRepo;
        paystream::payment::PaymentRepository paymentRepo;
        paystream::payment::PaymentService paymentService(
            pool, acquirer, ledgerService, ledgerRepo, paymentRepo, cfg, &metrics, &logger
        );
        paystream::payment::PaymentHandlers handlers(paymentService, pool, cfg, metrics, logger);
        handlers.registerRoutes(server);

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
