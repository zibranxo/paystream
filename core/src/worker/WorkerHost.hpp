#pragma once

#include "common/Config.hpp"
#include "common/Logger.hpp"
#include "worker/AuthExpirationJob.hpp"
#include "worker/LedgerBalanceAuditJob.hpp"
#include "worker/OutboxRelayJob.hpp"
#include "worker/PendingAcquirerInquiryJob.hpp"
#include "worker/WebhookDispatcherJob.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace paystream::worker {

class WorkerHost {
public:
    WorkerHost(
        const common::Config& cfg,
        PendingAcquirerInquiryJob& inquiryJob,
        OutboxRelayJob& outboxJob,
        WebhookDispatcherJob& webhookJob,
        LedgerBalanceAuditJob& auditJob,
        AuthExpirationJob& authExpiryJob,
        common::Logger& logger
    );
    ~WorkerHost();

    void start();
    void stop();

private:
    template <typename Fn>
    void runLoop(const char* jobName, int intervalMs, Fn fn);

    const common::Config& cfg_;
    PendingAcquirerInquiryJob& inquiry_job_;
    OutboxRelayJob& outbox_job_;
    WebhookDispatcherJob& webhook_job_;
    LedgerBalanceAuditJob& audit_job_;
    AuthExpirationJob& auth_expiry_job_;
    common::Logger& logger_;

    std::atomic<bool> running_{false};
    std::mutex sleep_mutex_;
    std::condition_variable sleep_cv_;
    std::vector<std::thread> threads_;
};

} // namespace paystream::worker
