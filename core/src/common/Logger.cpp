#include "common/Logger.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <iostream>

namespace paystream::common {

namespace {

std::string utcNowIso() {
    auto now = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tmUtc{};
#if defined(_WIN32)
    gmtime_s(&tmUtc, &tt);
#else
    gmtime_r(&tt, &tmUtc);
#endif
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  tmUtc.tm_year + 1900,
                  tmUtc.tm_mon + 1,
                  tmUtc.tm_mday,
                  tmUtc.tm_hour,
                  tmUtc.tm_min,
                  tmUtc.tm_sec,
                  static_cast<int>(ms.count()));
    return std::string(buf);
}

bool isSensitiveKey(const std::string& key) {
    std::string lower = key;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (lower.rfind("secret", 0) == 0 || lower.find("secret") != std::string::npos) {
        return true;
    }
    if (lower == "authorization" || lower == "key_hash" || lower == "password") {
        return true;
    }
    return false;
}

} // namespace

Logger::Logger(std::string serviceName, bool silent)
    : service_name_(std::move(serviceName)), silent_(silent) {}

void Logger::setSilent(bool silent) {
    std::lock_guard<std::mutex> lock(mutex_);
    silent_ = silent;
}

nlohmann::json Logger::redactSensitive(const nlohmann::json& input) {
    if (input.is_object()) {
        nlohmann::json out = nlohmann::json::object();
        for (auto it = input.begin(); it != input.end(); ++it) {
            if (isSensitiveKey(it.key())) {
                out[it.key()] = "[REDACTED]";
            } else {
                out[it.key()] = redactSensitive(it.value());
            }
        }
        return out;
    }
    if (input.is_array()) {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& item : input) {
            out.push_back(redactSensitive(item));
        }
        return out;
    }
    return input;
}

void Logger::info(const std::string& msg, const nlohmann::json& fields, const LogContext& ctx) const {
    log("INFO", msg, fields, ctx);
}

void Logger::warn(const std::string& msg, const nlohmann::json& fields, const LogContext& ctx) const {
    log("WARN", msg, fields, ctx);
}

void Logger::error(const std::string& msg, const nlohmann::json& fields, const LogContext& ctx) const {
    log("ERROR", msg, fields, ctx);
}

void Logger::log(const char* level, const std::string& msg, const nlohmann::json& fields, const LogContext& ctx) const {
    nlohmann::json entry = nlohmann::json::object();
    entry["timestamp"] = utcNowIso();
    entry["level"] = level;
    entry["service"] = service_name_;
    entry["msg"] = msg;
    entry["trace_id"] = ctx.trace_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(ctx.trace_id);
    entry["request_id"] = ctx.request_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(ctx.request_id);
    entry["merchant_id"] = ctx.merchant_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(ctx.merchant_id);
    entry["payment_id"] = ctx.payment_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(ctx.payment_id);

    if (fields.is_object()) {
        nlohmann::json safeFields = redactSensitive(fields);
        for (auto it = safeFields.begin(); it != safeFields.end(); ++it) {
            entry[it.key()] = it.value();
        }
    }

    std::string line = entry.dump();
    std::lock_guard<std::mutex> lock(mutex_);
    if (silent_) return;
    if (std::string(level) == "ERROR") {
        std::cerr << line << '\n';
    } else {
        std::cout << line << '\n';
    }
}

} // namespace paystream::common
