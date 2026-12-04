#pragma once

#include "db/PgPool.hpp"

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace paystream::outbox {

struct WebhookEndpointDto {
    std::string id;
    std::string merchant_id;
    std::string url;
    bool enabled = true;
    int consecutive_failures = 0;
    std::string created_at;

    nlohmann::json toJson() const {
        return nlohmann::json{
            {"id", id},
            {"merchant_id", merchant_id},
            {"url", url},
            {"enabled", enabled},
            {"consecutive_failures", consecutive_failures},
            {"created_at", created_at}
        };
    }
};

struct WebhookDeliveryDto {
    std::string id;
    int64_t outbox_event_id = 0;
    std::string endpoint_id;
    std::string merchant_id;
    std::string event_type;
    nlohmann::json payload = nlohmann::json::object();
    std::string status;
    int attempts = 0;
    std::optional<int> last_http_status;
    std::optional<std::string> last_error;
    std::string next_attempt_at;
    std::optional<std::string> delivered_at;
    std::string created_at;

    nlohmann::json toJson() const {
        return nlohmann::json{
            {"id", id},
            {"outbox_event_id", outbox_event_id},
            {"endpoint_id", endpoint_id},
            {"merchant_id", merchantIdOrEmpty()},
            {"event_type", event_type},
            {"payload", payload},
            {"status", status},
            {"attempts", attempts},
            {"last_http_status", last_http_status.has_value() ? nlohmann::json(*last_http_status) : nlohmann::json(nullptr)},
            {"last_error", last_error.has_value() ? nlohmann::json(*last_error) : nlohmann::json(nullptr)},
            {"next_attempt_at", next_attempt_at},
            {"delivered_at", delivered_at.has_value() ? nlohmann::json(*delivered_at) : nlohmann::json(nullptr)},
            {"created_at", created_at}
        };
    }

private:
    const std::string& merchantIdOrEmpty() const { return merchant_id; }
};

struct ClaimedDelivery {
    std::string id;
    int64_t outbox_event_id = 0;
    std::string endpoint_id;
    std::string merchant_id;
    std::string event_type;
    std::string payload_raw;
    std::string event_id;
    int attempts = 0;
    std::string url;
    std::string secret_current;
    std::optional<std::string> secret_previous;
};

class WebhookRepository {
public:
    std::vector<WebhookEndpointDto> listEndpoints(db::PooledConn& conn, const std::string& merchantId);
    WebhookEndpointDto createEndpoint(
        db::PooledConn& conn,
        const std::string& merchantId,
        const std::string& url,
        const std::string& secretCurrent,
        const std::optional<std::string>& secretPrevious
    );

    std::vector<WebhookDeliveryDto> listDeliveries(db::PooledConn& conn, const std::string& merchantId);
    std::optional<WebhookDeliveryDto> replayDelivery(
        db::PooledConn& conn,
        const std::string& merchantId,
        const std::string& deliveryId
    );

    std::vector<ClaimedDelivery> claimDueDeliveries(db::PgPool& pool, int limit = 50);
    void markDelivered(db::PgPool& pool, const std::string& deliveryId, const std::string& endpointId, int httpStatus);
    void markSsrfBlocked(db::PgPool& pool, const std::string& deliveryId, const std::string& endpointId, const std::string& reason);
    void markAttemptFailed(
        db::PgPool& pool,
        const std::string& deliveryId,
        const std::string& endpointId,
        int currentAttempts,
        std::optional<int> httpStatus,
        const std::string& lastError,
        const std::vector<int>& retryDelaysMs,
        bool& outDeadLettered
    );
};

} // namespace paystream::outbox
