#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace paystream::acquirer {

enum class CircuitState {
    CLOSED,
    OPEN,
    HALF_OPEN
};

struct CircuitBreakerConfig {
    int window_size = 20;
    int min_calls = 10;
    int failure_rate_pct = 50;
    int slow_call_ms = 1200;
    int slow_rate_pct = 60;
    int open_wait_sec = 15;
    int half_open_calls = 5;
};

class CircuitBreaker {
public:
    using ClockFn = std::function<std::chrono::steady_clock::time_point()>;
    using StateChangeCallback = std::function<void(const std::string& stateStr)>;

    explicit CircuitBreaker(
        CircuitBreakerConfig cfg = {},
        ClockFn clock = [] { return std::chrono::steady_clock::now(); },
        StateChangeCallback onStateChange = nullptr
    );

    bool allowRequest();
    void recordOutcome(bool failed, int64_t durationMs);

    CircuitState state() const;
    std::string stateString() const;
    int openWaitSec() const noexcept { return cfg_.open_wait_sec; }

private:
    struct CallRecord {
        bool failed = false;
        bool slow = false;
    };

    bool shouldTrip(const std::vector<CallRecord>& records) const;
    bool shouldTripDeque() const;
    void transitionToLocked(CircuitState nextState);

    CircuitBreakerConfig cfg_;
    ClockFn clock_;
    StateChangeCallback on_state_change_;

    mutable std::mutex mutex_;
    CircuitState state_ = CircuitState::CLOSED;
    std::deque<CallRecord> closed_window_;
    std::chrono::steady_clock::time_point opened_at_;

    int half_open_in_flight_ = 0;
    std::vector<CallRecord> half_open_outcomes_;
};

} // namespace paystream::acquirer
