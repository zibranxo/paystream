#include "worker/WebhookDispatcherJob.hpp"
#include "outbox/HmacSigner.hpp"
#include "outbox/SsrfGuard.hpp"

#include <httplib.h>
#include <memory>
#include <sstream>

namespace paystream::worker {

std::vector<int> WebhookDispatcherJob::parseRetryDelaysMs(const std::string& csv) {
    std::vector<int> out;
    std::stringstream ss(csv);
    std::string item;
    while (std::getline(ss, item, ',')) {
        try {
            int val = std::stoi(item);
            if (val > 0) out.push_back(val);
        } catch (...) {
        }
    }
    if (out.empty()) {
        out = {10000, 30000, 120000, 600000, 1800000};
    }
    return out;
}

WebhookDispatcherJob::WebhookDispatcherJob(
    db::PgPool& pool,
    outbox::WebhookRepository& webhookRepo,
    const common::Config& cfg,
    common::MetricsRegistry* metrics,
    common::Logger* logger
)
    : pool_(pool),
      webhook_repo_(webhookRepo),
      webhook_timeout_ms_(cfg.webhook_timeout_ms),
      retry_delays_ms_(parseRetryDelaysMs(cfg.webhook_retry_delays_ms)),
      allow_hosts_(outbox::SsrfGuard::parseAllowHosts(cfg.webhook_allow_hosts)),
      metrics_(metrics),
      logger_(logger) {}

int WebhookDispatcherJob::runOnce() {
    auto claimed = webhook_repo_.claimDueDeliveries(pool_, 50);
    int processed = 0;

    for (const auto& item : claimed) {
        auto check = outbox::SsrfGuard::validateAndResolve(item.url, allow_hosts_);
        if (!check.allowed) {
            // Block immediately with ZERO outbound socket connect() calls
            webhook_repo_.markSsrfBlocked(pool_, item.id, item.endpoint_id, check.reason);
            if (metrics_) metrics_->incWebhookDelivery("ssrf_blocked");
            if (logger_) {
                logger_->warn("webhook_ssrf_blocked", {
                    {"delivery_id", item.id},
                    {"endpoint_id", item.endpoint_id},
                    {"reason", check.reason}
                });
            }
            ++processed;
            continue;
        }

        std::string sigHeader = outbox::HmacSigner::signNow(item.payload_raw, item.secret_current);

        std::string targetIpHost = check.is_ipv6 ? ("[" + check.resolved_ip + "]") : check.resolved_ip;
        std::unique_ptr<httplib::Client> cli;
        if (check.scheme == "https") {
            cli = std::make_unique<httplib::Client>("https://" + targetIpHost + ":" + std::to_string(check.port));
        } else {
            cli = std::make_unique<httplib::Client>(targetIpHost, check.port);
        }

        cli->set_connection_timeout(webhook_timeout_ms_ / 1000, (webhook_timeout_ms_ % 1000) * 1000);
        cli->set_read_timeout(webhook_timeout_ms_ / 1000, (webhook_timeout_ms_ % 1000) * 1000);
        cli->set_write_timeout(webhook_timeout_ms_ / 1000, (webhook_timeout_ms_ % 1000) * 1000);
        cli->set_follow_location(false);
        cli->set_keep_alive(false);

        httplib::Headers headers = {
            {"Host", check.host_header},
            {"PayStream-Signature", sigHeader},
            {"X-PayStream-Event-Id", item.event_id},
            {"X-PayStream-Event-Type", item.event_type},
            {"User-Agent", "PayStream-Webhook/1.0"}
        };

        auto res = cli->Post(check.path, headers, item.payload_raw, "application/json");
        if (res && res->status >= 200 && res->status < 300) {
            webhook_repo_.markDelivered(pool_, item.id, item.endpoint_id, res->status);
            if (metrics_) metrics_->incWebhookDelivery("delivered");
        } else {
            std::optional<int> statusCode;
            std::string errMsg;
            if (res) {
                statusCode = res->status;
                errMsg = "http_status_" + std::to_string(res->status);
            } else {
                errMsg = "transport_error_" + httplib::to_string(res.error());
            }
            bool deadLettered = false;
            webhook_repo_.markAttemptFailed(
                pool_, item.id, item.endpoint_id, item.attempts, statusCode, errMsg, retry_delays_ms_, deadLettered
            );
            if (metrics_) {
                metrics_->incWebhookDelivery(deadLettered ? "dead_lettered" : "retrying");
            }
        }
        ++processed;
    }

    return processed;
}

} // namespace paystream::worker
