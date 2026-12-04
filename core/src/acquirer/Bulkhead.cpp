#include "acquirer/Bulkhead.hpp"

#include <algorithm>
#include <chrono>

namespace paystream::acquirer {

Bulkhead::Bulkhead(int maxConcurrent, int maxWaitMs)
    : max_concurrent_(std::max(1, maxConcurrent)),
      max_wait_ms_(std::max(1, maxWaitMs)) {}

bool Bulkhead::tryAcquire() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (in_flight_ < max_concurrent_) {
        ++in_flight_;
        return true;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_wait_ms_);
    if (cv_.wait_until(lock, deadline, [this] { return in_flight_ < max_concurrent_; })) {
        ++in_flight_;
        return true;
    }
    return false;
}

void Bulkhead::release() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (in_flight_ > 0) {
            --in_flight_;
        }
    }
    cv_.notify_one();
}

int Bulkhead::inFlight() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return in_flight_;
}

Bulkhead::Guard::Guard(Bulkhead& bh) : bh_(bh), acquired_(bh.tryAcquire()) {}

Bulkhead::Guard::~Guard() {
    if (acquired_) {
        bh_.release();
    }
}

} // namespace paystream::acquirer
