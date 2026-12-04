#include "reconciliation/ReconciliationHandlers.hpp"
#include "common/TraceContext.hpp"
#include "common/UuidV7.hpp"
#include "domain/Errors.hpp"

#include <nlohmann/json.hpp>
#include <set>

namespace paystream::reconciliation {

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
    logger.error("unhandled_recon_handler_exception", {{"error", ex.what()}}, ctx);
    writeJson(res, 500, domain::ApiError::internalError("Internal server error").toEnvelope(requestId), requestId);
}

} // namespace

ReconciliationHandlers::ReconciliationHandlers(ReconciliationService& service, common::Logger& logger)
    : service_(service), logger_(logger) {}

void ReconciliationHandlers::registerRoutes(httplib::Server& server) {
    server.Post("/internal/v1/reconciliation/run", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext ctx{trace.trace_id, requestId, "", ""};

        try {
            ctx.merchant_id = requireMerchantId(req);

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

            auto runDto = service_.runForDate(body["settlement_date"].get<std::string>());
            writeJson(res, 200, runDto.toJson(), requestId);
        } catch (const std::exception& ex) {
            handleError(ex, res, requestId, logger_, ctx);
        }
    });

    server.Get("/internal/v1/reconciliation/runs", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext ctx{trace.trace_id, requestId, "", ""};

        try {
            ctx.merchant_id = requireMerchantId(req);
            auto runs = service_.listRuns();
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& r : runs) arr.push_back(r.toJson());
            writeJson(res, 200, arr, requestId);
        } catch (const std::exception& ex) {
            handleError(ex, res, requestId, logger_, ctx);
        }
    });

    server.Get(R"(/internal/v1/reconciliation/runs/([^/]+)/breaks)", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext ctx{trace.trace_id, requestId, "", ""};

        try {
            ctx.merchant_id = requireMerchantId(req);
            std::string runId = requireUuidParam(req.matches[1].str(), "id");
            auto breaks = service_.listBreaksForRun(runId);
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& b : breaks) arr.push_back(b.toJson());
            writeJson(res, 200, arr, requestId);
        } catch (const std::exception& ex) {
            handleError(ex, res, requestId, logger_, ctx);
        }
    });

    server.Post(R"(/internal/v1/reconciliation/breaks/([^/]+)/resolve)", [this](const httplib::Request& req, httplib::Response& res) {
        std::string requestId = getHeaderOrEmpty(req, "X-Request-Id");
        if (requestId.empty()) requestId = common::UuidV7::next();
        auto trace = common::TraceContext::parseOrCreate(getHeaderOrEmpty(req, "traceparent"));
        common::LogContext ctx{trace.trace_id, requestId, "", ""};

        try {
            ctx.merchant_id = requireMerchantId(req);
            std::string breakId = requireUuidParam(req.matches[1].str(), "id");

            nlohmann::json body;
            try {
                body = nlohmann::json::parse(req.body);
            } catch (...) {
                throw domain::ApiError::validationFailed("Malformed JSON body");
            }
            if (!body.is_object()) {
                throw domain::ApiError::validationFailed("Request body must be a JSON object");
            }

            const std::set<std::string> allowed = {
                "status", "resolution_note", "create_adjustment", "adjustment_amount_minor", "currency"
            };
            for (auto it = body.begin(); it != body.end(); ++it) {
                if (!allowed.count(it.key())) {
                    throw domain::ApiError::validationFailed("Unexpected field: " + it.key());
                }
            }

            if (!body.contains("status") || !body["status"].is_string()) {
                throw domain::ApiError::validationFailed("status is required (RESOLVED or WRITTEN_OFF)");
            }

            ResolveBreakRequest resolveReq;
            resolveReq.status = body["status"].get<std::string>();
            if (body.contains("resolution_note") && !body["resolution_note"].is_null()) {
                if (!body["resolution_note"].is_string()) {
                    throw domain::ApiError::validationFailed("resolution_note must be a string");
                }
                resolveReq.resolution_note = body["resolution_note"].get<std::string>();
            }
            if (body.contains("create_adjustment") && !body["create_adjustment"].is_null()) {
                if (!body["create_adjustment"].is_boolean()) {
                    throw domain::ApiError::validationFailed("create_adjustment must be a boolean");
                }
                resolveReq.create_adjustment = body["create_adjustment"].get<bool>();
            }
            if (body.contains("adjustment_amount_minor") && !body["adjustment_amount_minor"].is_null()) {
                if (!body["adjustment_amount_minor"].is_number_integer() || body["adjustment_amount_minor"].is_boolean()) {
                    throw domain::ApiError::validationFailed("adjustment_amount_minor must be an integer");
                }
                resolveReq.adjustment_amount_minor = body["adjustment_amount_minor"].get<int64_t>();
            }
            if (body.contains("currency") && !body["currency"].is_null()) {
                if (!body["currency"].is_string()) {
                    throw domain::ApiError::validationFailed("currency must be a string");
                }
                resolveReq.currency = body["currency"].get<std::string>();
            }

            auto updated = service_.resolveBreak(breakId, resolveReq);
            writeJson(res, 200, updated.toJson(), requestId);
        } catch (const std::exception& ex) {
            handleError(ex, res, requestId, logger_, ctx);
        }
    });
}

} // namespace paystream::reconciliation
