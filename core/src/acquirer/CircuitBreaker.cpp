#include "acquirer/CircuitBreaker.hpp"

#include <algorithm>

namespace paystream::acquirer {

namespace {

std::string toStateString(CircuitState s) {
    switch (s) {
        case CircuitState::CLOSED: return "closed";
        case CircuitState::OPEN: return "open";
        case CircuitState::HALF_OPEN: return "half_open";
    }
    return "closed";
}

} // namespace

CircuitBreaker::CircuitBreaker(
    CircuitBreakerConfig cfg,
    ClockFn clock,
    StateChangeCallback onStateChange
)
    : cfg_(cfg),
      clock_(std::move(clock)),
      on_state_change_(std::move(onStateChange)) {
    cfg_.window_size = std::max(1, cfg_.window_size);
    cfg_.min_calls = std::clamp(cfg_.min_calls, 1, cfg_.window_size);
    cfg_.failure_rate_pct = std::clamp(cfg_.failure_rate_pct, 1, 100);
    cfg_.slow_call_ms = std::max(1, cfg_.slow_call_ms);
    cfg_.slow_rate_pct = std::clamp(cfg_.slow_rate_pct, 1, 100);
    cfg_.open_wait_sec = std::max(1, cfg_.open_wait_sec);
    cfg_.half_open_calls = std::max(1, cfg_.half_open_calls);
}

void CircuitBreaker::transitionToLocked(CircuitState nextState) {
    if (state_ == nextState) return;
    state_ = nextState;
    if (nextState == CircuitState::OPEN) {
        opened_at_ = clock_();
    } else if (nextState == CircuitState::HALF_OPEN) {
        half_open_in_flight_ = 0;
        half_open_outcomes_.clear();
    } else if (nextState == CircuitState::CLOSED) {
        closed_window_.clear();
        half_open_in_flight_ = 0;
        half_open_outcomes_.clear();
    }
    if (on_state_change_) {
        on_state_change_(toStateString(nextState));
    }
}

bool CircuitBreaker::allowRequest() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == CircuitState::CLOSED) {
        return true;
    }
    if (state_ == CircuitState::OPEN) {
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(clock_() - opened_at_);
        if (elapsed.count() >= cfg_.open_wait_sec) {
            transitionToLocked(CircuitState::HALF_OPEN);
            ++half_open_in_flight_;
            return true;
        }
        return false;
    }
    // HALF_OPEN
    int totalStarted = half_open_in_flight_ + static_cast<int>(half_open_outcomes_.size());
    if (totalStarted < cfg_.half_open_calls) {
        ++half_open_in_flight_;
        return true;
    }
    return false;
}

bool CircuitBreaker::shouldTrip(const std::vector<CallRecord>& records) const {
    if (records.empty()) return false;
    int fails = 0;
    int slows = 0;
    for (const auto& r : records) {
        if (r.failed) ++fails;
        if (r.slow) ++slows;
    }
    int total = static_cast<int>(records.size());
    return (fails * 100 >= cfg_.failure_rate_pct * total) ||
           (slows * 100 >= cfg_.slow_rate_pct * total);
}

bool CircuitBreaker::shouldTripDeque() const {
    if (static_cast<int>(closed_window_.size()) < cfg_.min_calls) {
        return false;
    }
    int fails = 0;
    int slows = 0;
    for (const auto& r : closed_window_) {
        if (r.failed) ++fails;
        if (r.slow) ++slows;
    }
    int total = static_cast<int>(closed_window_.size());
    return (fails * 100 >= cfg_.failure_rate_pct * total) ||
           (slows * 100 >= cfg_.slow_rate_pct * total);
}

void CircuitBreaker::recordOutcome(bool failed, int64_t durationMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    CallRecord rec{failed, durationMs >= cfg_.slow_call_ms};

    if (state_ == CircuitState::CLOSED) {
        if (static_cast<int>(closed_window_.size()) >= cfg_.window_size) {
            closed_window_.pop_front();
        }
        closed_window_.push_back(rec);
        if (shouldTripDeque()) {
            transitionToLocked(CircuitState::OPEN);
        }
        return;
    }

    if (state_ == CircuitState::HALF_OPEN) {
        if (half_open_in_flight_ > 0) {
            --half_open_in_flight_;
        }
        half_open_outcomes_.push_back(rec);
        if (static_cast<int>(half_open_outcomes_.size()) >= cfg_.half_open_calls) {
            if (shouldTrip(half_open_outcomes_)) {
                transitionToLocked(CircuitState::OPEN);
            } else {
                transitionToLocked(CircuitState::CLOSED);
            }
        }
        return;
    }
    // In OPEN state, ignore late completions.
}

CircuitState CircuitBreaker::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == CircuitState::OPEN) {
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(clock_() - opened_at_);
        if (elapsed.count() >= cfg_.open_wait_sec) {
            return CircuitState::HALF_OPEN;
        }
    }
    return state_;
}

std::string CircuitBreaker::stateString() const {
    return toStateString(state());
}

} // namespace paystream::acquirer
