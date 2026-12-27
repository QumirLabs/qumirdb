#pragma once

#include <qdb/io/io.h>
#include <qdb/scheduler/utils/mpsc.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace NQdb {
namespace NKafka {

// A message of a partition: its offset names it in an error of the scan.
struct TKafkaMessage {
    int64_t Offset = 0;
    std::string Value;
};

// The messages of one partition on their way from the node's Kafka actor to the scan that
// reads them, without locks, as TRemoteSourceState hands chunks to a remote source. The actor
// pauses the partition while the inbox is full and resumes it once the scan has taken it to half.
class TKafkaInbox {
public:
    // The batches an inbox holds at most.
    static constexpr size_t Capacity = 1024;

    enum class EWait {
        Ready,
        Waiting,
        Ended,
    };

    // `wake` wakes the scan; `changed` tells the actor that the scan closed the inbox or took a full
    // one down to half, and runs only while the scan's graph runs or on its compute actor.
    TKafkaInbox(size_t limitBytes, TSourceWake wake, std::function<void()> changed);

    // The actor's side. False when the inbox is full with `messages`.
    bool Push(std::vector<TKafkaMessage> messages);
    // The partition has nothing more for the scan.
    void Finish();
    void Fail(std::string error);
    bool Closed() const;
    // The actor has paused the partition, or is about to, until the scan takes the inbox to half.
    bool Full() const;
    // The read has had no message for the idle timeout of its table, and `next`, the offset after
    // the last message it pushed (0 for none), is the end of the partition: the scan is idle once
    // it has taken that message, until it takes another.
    void MarkIdle(int64_t next);

    // The scan's side. The oldest message; none while the inbox is empty. Throws
    // std::runtime_error once the read failed.
    std::optional<TKafkaMessage> Pop();
    // After Pop found none: Waiting until the wake, Ended with the partition, Ready when a message
    // or the error came meanwhile and the scan pops again.
    EWait Wait();
    // The scan is gone: the actor drops the partition.
    void Close();
    // Whether the scan has taken the messages up to the end that MarkIdle named, and no other
    // has come.
    bool Idle() const;

private:
    void WakeScan();
    bool Take();
    size_t Cost(const std::vector<TKafkaMessage>& messages) const;

    const size_t Limit_;
    const TSourceWake Wake_;
    const std::function<void()> Changed_;
    NScheduler::TMPSCQueue<std::vector<TKafkaMessage>> Batches_;
    // The cost of the queued batches. The actor pauses at Limit_ and resumes once the scan takes
    // Full_ at half.
    std::atomic<size_t> Bytes_ = 0;
    std::atomic<bool> Full_ = false;
    std::atomic<bool> Waiting_ = false;
    std::atomic<bool> Ended_ = false;
    std::atomic<bool> Failed_ = false;
    std::atomic<bool> Closed_ = false;
    // The offset MarkIdle named, -1 before the first.
    std::atomic<int64_t> IdleAt_ = -1;
    // Set once, before Failed_.
    std::string Error_;
    // The scan's only: the batch it hands out, its next message, and the offset after the last
    // message taken.
    std::vector<TKafkaMessage> Current_;
    size_t CurrentPos_ = 0;
    int64_t Taken_ = 0;
};

} // namespace NKafka
} // namespace NQdb
