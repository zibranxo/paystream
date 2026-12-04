#pragma once

#include <string>

namespace paystream::common {

struct TraceContext {
    std::string trace_id;
    std::string span_id;
    std::string traceparent;

    static TraceContext parseOrCreate(const std::string& headerValue);
    std::string nextChildTraceparent() const;
};

} // namespace paystream::common
