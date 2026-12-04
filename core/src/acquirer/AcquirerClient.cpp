#include "acquirer/AcquirerClient.hpp"

#include <algorithm>
#include <chrono>
#include <httplib.h>
#include <nlohmann/json.hpp>
#include <random>
#include <stdexcept>
#include <thread>

namespace paystream::acquirer {

namespace {

void parseHttpUrl(const std::string& url, bool& isHttps, std::string& host, int& port, std::string& basePath) {
    std::string rest = url;
    if (rest.rfind("https://", 0) == 0) {
        isHttps = true;
        rest = rest.substr(8);
        port = 443;
    } else if (rest.rfind("http://", 0) == 0) {
        isHttps = false;
        rest = rest.substr(7);
        port = 80;
    } else {
        throw std::invalid_argument("Unsupported ACQUIRER_BASE_URL scheme: " + url);
    }

    size_t slashPos = rest.find('/');
    std::string hostPort = (slashPos == std::string::npos) ? rest : rest.substr(0, slashPos);
    basePath = (slashPos == std::string::npos) ? "" : rest.substr(slashPos);
    while (!basePath.empty() && basePath.back() == '/') {
        basePath.pop_back();
    }

    if (!hostPort.empty() && hostPort.front() == '[') {
        size_t closeBracket = hostPort.find(']');
        if (closeBracket == std::string::npos) {
            throw std::invalid_argument("Malformed IPv6 host in URL: " + url);
        }
        host = hostPort.substr(1, closeBracket - 1);
        if (closeBracket + 1 < hostPort.size() && hostPort[closeBracket + 1] == ':') {
            port = std::stoi(hostPort.substr(closeBracket + 2));
        }
    } else {
        size_t colonPos = hostPort.rfind(':');
        if (colonPos != std::string::npos) {
            host = hostPort.substr(0, colonPos);
            port = std::stoi(hostPort.substr(colonPos + 1));
        } else {
            host = hostPort;
        }
    }
}

bool isConnectFailure(httplib::Error err) {
    return err == httplib::Error::Connection ||
           err == httplib::Error::ConnectionTimeout ||
           err == httplib::Error::BindIPAddress ||
           err == httplib::Error::ProxyConnection ||
           err == httplib::Error::SSLConnection;
}

std::pair<std::string, std::string> extractSimError(const std::string& body, const std::string& fallbackCode, const std::string& fallbackMsg) {
    try {
        auto j = nlohmann::json::parse(body);
        std::string code = fallbackCode;
        std::string msg = fallbackMsg;
        if (j.contains("decline_code") && j["decline_code"].is_string()) {
            code = j["decline_code"].get<std::string>();
        } else if (j.contains("error") && j["error"].is_string()) {
            code = j["error"].get<std::string>();
        }
        if (j.contains("decline_message") && j["decline_message"].is_string()) {
            msg = j["decline_message"].get<std::string>();
        } else if (j.contains("message") && j["message"].is_string()) {
            msg = j["message"].get<std::string>();
        }
        return {code, msg};
    } catch (...) {
        return {fallbackCode, fallbackMsg};
    }
}

} // namespace

AcquirerClient::AcquirerClient(
    const common::Config& cfg,
    common::MetricsRegistry* metrics,
    common::Logger* logger
)
    : base_url_(cfg.acquirer_base_url),
      connect_timeout_ms_(cfg.acquirer_connect_timeout_ms),
      read_timeout_ms_(cfg.acquirer_read_timeout_ms),
      bulkhead_(cfg.acquirer_max_concurrent, cfg.acquirer_bulkhead_wait_ms),
      cb_(
          CircuitBreakerConfig{
              cfg.cb_window_size,
              cfg.cb_min_calls,
              cfg.cb_failure_rate_pct,
              cfg.cb_slow_call_ms,
              cfg.cb_slow_rate_pct,
              cfg.cb_open_wait_sec,
              cfg.cb_half_open_calls
          },
          [] { return std::chrono::steady_clock::now(); },
          [metrics](const std::string& st) {
              if (metrics) metrics->setCircuitBreakerState("acquirer", st);
          }
      ),
      metrics_(metrics),
      logger_(logger) {
    parseHttpUrl(base_url_, is_https_, host_, port_, base_path_);
    if (metrics_) {
        metrics_->setCircuitBreakerState("acquirer", cb_.stateString());
    }
}

AcquirerClient::HttpCallResult AcquirerClient::postJsonOnce(
    const std::string& path,
    const std::string& jsonBody,
    const std::string& traceparent
) const {
    auto start = std::chrono::steady_clock::now();
    HttpCallResult out;

    // Fresh per-call httplib::Client — never shared across threads.
    std::unique_ptr<httplib::Client> cli;
    if (is_https_) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        cli = std::make_unique<httplib::Client>(std::string("https://") + host_ + ":" + std::to_string(port_));
#else
        cli = std::make_unique<httplib::Client>(host_, port_);
#endif
    } else {
        cli = std::make_unique<httplib::Client>(host_, port_);
    }

    cli->set_connection_timeout(connect_timeout_ms_ / 1000, (connect_timeout_ms_ % 1000) * 1000);
    cli->set_read_timeout(read_timeout_ms_ / 1000, (read_timeout_ms_ % 1000) * 1000);
    cli->set_write_timeout(read_timeout_ms_ / 1000, (read_timeout_ms_ % 1000) * 1000);
    cli->set_keep_alive(false);

    httplib::Headers headers;
    if (!traceparent.empty()) {
        headers.emplace("traceparent", traceparent);
    }

    std::string fullPath = base_path_ + path;
    auto res = cli->Post(fullPath, headers, jsonBody, "application/json");
    auto end = std::chrono::steady_clock::now();
    out.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

    if (res) {
        out.transport_ok = true;
        out.status = res->status;
        out.body = std::move(res->body);
    } else {
        auto err = res.error();
        if (err == httplib::Error::Read) {
            out.read_timeout = true;
        } else if (isConnectFailure(err)) {
            out.connect_failure = true;
        } else {
            out.read_timeout = true;
        }
    }
    return out;
}

AcquirerClient::HttpCallResult AcquirerClient::getOnce(
    const std::string& path,
    const std::string& traceparent
) const {
    auto start = std::chrono::steady_clock::now();
    HttpCallResult out;

    std::unique_ptr<httplib::Client> cli;
    if (is_https_) {
        cli = std::make_unique<httplib::Client>(std::string("https://") + host_ + ":" + std::to_string(port_));
    } else {
        cli = std::make_unique<httplib::Client>(host_, port_);
    }
    cli->set_connection_timeout(connect_timeout_ms_ / 1000, (connect_timeout_ms_ % 1000) * 1000);
    cli->set_read_timeout(read_timeout_ms_ / 1000, (read_timeout_ms_ % 1000) * 1000);
    cli->set_keep_alive(false);

    httplib::Headers headers;
    if (!traceparent.empty()) {
        headers.emplace("traceparent", traceparent);
    }

    std::string fullPath = base_path_ + path;
    auto res = cli->Get(fullPath, headers);
    auto end = std::chrono::steady_clock::now();
    out.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

    if (res) {
        out.transport_ok = true;
        out.status = res->status;
        out.body = std::move(res->body);
    } else {
        auto err = res.error();
        if (err == httplib::Error::Read) {
            out.read_timeout = true;
        } else if (isConnectFailure(err)) {
            out.connect_failure = true;
        } else {
            out.read_timeout = true;
        }
    }
    return out;
}

AcquirerClient::HttpCallResult AcquirerClient::postJsonWithRetries(
    const std::string& path,
    const std::string& jsonBody,
    const std::string& traceparent
) {
    constexpr int kMaxAttempts = 3;
    int baseBackoffMs = 150;
    thread_local std::mt19937 rng(std::random_device{}());

    HttpCallResult lastResult;
    for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
        lastResult = postJsonOnce(path, jsonBody, traceparent);

        bool retryable = false;
        if (!lastResult.transport_ok) {
            // ONLY retry on connection failure; NEVER retry on read timeout!
            retryable = lastResult.connect_failure;
        } else if (lastResult.status == 502 || lastResult.status == 503 || lastResult.status == 504) {
            retryable = true;
        }

        if (!retryable || attempt == kMaxAttempts) {
            break;
        }

        std::uniform_int_distribution<int> jitterDist(80, 120);
        int delayMs = (baseBackoffMs * jitterDist(rng)) / 100;
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
        baseBackoffMs *= 2;
    }
    return lastResult;
}

AcquirerAuthorizeResult AcquirerClient::authorize(
    const std::string& acquirerRef,
    int64_t amountMinor,
    const std::string& currency,
    const std::string& paymentToken,
    const std::string& captureMethod,
    int32_t feeBps,
    const std::string& traceparent
) {
    AcquirerAuthorizeResult result;
    if (!cb_.allowRequest()) {
        result.outcome = AcquirerOutcome::CIRCUIT_OPEN;
        result.error_code = "acquirer_unavailable";
        result.error_message = "Acquirer circuit breaker is open";
        return result;
    }

    Bulkhead::Guard bhGuard(bulkhead_);
    if (!bhGuard.acquired()) {
        // Release half-open slot cleanly? Actually CB already counted allowRequest; record neutral or failed?
        // Bulkhead full shouldn't distort CB permanently, but in HALF_OPEN we must release slot.
        if (cb_.state() == CircuitState::HALF_OPEN) {
            cb_.recordOutcome(true, 0);
        }
        result.outcome = AcquirerOutcome::BULKHEAD_FULL;
        result.error_code = "acquirer_unavailable";
        result.error_message = "Acquirer concurrency bulkhead exhausted";
        return result;
    }

    nlohmann::json payload = {
        {"acquirer_ref", acquirerRef},
        {"amount_minor", amountMinor},
        {"currency", currency},
        {"payment_token", paymentToken},
        {"capture_method", captureMethod},
        {"fee_bps", feeBps}
    };

    auto httpRes = postJsonWithRetries("/sim/authorize", payload.dump(), traceparent);

    if (!httpRes.transport_ok) {
        cb_.recordOutcome(true, httpRes.duration_ms);
        if (httpRes.read_timeout) {
            result.outcome = AcquirerOutcome::READ_TIMEOUT;
            result.error_code = "acquirer_timeout";
            result.error_message = "Acquirer read timeout; payment retained for inquiry";
        } else {
            result.outcome = AcquirerOutcome::HARD_ERROR;
            result.error_code = "acquirer_unavailable";
            result.error_message = "Acquirer connection failed";
        }
        return result;
    }

    if (httpRes.status == 200) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        try {
            auto j = nlohmann::json::parse(httpRes.body);
            result.outcome = AcquirerOutcome::SUCCESS;
            result.status = j.value("status", captureMethod == "AUTOMATIC" ? "CAPTURED" : "APPROVED");
            result.captured_minor = j.value("captured_minor", captureMethod == "AUTOMATIC" ? amountMinor : int64_t{0});
        } catch (...) {
            result.outcome = AcquirerOutcome::SUCCESS;
            result.status = (captureMethod == "AUTOMATIC" ? "CAPTURED" : "APPROVED");
            result.captured_minor = (captureMethod == "AUTOMATIC" ? amountMinor : 0);
        }
        return result;
    }

    if (httpRes.status == 402) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        auto [code, msg] = extractSimError(httpRes.body, "card_declined", "Card declined by acquirer");
        result.outcome = AcquirerOutcome::DECLINED;
        result.status = "DECLINED";
        result.error_code = code;
        result.error_message = msg;
        return result;
    }

    if (httpRes.status == 504) {
        cb_.recordOutcome(true, httpRes.duration_ms);
        result.outcome = AcquirerOutcome::READ_TIMEOUT;
        result.error_code = "acquirer_timeout";
        result.error_message = "Acquirer gateway timeout";
        return result;
    }

    // 500 / 502 / 503 or unexpected
    cb_.recordOutcome(true, httpRes.duration_ms);
    auto [code, msg] = extractSimError(httpRes.body, "acquirer_unavailable", "Acquirer returned error");
    result.outcome = AcquirerOutcome::HARD_ERROR;
    result.error_code = code;
    result.error_message = msg;
    if (logger_) {
        logger_->warn("acquirer_authorize_hard_error", {
            {"acquirer_ref", acquirerRef},
            {"http_status", httpRes.status},
            {"error_code", code}
        });
    }
    return result;
}

AcquirerCaptureResult AcquirerClient::capture(
    const std::string& acquirerRef,
    std::optional<int64_t> amountMinor,
    int32_t feeBps,
    const std::string& traceparent
) {
    AcquirerCaptureResult result;
    if (!cb_.allowRequest()) {
        result.outcome = AcquirerOutcome::CIRCUIT_OPEN;
        result.error_code = "acquirer_unavailable";
        result.error_message = "Acquirer circuit breaker is open";
        return result;
    }

    Bulkhead::Guard bhGuard(bulkhead_);
    if (!bhGuard.acquired()) {
        if (cb_.state() == CircuitState::HALF_OPEN) {
            cb_.recordOutcome(true, 0);
        }
        result.outcome = AcquirerOutcome::BULKHEAD_FULL;
        result.error_code = "acquirer_unavailable";
        result.error_message = "Acquirer concurrency bulkhead exhausted";
        return result;
    }

    nlohmann::json payload = {
        {"acquirer_ref", acquirerRef},
        {"fee_bps", feeBps}
    };
    if (amountMinor.has_value()) {
        payload["amount_minor"] = *amountMinor;
    }

    auto httpRes = postJsonWithRetries("/sim/capture", payload.dump(), traceparent);

    if (!httpRes.transport_ok) {
        cb_.recordOutcome(true, httpRes.duration_ms);
        result.outcome = httpRes.read_timeout ? AcquirerOutcome::READ_TIMEOUT : AcquirerOutcome::HARD_ERROR;
        result.error_code = "acquirer_unavailable";
        result.error_message = "Acquirer capture call failed or timed out";
        return result;
    }

    if (httpRes.status == 200) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        result.outcome = AcquirerOutcome::SUCCESS;
        try {
            auto j = nlohmann::json::parse(httpRes.body);
            result.captured_minor = j.value("captured_minor", amountMinor.value_or(0));
        } catch (...) {
            result.captured_minor = amountMinor.value_or(0);
        }
        return result;
    }

    if (httpRes.status == 404) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        auto [code, msg] = extractSimError(httpRes.body, "resource_not_found", "Acquirer transaction not found");
        result.outcome = AcquirerOutcome::NOT_FOUND;
        result.error_code = code;
        result.error_message = msg;
        return result;
    }
    if (httpRes.status == 409) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        auto [code, msg] = extractSimError(httpRes.body, "invalid_state_transition", "Acquirer invalid state for capture");
        result.outcome = AcquirerOutcome::INVALID_STATE;
        result.error_code = code;
        result.error_message = msg;
        return result;
    }
    if (httpRes.status == 422) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        auto [code, msg] = extractSimError(httpRes.body, "amount_exceeds_limit", "Capture amount exceeds authorized limit");
        result.outcome = AcquirerOutcome::AMOUNT_LIMIT;
        result.error_code = code;
        result.error_message = msg;
        return result;
    }

    cb_.recordOutcome(true, httpRes.duration_ms);
    auto [code, msg] = extractSimError(httpRes.body, "acquirer_unavailable", "Acquirer capture error");
    result.outcome = AcquirerOutcome::HARD_ERROR;
    result.error_code = code;
    result.error_message = msg;
    return result;
}

AcquirerVoidResult AcquirerClient::voidAuth(
    const std::string& acquirerRef,
    const std::string& traceparent
) {
    AcquirerVoidResult result;
    if (!cb_.allowRequest()) {
        result.outcome = AcquirerOutcome::CIRCUIT_OPEN;
        result.error_code = "acquirer_unavailable";
        result.error_message = "Acquirer circuit breaker is open";
        return result;
    }

    Bulkhead::Guard bhGuard(bulkhead_);
    if (!bhGuard.acquired()) {
        if (cb_.state() == CircuitState::HALF_OPEN) {
            cb_.recordOutcome(true, 0);
        }
        result.outcome = AcquirerOutcome::BULKHEAD_FULL;
        result.error_code = "acquirer_unavailable";
        result.error_message = "Acquirer concurrency bulkhead exhausted";
        return result;
    }

    nlohmann::json payload = {
        {"acquirer_ref", acquirerRef}
    };

    auto httpRes = postJsonWithRetries("/sim/void", payload.dump(), traceparent);

    if (!httpRes.transport_ok) {
        cb_.recordOutcome(true, httpRes.duration_ms);
        result.outcome = httpRes.read_timeout ? AcquirerOutcome::READ_TIMEOUT : AcquirerOutcome::HARD_ERROR;
        result.error_code = "acquirer_unavailable";
        result.error_message = "Acquirer void call failed or timed out";
        return result;
    }

    if (httpRes.status == 200) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        result.outcome = AcquirerOutcome::SUCCESS;
        return result;
    }
    if (httpRes.status == 404) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        auto [code, msg] = extractSimError(httpRes.body, "resource_not_found", "Acquirer transaction not found");
        result.outcome = AcquirerOutcome::NOT_FOUND;
        result.error_code = code;
        result.error_message = msg;
        return result;
    }
    if (httpRes.status == 409) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        auto [code, msg] = extractSimError(httpRes.body, "invalid_state_transition", "Acquirer invalid state for void");
        result.outcome = AcquirerOutcome::INVALID_STATE;
        result.error_code = code;
        result.error_message = msg;
        return result;
    }

    cb_.recordOutcome(true, httpRes.duration_ms);
    auto [code, msg] = extractSimError(httpRes.body, "acquirer_unavailable", "Acquirer void error");
    result.outcome = AcquirerOutcome::HARD_ERROR;
    result.error_code = code;
    result.error_message = msg;
    return result;
}

AcquirerRefundResult AcquirerClient::refund(
    const std::string& acquirerRef,
    const std::string& refundRef,
    int64_t amountMinor,
    const std::string& currency,
    const std::string& paymentToken,
    const std::string& traceparent
) {
    AcquirerRefundResult result;
    if (!cb_.allowRequest()) {
        result.outcome = AcquirerOutcome::CIRCUIT_OPEN;
        result.error_code = "acquirer_unavailable";
        result.error_message = "Acquirer circuit breaker is open";
        return result;
    }

    Bulkhead::Guard bhGuard(bulkhead_);
    if (!bhGuard.acquired()) {
        if (cb_.state() == CircuitState::HALF_OPEN) {
            cb_.recordOutcome(true, 0);
        }
        result.outcome = AcquirerOutcome::BULKHEAD_FULL;
        result.error_code = "acquirer_unavailable";
        result.error_message = "Acquirer concurrency bulkhead exhausted";
        return result;
    }

    nlohmann::json payload = {
        {"acquirer_ref", acquirerRef},
        {"refund_ref", refundRef},
        {"amount_minor", amountMinor},
        {"currency", currency},
        {"payment_token", paymentToken}
    };

    auto httpRes = postJsonWithRetries("/sim/refund", payload.dump(), traceparent);

    if (!httpRes.transport_ok) {
        cb_.recordOutcome(true, httpRes.duration_ms);
        result.outcome = httpRes.read_timeout ? AcquirerOutcome::READ_TIMEOUT : AcquirerOutcome::HARD_ERROR;
        result.error_code = "acquirer_unavailable";
        result.error_message = "Acquirer refund call failed or timed out";
        return result;
    }

    if (httpRes.status == 200) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        result.outcome = AcquirerOutcome::SUCCESS;
        result.status = "SUCCEEDED";
        return result;
    }
    if (httpRes.status == 402) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        auto [code, msg] = extractSimError(httpRes.body, "card_declined", "Refund declined by acquirer");
        result.outcome = AcquirerOutcome::DECLINED;
        result.status = "DECLINED";
        result.error_code = code;
        result.error_message = msg;
        return result;
    }
    if (httpRes.status == 404) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        auto [code, msg] = extractSimError(httpRes.body, "resource_not_found", "Acquirer transaction not found");
        result.outcome = AcquirerOutcome::NOT_FOUND;
        result.error_code = code;
        result.error_message = msg;
        return result;
    }
    if (httpRes.status == 409) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        auto [code, msg] = extractSimError(httpRes.body, "invalid_state_transition", "Acquirer invalid state for refund");
        result.outcome = AcquirerOutcome::INVALID_STATE;
        result.error_code = code;
        result.error_message = msg;
        return result;
    }
    if (httpRes.status == 422) {
        cb_.recordOutcome(false, httpRes.duration_ms);
        auto [code, msg] = extractSimError(httpRes.body, "amount_exceeds_limit", "Refund amount exceeds limit");
        result.outcome = AcquirerOutcome::AMOUNT_LIMIT;
        result.error_code = code;
        result.error_message = msg;
        return result;
    }

    cb_.recordOutcome(true, httpRes.duration_ms);
    auto [code, msg] = extractSimError(httpRes.body, "acquirer_unavailable", "Acquirer refund error");
    result.outcome = AcquirerOutcome::HARD_ERROR;
    result.error_code = code;
    result.error_message = msg;
    return result;
}

AcquirerInquiryResult AcquirerClient::inquireAuthorization(
    const std::string& acquirerRef,
    const std::string& traceparent
) {
    AcquirerInquiryResult result;
    auto httpRes = getOnce("/sim/authorizations/" + acquirerRef, traceparent);
    if (!httpRes.transport_ok || httpRes.status != 200) {
        result.outcome = httpRes.read_timeout ? AcquirerOutcome::READ_TIMEOUT : AcquirerOutcome::HARD_ERROR;
        return result;
    }
    try {
        auto j = nlohmann::json::parse(httpRes.body);
        result.outcome = AcquirerOutcome::SUCCESS;
        result.status = j.value("status", "NOT_FOUND");
        result.captured_minor = j.value("captured_minor", int64_t{0});
        if (j.contains("decline_code") && j["decline_code"].is_string()) {
            result.decline_code = j["decline_code"].get<std::string>();
        }
    } catch (...) {
        result.outcome = AcquirerOutcome::HARD_ERROR;
    }
    return result;
}

} // namespace paystream::acquirer
