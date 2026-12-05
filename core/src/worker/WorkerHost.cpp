#include "worker/WorkerHost.hpp"

#include <chrono>

namespace paystream::worker {

WorkerHost::WorkerHost(
    const common::Config& cfg,
    PendingAcquirerInquiryJob& inquiryJob,
    OutboxRelayJob& outboxJob,
    WebhookDispatcherJob& webhookJob,
    LedgerBalanceAuditJob& auditJob,
    AuthExpirationJob& authExpiryJob,
    common::Logger& logger
)
    : cfg_(cfg),
      inquiry_job_(inquiryJob),
      outbox_job_(outboxJob),
      webhook_job_(webhookJob),
      audit_job_(auditJob),
      auth_expiry_job_(authExpiryJob),
      logger_(logger) {}

WorkerHost::~WorkerHost() {
    stop();
}

template <typename Fn>
void WorkerHost::runLoop(const char* jobName, int intervalMs, Fn fn) {
    while (running_.load()) {
        try {
            fn();
        } catch (const std::exception& ex) {
            logger_.error("worker_job_failed", {{"job", jobName}, {"error", ex.what()}});
        } catch (...) {
            logger_.error("worker_job_failed", {{"job", jobName}, {"error", "unknown"}});
        }

        std::unique_lock<std::mutex> lock(sleep_mutex_);
        sleep_cv_.wait_for(lock, std::chrono::milliseconds(intervalMs), [this] {
            return !running_.load();
        });
    }
}

void WorkerHost::start() {
    if (running_.exchange(true)) return;

    threads_.emplace_back([this]() {
        runLoop("PendingAcquirerInquiryJob", cfg_.inquiry_poll_ms, [this]() {
            inquiry_job_.runOnce();
        });
    });
    threads_.emplace_back([this]() {
        runLoop("OutboxRelayJob", cfg_.outbox_poll_ms, [this]() {
            outbox_job_.runOnce();
        });
    });
    threads_.emplace_back([this]() {
        runLoop("WebhookDispatcherJob", cfg_.webhook_poll_ms, [this]() {
            webhook_job_.runOnce();
        });
    });
    threads_.emplace_back([this]() {
        runLoop("LedgerBalanceAuditJob", cfg_.ledger_audit_poll_ms, [this]() {
            audit_job_.runOnce();
        });
    });
    threads_.emplace_back([this]() {
        runLoop("AuthExpirationJob", cfg_.auth_expiry_poll_ms, [this]() {
            auth_expiry_job_.runOnce();
        });
    });
}

void WorkerHost::stop() {
    if (!running_.exchange(false)) return;
    sleep_cv_.notify_all();
    for (auto& t : threads_) {
        if (t.joinable()) t.join();
    }
    threads_.clear();
}

} // namespace paystream::worker
