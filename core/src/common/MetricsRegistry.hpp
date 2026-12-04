#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <string>

namespace paystream::common {

class MetricsRegistry {
public:
    void incPaymentsTotal(const std::string& status, const std::string& captureMethod);
    void setLedgerImbalance(const std::string& currency, int64_t imbalanceMinor);
    void setCircuitBreakerState(const std::string& name, const std::string& activeState);
    void setOutboxOldestUnpublished(double seconds);
    void incWebhookDelivery(const std::string& status);
    void setReconOpenBreaks(const std::string& breakType, int64_t count);

    std::string renderPrometheus() const;

private:
    mutable std::mutex mutex_;
    std::map<std::pair<std::string, std::string>, uint64_t> payments_total_;
    std::map<std::string, int64_t> ledger_imbalance_minor_;
    std::map<std::string, std::string> cb_state_{{"acquirer", "closed"}};
    double outbox_oldest_unpublished_seconds_ = 0.0;
    std::map<std::string, uint64_t> webhook_deliveries_total_;
    std::map<std::string, int64_t> recon_open_breaks_;
};

} // namespace paystream::common
