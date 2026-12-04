#pragma once

#include "common/Config.hpp"
#include "common/Logger.hpp"
#include "common/MetricsRegistry.hpp"
#include "db/PgPool.hpp"
#include "outbox/WebhookRepository.hpp"

#include <set>
#include <string>
#include <vector>

namespace paystream::worker {

class WebhookDispatcherJob {
public:
    WebhookDispatcherJob(
        db::PgPool& pool,
        outbox::WebhookRepository& webhookRepo,
        const common::Config& cfg,
        common::MetricsRegistry* metrics = nullptr,
        common::Logger* logger = nullptr
    );

    int runOnce();

    static std::vector<int> parseRetryDelaysMs(const std::string& csv);

private:
    db::PgPool& pool_;
    outbox::WebhookRepository& webhook_repo_;
    int webhook_timeout_ms_;
    std::vector<int> retry_delays_ms_;
    std::set<std::string> allow_hosts_;
    common::MetricsRegistry* metrics_;
    common::Logger* logger_;
};

} // namespace paystream::worker
