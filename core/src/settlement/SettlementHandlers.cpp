#include "settlement/SettlementHandlers.hpp"
#include "common/TraceContext.hpp"
#include "common/UuidV7.hpp"
#include "domain/Errors.hpp"

#include <nlohmann/json.hpp>
#include <set>

namespace paystream::settlement {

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

void writeJson(httplib::Response& res, int status, const nlohmann::json& body, const std::string& requestId) {
    res.set_header("X-Request-Id", requestId);
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

void handleError(
    const std::exception& ex,
    httplib::Response& res,
    const std::string& requestId,
    const common::Logger& logger,
    const common::LogContext& ctx
) {
    if (const auto* apiErr = dynamic_cast<const domain::ApiError*>(&ex)) {
        writeJson(res, apiErr->httpStatus(), apiErr->toEnvelope(requestId), requestId);
        return;
    }
    logger.error("unhandled_settlement_handler_exception", {{"error", ex.what()}}, ctx);
    writeJson(res, 500, domain::ApiError::internalError("Internal server error").toEnvelope(requestId), requestId);
}

} // namespace

SettlementHandlers::SettlementHandlers(SettlementService& service, common::Logger& logger)
    : service_(service), logger_(logger) {}

void SettlementHandlers::registerRoutes(httplib::Server& server) {
    server.Post("/internal/v1/settlements/run", [this](const httplib::Request& req, httplib::Response& res) {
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
            for (auto it = body.begin(); it != body.end(); ++it) {
                if (it.key() != "settlement_date") {
                    throw domain::ApiError::validationFailed("Unexpected field: " + it.key());
                }
            }
            if (!body.contains("settlement_date") || !body["settlement_date"].is_string()) {
                throw domain::ApiError::validationFailed("settlement_date is required (YYYY-MM-DD)");
            }

            std::string dateStr = body["settlement_date"].get<std::string>();
            auto rows = service_.runForDate(dateStr, merchantId);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& s : rows) arr.push_back(s.toJson());
            writeJson(res, 200, arr, requestId);
        } catch (const std::exception& ex) {
            handleError(ex, res, requestId, logger_, ctx);
        }
    });

    server.Get("/internal/v1/settlements", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext ctx{trace.trace_id, requestId, "", ""};

        try {
            std::string merchantId = requireMerchantId(req);
            ctx.merchant_id = merchantId;
            auto rows = service_.listByMerchant(merchantId);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& s : rows) arr.push_back(s.toJson());
            writeJson(res, 200, arr, requestId);
        } catch (const std::exception& ex) {
            handleError(ex, res, requestId, logger_, ctx);
        }
    });
}

} // namespace paystream::settlement
