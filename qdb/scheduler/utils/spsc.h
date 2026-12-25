#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <memory>
#include <new>
#include <utility>

namespace NQdb {
namespace NScheduler {

// Apple M-series cache lines are 128 bytes, the others (x86, Linux aarch64) 64.
#if defined(__APPLE__) && defined(__aarch64__)
inline constexpr size_t SpscLineSize = 128;
#else
inline constexpr size_t SpscLineSize = 64;
#endif

// Slots hold values raw: a popped slot keeps a moved-from value until the next push.
template <class T>
class TSPSC {
public:
    explicit TSPSC(size_t capacity)
        : Capacity_(capacity + 1)
        , Buffer_(static_cast<T*>(::operator new(Capacity_ * sizeof(T), std::align_val_t{BufferAlign})))
    {
        assert(capacity > 0);
        std::uninitialized_value_construct_n(Buffer_, Capacity_);
    }

    ~TSPSC() {
        std::destroy_n(Buffer_, Capacity_);
        ::operator delete(Buffer_, std::align_val_t{BufferAlign});
    }

    TSPSC(const TSPSC&) = delete;
    TSPSC& operator=(const TSPSC&) = delete;

    bool CanPush() const {
        auto tail = Tail_.load(std::memory_order_relaxed);
        auto next = Next(tail);
        auto head = Head_.load(std::memory_order_acquire);
        return next != head;
    }

    bool Empty() const {
        auto head = Head_.load(std::memory_order_relaxed);
        auto tail = Tail_.load(std::memory_order_acquire);
        return head == tail;
    }

    bool TryPush(T&& value) {
        auto tail = Tail_.load(std::memory_order_relaxed);
        auto next = Next(tail);
        if (next == Head_.load(std::memory_order_acquire)) {
            return false;
        }

        Buffer_[tail] = std::move(value);
        Tail_.store(next, std::memory_order_release);
        return true;
    }

    bool TryPop(T& value) {
        auto head = Head_.load(std::memory_order_relaxed);
        if (head == Tail_.load(std::memory_order_acquire)) {
            return false;
        }

        value = std::move(Buffer_[head]);
        Head_.store(Next(head), std::memory_order_release);
        return true;
    }

private:
    // Slots start on a line, so a 64-byte slot never straddles two.
    static constexpr size_t BufferAlign = std::max(SpscLineSize, alignof(T));

    size_t Next(size_t index) const {
        ++index;
        return (index == Capacity_)
            ? 0
            : index;
    }

    size_t Capacity_;
    T* Buffer_;
    // The producer's and the consumer's counters on lines of their own.
    alignas(SpscLineSize) std::atomic<size_t> Head_ = 0;
    alignas(SpscLineSize) std::atomic<size_t> Tail_ = 0;
};

} // namespace NScheduler
} // namespace NQdb
