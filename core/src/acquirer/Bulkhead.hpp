#pragma once

#include <condition_variable>
#include <mutex>

namespace paystream::acquirer {

class Bulkhead {
public:
    Bulkhead(int maxConcurrent = 50, int maxWaitMs = 100);

    bool tryAcquire();
    void release();

    int maxConcurrent() const noexcept { return max_concurrent_; }
    int inFlight() const;

    class Guard {
    public:
        explicit Guard(Bulkhead& bh);
        ~Guard();

        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;

        bool acquired() const noexcept { return acquired_; }

    private:
        Bulkhead& bh_;
        bool acquired_ = false;
    };

private:
    int max_concurrent_;
    int max_wait_ms_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    int in_flight_ = 0;
};

} // namespace paystream::acquirer
