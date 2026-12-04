#include "common/MetricsRegistry.hpp"

#include <sstream>

namespace paystream::common {

void MetricsRegistry::incPaymentsTotal(const std::string& status, const std::string& captureMethod) {
    std::lock_guard<std::mutex> lock(mutex_);
    payments_total_[{status, captureMethod}] += 1;
}

void MetricsRegistry::setLedgerImbalance(const std::string& currency, int64_t imbalanceMinor) {
    std::lock_guard<std::mutex> lock(mutex_);
    ledger_imbalance_minor_[currency] = imbalanceMinor;
}

void MetricsRegistry::setCircuitBreakerState(const std::string& name, const std::string& activeState) {
    std::lock_guard<std::mutex> lock(mutex_);
    cb_state_[name] = activeState;
}

void MetricsRegistry::setOutboxOldestUnpublished(double seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    outbox_oldest_unpublished_seconds_ = seconds;
}

void MetricsRegistry::incWebhookDelivery(const std::string& status) {
    std::lock_guard<std::mutex> lock(mutex_);
    webhook_deliveries_total_[status] += 1;
}

void MetricsRegistry::setReconOpenBreaks(const std::string& breakType, int64_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    recon_open_breaks_[breakType] = count;
}

std::string MetricsRegistry::renderPrometheus() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::ostringstream out;

    out << "# HELP paystream_payments_total Total finalized payment outcomes\n";
    out << "# TYPE paystream_payments_total counter\n";
    for (const auto& [key, count] : payments_total_) {
        out << "paystream_payments_total{status=\"" << key.first
            << "\",capture_method=\"" << key.second << "\"} " << count << "\n";
    }

    out << "# HELP paystream_ledger_imbalance_minor Net debit minus credit imbalance in minor units\n";
    out << "# TYPE paystream_ledger_imbalance_minor gauge\n";
    if (ledger_imbalance_minor_.empty()) {
        out << "paystream_ledger_imbalance_minor{currency=\"INR\"} 0\n";
    } else {
        for (const auto& [ccy, val] : ledger_imbalance_minor_) {
            out << "paystream_ledger_imbalance_minor{currency=\"" << ccy << "\"} " << val << "\n";
        }
    }

    out << "# HELP paystream_circuitbreaker_state Current circuit breaker state (1 = active)\n";
    out << "# TYPE paystream_circuitbreaker_state gauge\n";
    static const char* kStates[] = {"closed", "open", "half_open"};
    for (const auto& [name, active] : cb_state_) {
        for (const char* st : kStates) {
            out << "paystream_circuitbreaker_state{name=\"" << name << "\",state=\"" << st << "\"} "
                << (active == st ? 1 : 0) << "\n";
        }
    }

    out << "# HELP paystream_outbox_oldest_unpublished_seconds Age in seconds of oldest unpublished outbox row\n";
    out << "# TYPE paystream_outbox_oldest_unpublished_seconds gauge\n";
    out << "paystream_outbox_oldest_unpublished_seconds " << outbox_oldest_unpublished_seconds_ << "\n";

    out << "# HELP paystream_webhook_deliveries_total Webhook delivery outcomes\n";
    out << "# TYPE paystream_webhook_deliveries_total counter\n";
    static const char* kWhStatuses[] = {"delivered", "retrying", "dead_lettered", "ssrf_blocked"};
    for (const char* st : kWhStatuses) {
        auto it = webhook_deliveries_total_.find(st);
        uint64_t val = (it != webhook_deliveries_total_.end()) ? it->second : 0;
        out << "paystream_webhook_deliveries_total{status=\"" << st << "\"} " << val << "\n";
    }

    out << "# HELP paystream_recon_open_breaks Open reconciliation breaks by type\n";
    out << "# TYPE paystream_recon_open_breaks gauge\n";
    for (const auto& [btype, cnt] : recon_open_breaks_) {
        out << "paystream_recon_open_breaks{break_type=\"" << btype << "\"} " << cnt << "\n";
    }

    return out.str();
}

} // namespace paystream::common
