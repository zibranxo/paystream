#include "outbox/WebhookHandlers.hpp"
#include "common/TraceContext.hpp"
#include "common/UuidV7.hpp"
#include "domain/Errors.hpp"

#include <nlohmann/json.hpp>
#include <set>

namespace paystream::outbox {

namespace {

std::string getHeaderOrEmpty(const httplib::Request& req, const char* name) {
    return req.has_header(name) ? req.get_header_value(name) : "";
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

bool isValidHttpUri(const std::string& url) {
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
        return false;
    }
    auto pos = url.find("://");
    if (pos == std::string::npos || pos + 3 >= url.size()) return false;
    std::string rest = url.substr(pos + 3);
    auto slash = rest.find('/');
    std::string authority = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    return !authority.empty();
}

void writeJson(httplib::Response& res, int status, const nlohmann::json& body, const std::string& requestId) {
    res.set_header("X-Request-Id", requestId);
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

void handleError(const std::exception& ex, httplib::Response& res, const std::string& requestId, const common::Logger& logger, const common::LogContext& ctx) {
    if (const auto* apiErr = dynamic_cast<const domain::ApiError*>(&ex)) {
        writeJson(res, apiErr->httpStatus(), apiErr->toEnvelope(requestId), requestId);
        return;
    }
    logger.error("unhandled_webhook_handler_exception", {{"error", ex.what()}}, ctx);
    writeJson(res, 500, domain::ApiError::internalError("Internal server error").toEnvelope(requestId), requestId);
}

} // namespace

WebhookHandlers::WebhookHandlers(WebhookRepository& repo, db::PgPool& pool, common::Logger& logger)
    : repo_(repo), pool_(pool), logger_(logger) {}

void WebhookHandlers::registerRoutes(httplib::Server& server) {
    server.Get("/internal/v1/webhook-endpoints", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext ctx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            ctx.merchant_id = merchantId;
            auto conn = pool_.acquire();
            auto list = repo_.listEndpoints(conn, merchantId);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& ep : list) arr.push_back(ep.toJson());
            writeJson(res, 200, arr, requestId);
        } catch (const std::exception& ex) {
            handleError(ex, res, requestId, logger_, ctx);
        }
    });

    server.Post("/internal/v1/webhook-endpoints", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext ctx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            ctx.merchant_id = merchantId;

            nlohmann::json body;
            try {
                body = nlohmann::json::parse(req.body);
            } catch (...) {
                throw domain::ApiError::validationFailed("Malformed JSON body");
            }
            if (!body.is_object()) {
                throw domain::ApiError::validationFailed("Request body must be a JSON object");
            }

            const std::set<std::string> allowed = {"url", "secret_current", "secret_previous"};
            for (auto it = body.begin(); it != body.end(); ++it) {
                if (!allowed.count(it.key())) {
                    throw domain::ApiError::validationFailed("Unexpected field: " + it.key());
                }
            }

            if (!body.contains("url") || !body["url"].is_string()) {
                throw domain::ApiError::validationFailed("url is required");
            }
            std::string url = body["url"].get<std::string>();
            if (!isValidHttpUri(url)) {
                throw domain::ApiError::validationFailed("url must be a valid http or https URI");
            }

            if (!body.contains("secret_current") || !body["secret_current"].is_string()) {
                throw domain::ApiError::validationFailed("secret_current is required");
            }
            std::string secretCurrent = body["secret_current"].get<std::string>();
            if (secretCurrent.size() < 16 || secretCurrent.size() > 256) {
                throw domain::ApiError::validationFailed("secret_current must be 16..256 characters");
            }

            std::optional<std::string> secretPrevious;
            if (body.contains("secret_previous") && !body["secret_previous"].is_null()) {
                if (!body["secret_previous"].is_string()) {
                    throw domain::ApiError::validationFailed("secret_previous must be a string");
                }
                std::string sp = body["secret_previous"].get<std::string>();
                if (sp.size() < 16 || sp.size() > 256) {
                    throw domain::ApiError::validationFailed("secret_previous must be 16..256 characters");
                }
                secretPrevious = sp;
            }

            auto conn = pool_.acquire();
            auto created = repo_.createEndpoint(conn, merchantId, url, secretCurrent, secretPrevious);
            writeJson(res, 201, created.toJson(), requestId);
        } catch (const std::exception& ex) {
            handleError(ex, res, requestId, logger_, ctx);
        }
    });

    server.Get("/internal/v1/webhook-deliveries", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext ctx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            ctx.merchant_id = merchantId;
            auto conn = pool_.acquire();
            auto list = repo_.listDeliveries(conn, merchantId);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& d : list) arr.push_back(d.toJson());
            writeJson(res, 200, arr, requestId);
        } catch (const std::exception& ex) {
            handleError(ex, res, requestId, logger_, ctx);
        }
    });

    server.Post(R"(/internal/v1/webhook-deliveries/([^/]+)/replay)", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext ctx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            std::string deliveryId = requireUuidParam(req.matches[1].str(), "id");
            ctx.merchant_id = merchantId;
            auto conn = pool_.acquire();
            auto updated = repo_.replayDelivery(conn, merchantId, deliveryId);
            if (!updated) {
                throw domain::ApiError::resourceNotFound("Webhook delivery not found");
            }
            writeJson(res, 202, updated->toJson(), requestId);
        } catch (const std::exception& ex) {
            handleError(ex, res, requestId, logger_, ctx);
        }
    });
}

} // namespace paystream::outbox
