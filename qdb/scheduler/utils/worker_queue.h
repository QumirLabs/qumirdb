#pragma once

#include <algorithm>
#include <cstddef>
#include <mutex>
#include <vector>

namespace NQdb {
namespace NScheduler {

// A queue open at both ends that takes memory only to grow; std::deque does at each step over the edge of a block.
template <class T>
class TVectorRing {
public:
    size_t Size() const {
        return Size_;
    }

    bool Empty() const {
        return Size_ == 0;
    }

    void Push(T item) {
        if (Size_ == Data_.size()) [[unlikely]] {
            Grow();
        }
        At(Size_) = item;
        ++Size_;
    }

    // The next three need a ring that is not empty.
    T Newest() {
        return At(Size_ - 1);
    }

    T PopNewest() {
        --Size_;
        return At(Size_);
    }

    T PopOldest() {
        auto item = At(0);
        Head_ = (Head_ + 1) & (Data_.size() - 1);
        --Size_;
        return item;
    }

private:
    T& At(size_t i) {
        return Data_[(Head_ + i) & (Data_.size() - 1)];
    }

    void Grow() {
        std::rotate(Data_.begin(), Data_.begin() + Head_, Data_.end());
        Head_ = 0;
        Data_.resize(2 * Data_.size());
    }

    // The size is a power of two.
    std::vector<T> Data_ = std::vector<T>(64);
    size_t Head_ = 0;
    size_t Size_ = 0;
};

// The ready tasks that belong to one worker (docs/arch/scheduler_runtime.md, Ready queues): it takes
// the newest, the others the oldest. Null if there is none. 128: see TMPMCQueue.
template <class T>
class alignas(128) TWorkerQueue {
public:
    void Push(T* task) {
        std::lock_guard lock(Mutex_);
        Tasks_.Push(task);
    }

    T* PopNewest() {
        std::lock_guard lock(Mutex_);
        if (Tasks_.Empty()) {
            return nullptr;
        }
        auto* task = Tasks_.PopNewest();
        Seen_ = std::min(Seen_, Tasks_.Size());
        return task;
    }

    // The newest task, which stays in the queue.
    T* Newest() {
        std::lock_guard lock(Mutex_);
        return Tasks_.Empty() ? nullptr : Tasks_.Newest();
    }

    T* PopOldest() {
        std::lock_guard lock(Mutex_);
        return Tasks_.Empty() ? nullptr : PopFront();
    }

    // The oldest task if it has been here since the last call: one that came later does not wait yet.
    T* PopWaiting() {
        std::lock_guard lock(Mutex_);
        auto* task = Seen_ == 0 ? nullptr : PopFront();
        Seen_ = Tasks_.Size();
        return task;
    }

private:
    T* PopFront() {
        auto* task = Tasks_.PopOldest();
        if (Seen_ > 0) {
            --Seen_;
        }
        return task;
    }

    std::mutex Mutex_;
    TVectorRing<T*> Tasks_;
    // How many of the oldest tasks were here at the last PopWaiting.
    size_t Seen_ = 0;
};

} // namespace NScheduler
} // namespace NQdb
