#include <qdb/scheduler/utils/work_permits.h>

#include <algorithm>

namespace NQdb {
namespace NScheduler {

namespace {

void CpuRelax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

} // namespace

bool TWorkPermits::TryAcquire() {
    auto count = Count_.load(std::memory_order_relaxed);
    while (count > 0) {
        if (Count_.compare_exchange_weak(count, count - 1, std::memory_order_acquire, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void TWorkPermits::Acquire() {
    // While no worker is parked, picks up a burst of scheduling without a kernel wakeup.
    // The polls take far longer with an x86 pause than with an AArch64 yield.
    constexpr int spinPolls = 64;
    for (int i = 0; i < spinPolls; ++i) {
        if (TryAcquire()) {
            return;
        }
        CpuRelax();
    }
    if (Count_.fetch_sub(1, std::memory_order_acquire) > 0) {
        return;
    }
    std::unique_lock lock(Mutex_);
    Parked_.wait(lock, [this] {
        return Handed_ > 0;
    });
    --Handed_;
}

void TWorkPermits::Release(int64_t count) {
    const auto before = Count_.fetch_add(count, std::memory_order_release);
    const auto parked = std::min(-before, count);
    if (parked <= 0) {
        return;
    }
    // Notified under the lock: a woken worker may finish the run and free the permits
    // before a notify after the unlock would touch them.
    std::lock_guard lock(Mutex_);
    Handed_ += parked;
    // Not notify_all: it would wake the workers without a permit too, only to park them again.
    for (int64_t i = 0; i < parked; ++i) {
        Parked_.notify_one();
    }
}

} // namespace NScheduler
} // namespace NQdb
