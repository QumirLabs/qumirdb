#include "inbox.h"

#include <stdexcept>
#include <utility>

namespace NQdb {
namespace NKafka {

TKafkaInbox::TKafkaInbox(size_t limitBytes, std::function<void()> changed)
    : Limit_(limitBytes)
    , Changed_(std::move(changed))
{}

bool TKafkaInbox::Push(std::string value) {
    TSourceWake wake;
    bool room = false;
    {
        std::lock_guard lock(Mutex_);
        if (Closed_) {
            return true;
        }
        Bytes_ += value.size();
        Values_.push_back(std::move(value));
        IsFull_ = IsFull_ || Bytes_ >= Limit_;
        room = !IsFull_;
        wake = std::exchange(Wake_, {});
    }
    // Only a scan that found the inbox empty waits: one wake per empty inbox that fills.
    if (wake) {
        wake();
    }
    return room;
}

void TKafkaInbox::Finish() {
    TSourceWake wake;
    {
        std::lock_guard lock(Mutex_);
        Ended_ = true;
        wake = std::exchange(Wake_, {});
    }
    if (wake) {
        wake();
    }
}

void TKafkaInbox::Fail(std::string error) {
    TSourceWake wake;
    {
        std::lock_guard lock(Mutex_);
        Error_ = std::move(error);
        wake = std::exchange(Wake_, {});
    }
    if (wake) {
        wake();
    }
}

bool TKafkaInbox::Full() const {
    std::lock_guard lock(Mutex_);
    return IsFull_;
}

bool TKafkaInbox::Closed() const {
    std::lock_guard lock(Mutex_);
    return Closed_;
}

std::optional<std::string> TKafkaInbox::Pop() {
    bool drained = false;
    std::optional<std::string> value;
    {
        std::lock_guard lock(Mutex_);
        if (!Error_.empty()) {
            throw std::runtime_error(Error_);
        }
        if (Values_.empty()) {
            return std::nullopt;
        }
        value = std::move(Values_.front());
        Values_.pop_front();
        Bytes_ -= value->size();
        // Resuming at half the limit, not below it, keeps the actor from pausing again at once.
        if (IsFull_ && Bytes_ <= Limit_ / 2) {
            IsFull_ = false;
            drained = true;
        }
    }
    if (drained) {
        Changed_();
    }
    return value;
}

bool TKafkaInbox::Ended() const {
    std::lock_guard lock(Mutex_);
    return Ended_ && Values_.empty();
}

bool TKafkaInbox::Wait(const TSourceWake& wake) {
    std::lock_guard lock(Mutex_);
    if (!Values_.empty() || Ended_ || !Error_.empty()) {
        return false;
    }
    Wake_ = wake;
    return true;
}

void TKafkaInbox::Close() {
    {
        std::lock_guard lock(Mutex_);
        Closed_ = true;
        Wake_ = {};
        Values_.clear();
        Bytes_ = 0;
    }
    Changed_();
}

} // namespace NKafka
} // namespace NQdb
