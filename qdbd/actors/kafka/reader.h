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

// Where a read of a partition starts and whether it ends.
struct TKafkaReadMode {
    // At the end offset when the read starts, not at the earliest offset; only without an end.
    bool FromLatest = false;
    // Up to the end offset when the read starts; otherwise until the scan closes its inbox.
    bool Bounded = false;
};

// Reads Kafka partitions for a node's scans through its Kafka actor, which owns the consumers (no
// group, no commits), into an inbox that pauses the partition while full. Any thread may use the
// reader.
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
    // An inbox that the actor fills with `partition` as `mode` says, waking its scan with `wake`.
    std::shared_ptr<TKafkaInbox> Read(const std::string& brokers, const std::string& topic, int32_t partition,
        TKafkaReadMode mode, TSourceWake wake);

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
