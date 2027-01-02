#include "inbox.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace NQdb {
namespace NKafka {

TKafkaInbox::TKafkaInbox(size_t limitBytes, TSourceWake wake, std::function<void()> changed)
    : Limit_(limitBytes)
    , Wake_(std::move(wake))
    , Changed_(std::move(changed))
    , Batches_(Capacity)
{}

bool TKafkaInbox::Push(std::vector<TKafkaMessage> messages) {
    const auto cost = Cost(messages);
    // Counted before the scan can take it, so the count never drops below zero.
    const auto bytes = Bytes_.fetch_add(cost) + cost;
    // A paused partition gets no messages, so the actor pushes only below the limit: Cost leaves room.
    if (!Batches_.TryPush(std::move(messages))) {
        throw std::logic_error("a Kafka inbox got a batch while full");
    }
    bool room = bytes < Limit_;
    if (!room) {
        // Store-then-load against the scan's take: either it sees Full_ and resumes the actor, or
        // the actor sees the scan's half and does not pause.
        Full_.store(true);
        room = Bytes_.load() <= Limit_ / 2 && Full_.exchange(false);
    }
    WakeScan();
    return room;
}

void TKafkaInbox::Finish() {
    Ended_.store(true, std::memory_order_release);
    WakeScan();
}

void TKafkaInbox::Fail(std::string error) {
    Error_ = std::move(error);
    Failed_.store(true, std::memory_order_release);
    WakeScan();
}

void TKafkaInbox::WakeScan() {
    // Pairs with the fence in Wait: the change before it and the scan's flag cannot both miss.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (Waiting_.exchange(false, std::memory_order_acq_rel)) {
        Wake_({});
    }
}

bool TKafkaInbox::Closed() const {
    return Closed_.load(std::memory_order_acquire);
}

bool TKafkaInbox::Full() const {
    return Full_.load();
}

void TKafkaInbox::MarkIdle(int64_t next) {
    IdleAt_.store(next, std::memory_order_release);
    WakeScan();
}

std::optional<TKafkaMessage> TKafkaInbox::Pop() {
    if (Failed_.load(std::memory_order_acquire)) {
        throw std::runtime_error(Error_);
    }
    if (CurrentPos_ == Current_.size() && !Take()) {
        return std::nullopt;
    }
    auto& message = Current_[CurrentPos_++];
    Taken_ = message.Offset + 1;
    return std::move(message);
}

TKafkaInbox::EWait TKafkaInbox::Wait() {
    // The flag before the second look, as the actor changes the inbox before it reads the flag.
    Waiting_.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    // Values pushed before the end are visible once it is.
    const bool ended = Ended_.load(std::memory_order_acquire);
    if (!Failed_.load(std::memory_order_acquire) && !Take() && !ended) {
        return EWait::Waiting;
    }
    // A change came: the scan takes its flag back, unless the actor took it and its wake is on the
    // way. One queued wake per scan keeps the channel's scan queue from filling up.
    if (!Waiting_.exchange(false, std::memory_order_acq_rel)) {
        return EWait::Waiting;
    }
    return ended && CurrentPos_ == Current_.size() ? EWait::Ended : EWait::Ready;
}

void TKafkaInbox::Close() {
    Closed_.store(true, std::memory_order_release);
    Changed_();
}

bool TKafkaInbox::Idle() const {
    // A message pushed since must not follow an idle mark: the merges would pass its rows by.
    // Bytes_ counts a batch before it is queued.
    return IdleAt_.load(std::memory_order_acquire) == Taken_ && CurrentPos_ == Current_.size()
        && Bytes_.load() == 0;
}

bool TKafkaInbox::Take() {
    Current_.clear();
    CurrentPos_ = 0;
    if (!Batches_.TryPop(Current_)) {
        return false;
    }
    const auto cost = Cost(Current_);
    const auto bytes = Bytes_.fetch_sub(cost) - cost;
    // Resuming at half the limit, not below it, keeps the actor from pausing again at once.
    if (bytes <= Limit_ / 2 && Full_.load() && Full_.exchange(false)) {
        Changed_();
    }
    return true;
}

size_t TKafkaInbox::Cost(const std::vector<TKafkaMessage>& messages) const {
    size_t bytes = 0;
    for (const auto& message : messages) {
        bytes += message.Value.size();
    }
    // A batch costs at least 1/Capacity of the limit, so below the limit the queue has room.
    return std::max(bytes, (Limit_ + Capacity - 1) / Capacity);
}

} // namespace NKafka
} // namespace NQdb
