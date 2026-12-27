#pragma once

#include "inbox.h"

#include <coroio/actors/actorid.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct rd_kafka_s;

namespace NQdb {
namespace NRemote {
struct TRuntimeResources;
} // namespace NRemote

namespace NKafka {

// Where a read of a partition starts, whether it ends, and when it is idle.
struct TKafkaReadMode {
    // At the end offset when the read starts, not at the earliest offset; only without an end.
    bool FromLatest = false;
    // Up to the end offset when the read starts; otherwise until the scan closes its inbox.
    bool Bounded = false;
    // A read that has taken all the partition has and has had no message for this long is idle
    // (TKafkaInbox::MarkIdle); zero: never.
    std::chrono::milliseconds IdleTimeout{0};
};

// The partition count of a topic, or the error naming the topic and the brokers.
using TPartitionsDone = std::function<void(std::expected<int32_t, std::string>)>;

// Reads Kafka partitions for a node's scans through its Kafka actor, which owns the consumers (no
// group, no commits), into an inbox that pauses the partition while full. Any thread may use the
// reader.
class TKafkaReader {
public:
    // The bytes of an inbox before the actor pauses its partition.
    static constexpr size_t DefaultInboxBytes = 16 << 20;
    static constexpr std::chrono::milliseconds DefaultMetadataTimeout{10000};

    // The actor registers in node.Runtime at the first request: the node sets it before any query.
    explicit TKafkaReader(const NRemote::TRuntimeResources& node, size_t inboxBytes = DefaultInboxBytes,
        std::chrono::milliseconds metadataTimeout = DefaultMetadataTimeout);
    ~TKafkaReader();

    TKafkaReader(const TKafkaReader&) = delete;
    TKafkaReader& operator=(const TKafkaReader&) = delete;

    // Asks any live broker for the partition count of `topic` on the reader's metadata thread, which
    // waits up to `metadataTimeout`; `done` gets the count or the error on the actor's thread. The
    // requests for one brokers and topic that wait meanwhile share one call.
    void Partitions(const std::string& brokers, const std::string& topic, TPartitionsDone done);
    // An inbox that the actor fills with `partition` as `mode` says, waking its scan with `wake`.
    std::shared_ptr<TKafkaInbox> Read(const std::string& brokers, const std::string& topic, int32_t partition,
        TKafkaReadMode mode, TSourceWake wake);
    // Drops the requests not yet answered and joins the metadata thread, after the broker call it
    // waits for. The thread sends to the actor: the node stops it before its actors go.
    void Stop();

private:
    // The requests for one brokers and topic.
    struct TMetadataRequest {
        std::string Brokers;
        std::string Topic;
        std::vector<TPartitionsDone> Done;
    };

    NNet::NActors::TActorId Actor();
    void ServeMetadata();
    std::expected<int32_t, std::string> AskPartitions(const std::string& brokers, const std::string& topic);

    const NRemote::TRuntimeResources& Node_;
    const size_t InboxBytes_;
    const std::chrono::milliseconds MetadataTimeout_;
    std::once_flag Started_;
    NNet::NActors::TActorId Actor_;
    std::atomic<uint64_t> NextRead_ = 0;
    std::mutex Mutex_;
    std::condition_variable HasRequests_;
    // One per brokers and topic; the front one stays while the thread asks for it.
    std::deque<TMetadataRequest> Requests_;
    bool Stopping_ = false;
    // The metadata thread's consumers by broker list; they read no partition.
    std::map<std::string, rd_kafka_s*> Metadata_;
    // Started last, once the members it uses exist.
    std::thread MetadataThread_;
};

} // namespace NKafka
} // namespace NQdb
