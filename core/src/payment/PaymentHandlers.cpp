#include "payment/PaymentHandlers.hpp"
#include "common/TraceContext.hpp"
#include "common/UuidV7.hpp"
#include "domain/Errors.hpp"
#include "domain/MoneyMath.hpp"
#include "domain/PaymentDtos.hpp"
#include "domain/PaymentStatus.hpp"

#include <nlohmann/json.hpp>
#include <openssl/sha.h>
#include <set>
#include <stdexcept>

namespace paystream::payment {

namespace {

std::string sha256Hex(const std::string& input) {
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(input.data()), input.size(), hash);
    static const char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(SHA256_DIGEST_LENGTH * 2);
    for (unsigned char b : hash) {
        out.push_back(hex[(b >> 4) & 0x0F]);
        out.push_back(hex[b & 0x0F]);
    }
    return out;
}

nlohmann::json sortJsonKeys(const nlohmann::json& value) {
    if (value.is_object()) {
        // nlohmann::json::object() uses std::map internally, so keys are sorted alphabetically.
        nlohmann::json out = nlohmann::json::object();
        for (auto it = value.begin(); it != value.end(); ++it) {
            out[it.key()] = sortJsonKeys(it.value());
        }
        return out;
    }
    if (value.is_array()) {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& item : value) {
            out.push_back(sortJsonKeys(item));
        }
        return out;
    }
    return value;
}

std::string computeFallbackRequestHash(const std::string& method, const std::string& path, const nlohmann::json& body) {
    nlohmann::json normalized = body.is_null() ? nlohmann::json::object() : sortJsonKeys(body);
    return sha256Hex(method + ":" + path + ":" + normalized.dump());
}

std::string getHeaderOrEmpty(const httplib::Request& req, const char* name) {
    if (req.has_header(name)) {
        return req.get_header_value(name);
    }
    return "";
}

std::string requireMerchantId(const httplib::Request& req) {
    std::string mid = getHeaderOrEmpty(req, "X-Merchant-Id");
    if (!common::UuidV7::isValidUuid(mid)) {
        throw domain::ApiError::validationFailed("Valid X-Merchant-Id UUID header is required");
    }
    return common::UuidV7::normalizeLower(mid);
}

std::string requireUuidParam(const std::string& val, const char* name) {
    if (!common::UuidV7::isValidUuid(val)) {
        throw domain::ApiError::validationFailed(std::string("Invalid UUID path parameter: ") + name);
    }
    return common::UuidV7::normalizeLower(val);
}

std::string requireIdempotencyKey(const httplib::Request& req) {
    std::string key = getHeaderOrEmpty(req, "X-Idempotency-Key");
    if (key.empty() || key.size() > 128) {
        throw domain::ApiError::validationFailed("X-Idempotency-Key header is required (1..128 chars)");
    }
    return key;
}

std::string resolveRequestHash(const httplib::Request& req, const nlohmann::json& parsedBody) {
    std::string h = getHeaderOrEmpty(req, "X-Request-Hash");
    if (!h.empty()) {
        if (h.size() != 64) {
            throw domain::ApiError::validationFailed("X-Request-Hash must be 64 hex chars");
        }
        return h;
    }
    return computeFallbackRequestHash(req.method, req.path, parsedBody);
}

nlohmann::json parseJsonObjectBody(const std::string& rawBody, bool allowEmpty) {
    if (rawBody.empty()) {
        if (allowEmpty) return nlohmann::json::object();
        throw domain::ApiError::validationFailed("Request body must be a JSON object");
    }
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(rawBody);
    } catch (...) {
        throw domain::ApiError::validationFailed("Malformed JSON request body");
    }
    if (!j.is_object()) {
        throw domain::ApiError::validationFailed("Request body must be a JSON object");
    }
    return j;
}

void rejectUnknownFields(const nlohmann::json& j, const std::set<std::string>& allowed) {
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (allowed.find(it.key()) == allowed.end()) {
            throw domain::ApiError::validationFailed("Unexpected field: " + it.key());
        }
    }
}

domain::CreatePaymentRequest parseCreatePaymentRequest(const std::string& rawBody) {
    auto j = parseJsonObjectBody(rawBody, false);
    rejectUnknownFields(j, {"order_reference", "amount_minor", "currency", "capture_method", "payment_token", "metadata"});

    if (!j.contains("order_reference") || !j["order_reference"].is_string()) {
        throw domain::ApiError::validationFailed("order_reference must be a string");
    }
    if (!j.contains("amount_minor") || !j["amount_minor"].is_number_integer() || j["amount_minor"].is_boolean()) {
        throw domain::ApiError::validationFailed("amount_minor must be an integer");
    }
    if (!j.contains("currency") || !j["currency"].is_string()) {
        throw domain::ApiError::validationFailed("currency must be a 3-letter ISO-4217 string");
    }
    if (!j.contains("payment_token") || !j["payment_token"].is_string()) {
        throw domain::ApiError::validationFailed("payment_token must be a string");
    }

    domain::CreatePaymentRequest req;
    req.order_reference = j["order_reference"].get<std::string>();
    req.amount_minor = j["amount_minor"].get<int64_t>();
    req.currency = j["currency"].get<std::string>();
    req.payment_token = j["payment_token"].get<std::string>();

    if (j.contains("capture_method") && !j["capture_method"].is_null()) {
        if (!j["capture_method"].is_string()) {
            throw domain::ApiError::validationFailed("capture_method must be AUTOMATIC or MANUAL");
        }
        req.capture_method = domain::parseCaptureMethod(j["capture_method"].get<std::string>());
    }
    if (j.contains("metadata") && !j["metadata"].is_null()) {
        if (!j["metadata"].is_object()) {
            throw domain::ApiError::validationFailed("metadata must be a JSON object");
        }
        req.metadata = j["metadata"];
    }

    domain::MoneyMath::validatePositiveMinor(req.amount_minor, "amount_minor");
    domain::MoneyMath::validateCurrency(req.currency);
    return req;
}

domain::CapturePaymentRequest parseCapturePaymentRequest(const std::string& rawBody) {
    auto j = parseJsonObjectBody(rawBody, true);
    rejectUnknownFields(j, {"amount_minor"});

    domain::CapturePaymentRequest req;
    if (j.contains("amount_minor") && !j["amount_minor"].is_null()) {
        if (!j["amount_minor"].is_number_integer() || j["amount_minor"].is_boolean()) {
            throw domain::ApiError::validationFailed("amount_minor must be a positive integer");
        }
        int64_t amt = j["amount_minor"].get<int64_t>();
        domain::MoneyMath::validatePositiveMinor(amt, "amount_minor");
        req.amount_minor = amt;
    }
    return req;
}

domain::RefundPaymentRequest parseRefundPaymentRequest(const std::string& rawBody) {
    auto j = parseJsonObjectBody(rawBody, false);
    rejectUnknownFields(j, {"amount_minor", "reason"});

    if (!j.contains("amount_minor") || !j["amount_minor"].is_number_integer() || j["amount_minor"].is_boolean()) {
        throw domain::ApiError::validationFailed("amount_minor must be a positive integer");
    }

    domain::RefundPaymentRequest req;
    req.amount_minor = j["amount_minor"].get<int64_t>();
    domain::MoneyMath::validatePositiveMinor(req.amount_minor, "amount_minor");

    if (j.contains("reason") && !j["reason"].is_null()) {
        if (!j["reason"].is_string()) {
            throw domain::ApiError::validationFailed("reason must be a string");
        }
        std::string r = j["reason"].get<std::string>();
        if (r.size() > 256) {
            throw domain::ApiError::validationFailed("reason must be at most 256 characters");
        }
        req.reason = std::move(r);
    }
    return req;
}

void writeJsonResponse(
    httplib::Response& res,
    int status,
    const nlohmann::json& body,
    const std::string& requestId,
    std::optional<bool> idempotentReplay = std::nullopt,
    std::optional<int> retryAfterSec = std::nullopt
) {
    res.set_header("X-Request-Id", requestId);
    if (idempotentReplay.has_value()) {
        res.set_header("X-Idempotent-Replay", *idempotentReplay ? "true" : "false");
    }
    if (retryAfterSec.has_value()) {
        res.set_header("Retry-After", std::to_string(*retryAfterSec));
    }
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

void handleException(
    const std::exception& ex,
    httplib::Response& res,
    const std::string& requestId,
    const common::Logger& logger,
    const common::LogContext& logCtx,
    bool isMutatingIdempotent
) {
    if (const auto* apiErr = dynamic_cast<const domain::ApiError*>(&ex)) {
        writeJsonResponse(
            res,
            apiErr->httpStatus(),
            apiErr->toEnvelope(requestId),
            requestId,
            isMutatingIdempotent ? std::optional<bool>(false) : std::nullopt,
            apiErr->retryAfterSec()
        );
        return;
    }

    logger.error("unhandled_request_exception", {{"error", ex.what()}}, logCtx);
    auto internal = domain::ApiError::internalError("Internal server error");
    writeJsonResponse(
        res,
        500,
        internal.toEnvelope(requestId),
        requestId,
        isMutatingIdempotent ? std::optional<bool>(false) : std::nullopt
    );
}

} // namespace

PaymentHandlers::PaymentHandlers(
    PaymentService& paymentService,
    db::PgPool& pool,
    const common::Config& cfg,
    common::MetricsRegistry& metrics,
    common::Logger& logger
)
    : service_(paymentService),
      pool_(pool),
      cfg_(cfg),
      metrics_(metrics),
      logger_(logger) {}

void PaymentHandlers::registerHealthRoutes(
    httplib::Server& server,
    db::PgPool& pool,
    const std::string& serviceName,
    common::MetricsRegistry& metrics
) {
    server.Get("/healthz", [serviceName](const httplib::Request&, httplib::Response& res) {
        nlohmann::json body = {{"status", "ok"}, {"service", serviceName}};
        res.status = 200;
        res.set_content(body.dump(), "application/json");
    });

    server.Get("/readyz", [&pool, serviceName](const httplib::Request&, httplib::Response& res) {
        if (pool.ping()) {
            nlohmann::json body = {{"status", "ok"}, {"service", serviceName}};
            res.status = 200;
            res.set_content(body.dump(), "application/json");
        } else {
            nlohmann::json body = {{"status", "unavailable"}, {"service", serviceName}};
            res.status = 503;
            res.set_content(body.dump(), "application/json");
        }
    });

    server.Get("/metrics", [&metrics](const httplib::Request&, httplib::Response& res) {
        res.status = 200;
        res.set_content(metrics.renderPrometheus(), "text/plain; version=0.0.4; charset=utf-8");
    });
}

void PaymentHandlers::registerRoutes(httplib::Server& server) {
    registerHealthRoutes(server, pool_, "paystream-core-api", metrics_);

    // Internal auth lookup
    server.Get("/internal/v1/auth/keys/lookup", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext logCtx{trace.trace_id, requestId, "", ""};

        try {
            if (!req.has_param("prefix")) {
                throw domain::ApiError::validationFailed("prefix query parameter is required");
            }
            std::string prefix = req.get_param_value("prefix");
            if (prefix.empty()) {
                throw domain::ApiError::validationFailed("prefix query parameter must not be empty");
            }
            auto found = service_.lookupAuthKey(prefix);
            if (!found) {
                throw domain::ApiError::resourceNotFound("API key prefix not found");
            }
            writeJsonResponse(res, 200, found->toJson(), requestId);
        } catch (const std::exception& ex) {
            handleException(ex, res, requestId, logger_, logCtx, false);
        }
    });

    // POST /internal/v1/payments
    server.Post("/internal/v1/payments", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext logCtx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            logCtx.merchant_id = merchantId;
            std::string idempotencyKey = requireIdempotencyKey(req);
            auto bodyJson = parseJsonObjectBody(req.body, false);
            std::string requestHash = resolveRequestHash(req, bodyJson);
            auto parsedReq = parseCreatePaymentRequest(req.body);

            auto resp = service_.createPayment(
                merchantId, idempotencyKey, requestHash, requestId, trace.traceparent, parsedReq
            );
            writeJsonResponse(res, resp.status, resp.body, requestId, resp.idempotent_replay, resp.retry_after_sec);
        } catch (const std::exception& ex) {
            handleException(ex, res, requestId, logger_, logCtx, true);
        }
    });

    // GET /internal/v1/payments
    server.Get("/internal/v1/payments", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext logCtx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            logCtx.merchant_id = merchantId;

            std::optional<std::string> statusFilter;
            if (req.has_param("status")) {
                std::string st = req.get_param_value("status");
                if (!st.empty()) statusFilter = st;
            }

            int limit = 50;
            if (req.has_param("limit")) {
                std::string limitStr = req.get_param_value("limit");
                if (!limitStr.empty()) {
                    try {
                        size_t idx = 0;
                        limit = std::stoi(limitStr, &idx);
                        if (idx != limitStr.size()) {
                            throw std::invalid_argument("trailing chars");
                        }
                    } catch (...) {
                        throw domain::ApiError::validationFailed("limit must be an integer between 1 and 100");
                    }
                }
            }

            std::optional<std::string> cursorToken;
            if (req.has_param("cursor")) {
                std::string c = req.get_param_value("cursor");
                if (!c.empty()) cursorToken = c;
            }

            std::optional<int> offsetParam;
            if (req.has_param("offset")) {
                std::string offStr = req.get_param_value("offset");
                if (!offStr.empty()) {
                    try {
                        size_t idx = 0;
                        int offVal = std::stoi(offStr, &idx);
                        if (idx != offStr.size()) {
                            throw std::invalid_argument("trailing chars");
                        }
                        offsetParam = offVal;
                    } catch (...) {
                        throw domain::ApiError::validationFailed("offset must be a non-negative integer");
                    }
                }
            }

            auto listDto = service_.listPayments(merchantId, statusFilter, limit, cursorToken, offsetParam);
            writeJsonResponse(res, 200, listDto.toJson(), requestId);
        } catch (const std::exception& ex) {
            handleException(ex, res, requestId, logger_, logCtx, false);
        }
    });

    // POST /internal/v1/payments/:id/capture
    server.Post(R"(/internal/v1/payments/([^/]+)/capture)", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext logCtx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            std::string paymentId = requireUuidParam(req.matches[1].str(), "id");
            logCtx.merchant_id = merchantId;
            logCtx.payment_id = paymentId;

            std::string idempotencyKey = requireIdempotencyKey(req);
            auto bodyJson = parseJsonObjectBody(req.body, true);
            std::string requestHash = resolveRequestHash(req, bodyJson);
            auto parsedReq = parseCapturePaymentRequest(req.body);

            auto resp = service_.capturePayment(
                merchantId, paymentId, idempotencyKey, requestHash, requestId, trace.traceparent, parsedReq
            );
            writeJsonResponse(res, resp.status, resp.body, requestId, resp.idempotent_replay, resp.retry_after_sec);
        } catch (const std::exception& ex) {
            handleException(ex, res, requestId, logger_, logCtx, true);
        }
    });

    // POST /internal/v1/payments/:id/void
    server.Post(R"(/internal/v1/payments/([^/]+)/void)", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext logCtx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            std::string paymentId = requireUuidParam(req.matches[1].str(), "id");
            logCtx.merchant_id = merchantId;
            logCtx.payment_id = paymentId;

            std::string idempotencyKey = requireIdempotencyKey(req);
            auto bodyJson = parseJsonObjectBody(req.body, true);
            std::string requestHash = resolveRequestHash(req, bodyJson);

            auto resp = service_.voidPayment(
                merchantId, paymentId, idempotencyKey, requestHash, requestId, trace.traceparent
            );
            writeJsonResponse(res, resp.status, resp.body, requestId, resp.idempotent_replay, resp.retry_after_sec);
        } catch (const std::exception& ex) {
            handleException(ex, res, requestId, logger_, logCtx, true);
        }
    });

    // POST /internal/v1/payments/:id/refunds
    server.Post(R"(/internal/v1/payments/([^/]+)/refunds)", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext logCtx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            std::string paymentId = requireUuidParam(req.matches[1].str(), "id");
            logCtx.merchant_id = merchantId;
            logCtx.payment_id = paymentId;

            std::string idempotencyKey = requireIdempotencyKey(req);
            auto bodyJson = parseJsonObjectBody(req.body, false);
            std::string requestHash = resolveRequestHash(req, bodyJson);
            auto parsedReq = parseRefundPaymentRequest(req.body);

            auto resp = service_.refundPayment(
                merchantId, paymentId, idempotencyKey, requestHash, requestId, trace.traceparent, parsedReq
            );
            writeJsonResponse(res, resp.status, resp.body, requestId, resp.idempotent_replay, resp.retry_after_sec);
        } catch (const std::exception& ex) {
            handleException(ex, res, requestId, logger_, logCtx, true);
        }
    });

    // GET /internal/v1/payments/:id/events
    server.Get(R"(/internal/v1/payments/([^/]+)/events)", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext logCtx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            std::string paymentId = requireUuidParam(req.matches[1].str(), "id");
            logCtx.merchant_id = merchantId;
            logCtx.payment_id = paymentId;

            auto events = service_.getPaymentEvents(merchantId, paymentId);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& ev : events) {
                arr.push_back(ev.toJson());
            }
            writeJsonResponse(res, 200, arr, requestId);
        } catch (const std::exception& ex) {
            handleException(ex, res, requestId, logger_, logCtx, false);
        }
    });

    // GET /internal/v1/payments/:id/ledger
    server.Get(R"(/internal/v1/payments/([^/]+)/ledger)", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext logCtx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            std::string paymentId = requireUuidParam(req.matches[1].str(), "id");
            logCtx.merchant_id = merchantId;
            logCtx.payment_id = paymentId;

            auto txns = service_.getPaymentLedger(merchantId, paymentId);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& t : txns) {
                arr.push_back(t.toJson());
            }
            writeJsonResponse(res, 200, arr, requestId);
        } catch (const std::exception& ex) {
            handleException(ex, res, requestId, logger_, logCtx, false);
        }
    });

    // GET /internal/v1/payments/:id
    server.Get(R"(/internal/v1/payments/([^/]+))", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext logCtx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            std::string paymentId = requireUuidParam(req.matches[1].str(), "id");
            logCtx.merchant_id = merchantId;
            logCtx.payment_id = paymentId;

            auto dto = service_.getPayment(merchantId, paymentId);
            writeJsonResponse(res, 200, dto.toJson(), requestId);
        } catch (const std::exception& ex) {
            handleException(ex, res, requestId, logger_, logCtx, false);
        }
    });
}

} // namespace paystream::payment
