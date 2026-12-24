#pragma once

#include "inbox.h"

#include <coroio/actors/actorid.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

struct rd_kafka_s;

namespace NQdb {
namespace NRemote {
struct TRuntimeResources;
} // namespace NRemote

namespace NKafka {

// Reads Kafka partitions for the scans of a node. The node's Kafka actor owns the consumers:
// it reads each partition from its earliest offset up to the end offset it had when the read
// began, into the partition's inbox, and pauses the partition while the inbox is full. The
// consumers have no group and commit nothing. Any thread may use the reader.
class TKafkaReader {
public:
    // The bytes of an inbox before the actor pauses its partition.
    static constexpr size_t DefaultInboxBytes = 16 << 20;

    // The actor registers in node.Runtime at the first read: the node sets it before any query.
    explicit TKafkaReader(const NRemote::TRuntimeResources& node, size_t inboxBytes = DefaultInboxBytes);
    ~TKafkaReader();

    TKafkaReader(const TKafkaReader&) = delete;
    TKafkaReader& operator=(const TKafkaReader&) = delete;

    // The partition count of `topic`, from the brokers. Blocks for up to 10 s, so it runs on
    // the compile thread, never on an actor thread; throws std::runtime_error.
    int32_t Partitions(const std::string& brokers, const std::string& topic);
    // An inbox that the actor fills with `partition`.
    std::shared_ptr<TKafkaInbox> Read(const std::string& brokers, const std::string& topic, int32_t partition);

private:
    const NRemote::TRuntimeResources& Node_;
    const size_t InboxBytes_;
    std::once_flag Started_;
    NNet::NActors::TActorId Actor_;
    std::atomic<uint64_t> NextRead_ = 0;
    // The consumers of Partitions by broker list; they read no partition.
    std::mutex Mutex_;
    std::map<std::string, rd_kafka_s*> Metadata_;
};

} // namespace NKafka
} // namespace NQdb
