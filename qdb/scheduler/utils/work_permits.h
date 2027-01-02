#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace NQdb {
namespace NScheduler {

// Permits for idle workers, one per queued task. Acquire polls briefly, then parks;
// Release enters the kernel only for a parked worker. Unlike std::counting_semaphore,
// it never calls sched_yield and polls the same number of times on every platform.
class TWorkPermits {
public:
    bool TryAcquire();
    void Acquire();
    void Release(int64_t count = 1);
    bool AnyParked() const {
        return Count_.load(std::memory_order_relaxed) < 0;
    }

private:
    // Minus the number of parked workers when not positive.
    std::atomic<int64_t> Count_ = 0;
    std::mutex Mutex_;
    std::condition_variable Parked_;
    // Permits handed to parked workers and not taken yet.
    int64_t Handed_ = 0;
};

} // namespace NScheduler
} // namespace NQdb
