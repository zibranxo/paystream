#pragma once

#include <mutex>
#include <nlohmann/json.hpp>
#include <string>

namespace paystream::common {

struct LogContext {
    std::string trace_id;
    std::string request_id;
    std::string merchant_id;
    std::string payment_id;
};

class Logger {
public:
    explicit Logger(std::string serviceName = "paystream-core-api", bool silent = false);

    void setSilent(bool silent);
    void info(const std::string& msg, const nlohmann::json& fields = nlohmann::json::object(), const LogContext& ctx = {}) const;
    void warn(const std::string& msg, const nlohmann::json& fields = nlohmann::json::object(), const LogContext& ctx = {}) const;
    void error(const std::string& msg, const nlohmann::json& fields = nlohmann::json::object(), const LogContext& ctx = {}) const;

    static nlohmann::json redactSensitive(const nlohmann::json& input);

private:
    void log(const char* level, const std::string& msg, const nlohmann::json& fields, const LogContext& ctx) const;

    std::string service_name_;
    bool silent_;
    mutable std::mutex mutex_;
};

} // namespace paystream::common
