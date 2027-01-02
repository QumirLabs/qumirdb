#pragma once

#include <algorithm>
#include <cstddef>
#include <deque>
#include <mutex>

namespace NQdb {
namespace NScheduler {

// The ready tasks that belong to one worker (docs/arch/scheduler_runtime.md, Ready queues): it takes
// the newest, the others the oldest. Null if there is none. 128: see TMPMCQueue.
template <class T>
class alignas(128) TWorkerQueue {
public:
    void Push(T* task) {
        std::lock_guard lock(Mutex_);
        Tasks_.push_back(task);
    }

    T* PopNewest() {
        std::lock_guard lock(Mutex_);
        if (Tasks_.empty()) {
            return nullptr;
        }
        auto* task = Tasks_.back();
        Tasks_.pop_back();
        Seen_ = std::min(Seen_, Tasks_.size());
        return task;
    }

    // The newest task, which stays in the queue.
    T* Newest() {
        std::lock_guard lock(Mutex_);
        return Tasks_.empty() ? nullptr : Tasks_.back();
    }

    T* PopOldest() {
        std::lock_guard lock(Mutex_);
        return Tasks_.empty() ? nullptr : PopFront();
    }

    // The oldest task if it has been here since the last call: one that came later does not wait yet.
    T* PopWaiting() {
        std::lock_guard lock(Mutex_);
        auto* task = Seen_ == 0 ? nullptr : PopFront();
        Seen_ = Tasks_.size();
        return task;
    }

private:
    T* PopFront() {
        auto* task = Tasks_.front();
        Tasks_.pop_front();
        if (Seen_ > 0) {
            --Seen_;
        }
        return task;
    }

    std::mutex Mutex_;
    std::deque<T*> Tasks_;
    // How many of the oldest tasks were here at the last PopWaiting.
    size_t Seen_ = 0;
};

} // namespace NScheduler
} // namespace NQdb
