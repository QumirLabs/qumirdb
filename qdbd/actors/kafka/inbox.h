#pragma once

#include <qdb/io/io.h>

#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace NQdb {
namespace NKafka {

// The message values of one partition on their way from the node's Kafka actor to the scan that
// reads them. The actor pauses the partition while the inbox is full and resumes it once the scan
// has taken it down to half.
class TKafkaInbox {
public:
    // `changed` tells the actor that the scan closed the inbox or took a full one down to half.
    TKafkaInbox(size_t limitBytes, std::function<void()> changed);

    // The actor's side. False when the inbox is full with `value`.
    bool Push(std::string value);
    // The partition has nothing more for the scan.
    void Finish();
    void Fail(std::string error);
    bool Full() const;
    bool Closed() const;

    // The scan's side. The oldest value; none while the inbox is empty. Throws
    // std::runtime_error once the read failed.
    std::optional<std::string> Pop();
    // After Pop found none: whether the partition ended.
    bool Ended() const;
    // After Pop found none: keeps `wake` for the next value or the end, unless one came
    // meanwhile; false then, and the scan pops again.
    bool Wait(const TSourceWake& wake);
    // The scan is gone: the actor drops the partition.
    void Close();

private:
    // A wake runs under the mutex, and Close drops it there: once the scan's source is gone,
    // no wake runs, so a wake may point into the scan's graph.
    void WakeLocked();

    const size_t Limit_;
    const std::function<void()> Changed_;
    mutable std::mutex Mutex_;
    std::deque<std::string> Values_;
    size_t Bytes_ = 0;
    bool IsFull_ = false;
    bool Ended_ = false;
    bool Closed_ = false;
    std::string Error_;
    TSourceWake Wake_;
};

} // namespace NKafka
} // namespace NQdb
