#include "reader.h"

#include <qdbd/actors/runtime_resources.h>

#include <coroio/actors/actor.hpp>

#include <librdkafka/rdkafka.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace NQdb {
namespace NKafka {

namespace {

using namespace NNet::NActors;

// A drain takes this many events of each consumer at most, so the loop runs other actors too.
constexpr size_t DrainBatch = 256;
constexpr size_t DrainBatches = 16;

// A scan -> the actor: read `Partition` into `Inbox`.
struct TStartRead {
    static constexpr TMessageId MessageId = 1200;
    using LocalMessage = void;
    uint64_t Id = 0;
    std::string Brokers;
    std::string Topic;
    int32_t Partition = 0;
    TKafkaReadMode Mode;
    std::shared_ptr<TKafkaInbox> Inbox;
};

// A queue of a consumer -> the actor: it has events.
struct TDrain {
    static constexpr TMessageId MessageId = 1201;
    using LocalMessage = void;
};

// An inbox -> the actor: its scan closed it or took it down to half.
struct TInboxChanged {
    static constexpr TMessageId MessageId = 1202;
    using LocalMessage = void;
    uint64_t Id = 0;
};

// The actor -> itself, at the time a read that has taken all its partition has becomes idle.
struct TIdleCheck {
    static constexpr TMessageId MessageId = 1204;
    using LocalMessage = void;
    uint64_t Id = 0;
};

// The reader's metadata thread -> the actor: the answer for every `done` of a brokers and topic,
// which run on the actor's thread.
struct TPartitionsAnswer {
    static constexpr TMessageId MessageId = 1203;
    using LocalMessage = void;
    std::vector<TPartitionsDone> Done;
    std::expected<int32_t, std::string> Partitions;
};

// A consumer without a group: partitions are started by hand and nothing is committed.
rd_kafka_t* MakeConsumer(const std::string& brokers) {
    char error[512];
    auto* conf = rd_kafka_conf_new();
    const std::pair<const char*, const char*> settings[] = {
        {"bootstrap.servers", brokers.c_str()},
        {"enable.partition.eof", "true"},
        {"enable.auto.commit", "false"},
        {"enable.auto.offset.store", "false"},
        // Retention may delete the next offset of a read: it goes on from the earliest one.
        {"auto.offset.reset", "earliest"},
        // A read starts only on a topic the metadata showed, so one the brokers no longer know was
        // deleted: its reads fail within a second, not after librdkafka's default 30 s.
        {"topic.metadata.propagation.max.ms", "1000"},
    };
    for (const auto& [name, value] : settings) {
        if (rd_kafka_conf_set(conf, name, value, error, sizeof(error)) != RD_KAFKA_CONF_OK) {
            rd_kafka_conf_destroy(conf);
            throw std::runtime_error(std::format("Kafka consumer setting {}: {}", name, error));
        }
    }
    auto* handle = rd_kafka_new(RD_KAFKA_CONSUMER, conf, error, sizeof(error));
    if (!handle) {
        rd_kafka_conf_destroy(conf);
        throw std::runtime_error(std::format("cannot create a Kafka consumer for '{}': {}", brokers, error));
    }
    return handle;
}

rd_kafka_topic_partition_list_t* PartitionList(const std::string& topic, int32_t partition) {
    auto* list = rd_kafka_topic_partition_list_new(1);
    rd_kafka_topic_partition_list_add(list, topic.c_str(), partition);
    return list;
}

class TKafkaActor final : public IActor {
public:
    TKafkaActor(IActorRuntime& runtime, std::function<void(const std::string&)> logger)
        : Runtime_(runtime)
        , Logger_(std::move(logger))
    {}

    ~TKafkaActor() override {
        // No librdkafka thread may post to the actor while it goes.
        for (auto& client : Clients_) {
            rd_kafka_queue_cb_event_enable(client->Messages, nullptr, nullptr);
            rd_kafka_queue_cb_event_enable(client->Admin, nullptr, nullptr);
        }
        std::vector<uint64_t> reads;
        for (const auto& [id, read] : Reads_) {
            reads.push_back(id);
        }
        for (const auto id : reads) {
            Stop(id);
        }
        for (auto& client : Clients_) {
            for (auto& [name, topic] : client->Topics) {
                rd_kafka_topic_destroy(topic);
            }
            rd_kafka_queue_destroy(client->Messages);
            rd_kafka_queue_destroy(client->Admin);
            rd_kafka_destroy(client->Handle);
        }
    }

    void AfterRegister(TActorContext::TPtr ctx) override {
        Self_ = ctx->Self();
    }

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr) override {
        switch (messageId) {
            case TStartRead::MessageId: {
                auto& message = DeserializeNear<TStartRead>(blob);
                Start(message.Id, std::move(message.Brokers), std::move(message.Topic), message.Partition,
                    message.Mode, std::move(message.Inbox));
                break;
            }
            case TDrain::MessageId:
                Drain();
                break;
            case TInboxChanged::MessageId:
                OnChanged(DeserializeNear<TInboxChanged>(blob).Id);
                break;
            case TIdleCheck::MessageId:
                OnIdleCheck(DeserializeNear<TIdleCheck>(blob).Id);
                break;
            case TPartitionsAnswer::MessageId: {
                const auto& answer = DeserializeNear<TPartitionsAnswer>(blob);
                for (const auto& done : answer.Done) {
                    done(answer.Partitions);
                }
                break;
            }
            default:
                break;
        }
    }

private:
    struct TClient {
        std::string Brokers;
        rd_kafka_t* Handle = nullptr;
        rd_kafka_queue_t* Messages = nullptr;
        rd_kafka_queue_t* Admin = nullptr;
        std::unordered_map<std::string, rd_kafka_topic_t*> Topics;
        // A consumer reads a partition once at a time.
        std::set<std::pair<std::string, int32_t>> Partitions;
    };

    struct TRead {
        std::string Brokers;
        std::string Topic;
        int32_t Partition = 0;
        TKafkaReadMode Mode;
        std::shared_ptr<TKafkaInbox> Inbox;
        TClient* Client = nullptr;
        // The end offset when a bounded read began: it stops before it.
        int64_t End = -1;
        // After the last offset it pushed.
        int64_t Next = 0;
        int64_t First = -1;
        // The messages since the last flush.
        std::vector<TKafkaMessage> Batch;
        bool Started = false;
        bool Paused = false;
        // When the read began or got its last message, whether it has taken all the partition has
        // since, and whether a TIdleCheck is on its way.
        NNet::TTime LastMessage;
        bool AtEnd = false;
        bool CheckPending = false;
    };

    using TPartitionKey = std::tuple<const TClient*, std::string, int32_t>;

    // librdkafka calls it on its own thread when a queue gets an event while empty.
    static void OnQueueEvent(rd_kafka_t*, void* opaque) {
        auto* actor = static_cast<TKafkaActor*>(opaque);
        actor->Runtime_.Send<TDrain>(actor->Self_, actor->Self_, TDrain{});
    }

    void Start(uint64_t id, std::string brokers, std::string topic, int32_t partition, TKafkaReadMode mode,
        std::shared_ptr<TKafkaInbox> inbox)
    {
        TClient* client = nullptr;
        try {
            client = &ClientFor(brokers, topic, partition);
        } catch (const std::exception& e) {
            inbox->Fail(e.what());
            return;
        }
        client->Partitions.emplace(topic, partition);
        ReadOf_.emplace(TPartitionKey{client, topic, partition}, id);
        auto& read = Reads_[id] = TRead{
            .Brokers = std::move(brokers),
            .Topic = std::move(topic),
            .Partition = partition,
            .Mode = mode,
            .Inbox = std::move(inbox),
            .Client = client,
            .LastMessage = NNet::TClock::now(),
        };
        if (!mode.Bounded) {
            // No end offset: the read takes new messages until its scan closes the inbox.
            read.End = std::numeric_limits<int64_t>::max();
            Consume(id, read, mode.FromLatest ? RD_KAFKA_OFFSET_END : RD_KAFKA_OFFSET_BEGINNING);
            return;
        }
        auto* partitions = PartitionList(read.Topic, read.Partition);
        partitions->elems[0].offset = RD_KAFKA_OFFSET_SPEC_LATEST;
        auto* options = rd_kafka_AdminOptions_new(client->Handle, RD_KAFKA_ADMIN_OP_LISTOFFSETS);
        rd_kafka_AdminOptions_set_opaque(options, reinterpret_cast<void*>(static_cast<uintptr_t>(id)));
        // The consumers read committed messages, so a read ends at the last stable offset.
        if (auto* error = rd_kafka_AdminOptions_set_isolation_level(options, RD_KAFKA_ISOLATION_LEVEL_READ_COMMITTED)) {
            rd_kafka_error_destroy(error);
        }
        rd_kafka_ListOffsets(client->Handle, partitions, options, client->Admin);
        rd_kafka_AdminOptions_destroy(options);
        rd_kafka_topic_partition_list_destroy(partitions);
    }

    TClient& ClientFor(const std::string& brokers, const std::string& topic, int32_t partition) {
        for (auto& client : Clients_) {
            if (client->Brokers == brokers && !client->Partitions.contains({topic, partition})) {
                return *client;
            }
        }
        auto client = std::make_unique<TClient>();
        client->Brokers = brokers;
        client->Handle = MakeConsumer(brokers);
        client->Messages = rd_kafka_queue_new(client->Handle);
        client->Admin = rd_kafka_queue_new(client->Handle);
        rd_kafka_queue_cb_event_enable(client->Messages, &OnQueueEvent, this);
        rd_kafka_queue_cb_event_enable(client->Admin, &OnQueueEvent, this);
        return *Clients_.emplace_back(std::move(client));
    }

    rd_kafka_topic_t* Topic(TClient& client, const std::string& name) {
        auto& topic = client.Topics[name];
        if (!topic) {
            topic = rd_kafka_topic_new(client.Handle, name.c_str(), nullptr);
        }
        return topic;
    }

    void Drain() {
        bool more = false;
        for (size_t i = 0; i < Clients_.size(); ++i) {
            auto& client = *Clients_[i];
            while (auto* event = rd_kafka_queue_poll(client.Admin, 0)) {
                OnEndOffset(event);
                rd_kafka_event_destroy(event);
            }
            for (size_t batch = 0; batch < DrainBatches; ++batch) {
                size_t events = 0;
                for (; events < DrainBatch; ++events) {
                    auto* event = rd_kafka_queue_poll(client.Messages, 0);
                    if (!event) {
                        break;
                    }
                    OnEvent(client, event);
                    rd_kafka_event_destroy(event);
                }
                // A pause drops only what librdkafka still holds, so a read moves a batch per pause
                // rather than a few messages per fetch round trip.
                for (const auto id : std::exchange(Touched_, {})) {
                    if (auto found = Reads_.find(id); found != Reads_.end()) {
                        Flush(found->second);
                    }
                }
                if (events < DrainBatch) {
                    break;
                }
                // librdkafka calls OnQueueEvent again only once the queue is empty.
                more = more || batch + 1 == DrainBatches;
            }
        }
        if (more) {
            Runtime_.Send<TDrain>(Self_, Self_, TDrain{});
        }
    }

    // Events, not messages: a partition's errors, such as a deleted topic, come only as events.
    void OnEvent(const TClient& client, rd_kafka_event_t* event) {
        if (rd_kafka_event_type(event) == RD_KAFKA_EVENT_FETCH) {
            while (const auto* message = rd_kafka_event_message_next(event)) {
                OnMessage(client, *message);
            }
        } else if (rd_kafka_event_type(event) == RD_KAFKA_EVENT_ERROR) {
            // None for an error of the consumer, which librdkafka retries by itself.
            const std::unique_ptr<rd_kafka_topic_partition_t, decltype(&rd_kafka_topic_partition_destroy)> partition(
                rd_kafka_event_topic_partition(event), &rd_kafka_topic_partition_destroy);
            if (partition) {
                OnError(client, partition->topic, partition->partition, partition->err, partition->offset,
                    rd_kafka_event_error_string(event));
            }
        }
    }

    // A read's error ends it, unless it is the partition end before the end offset.
    void OnError(const TClient& client, const char* topic, int32_t partition, rd_kafka_resp_err_t error,
        int64_t offset, const char* text)
    {
        const auto found = ReadOf_.find(TPartitionKey{&client, topic, partition});
        if (found == ReadOf_.end()) {
            return;
        }
        const auto id = found->second;
        if (error != RD_KAFKA_RESP_ERR__PARTITION_EOF) {
            Fail(id, text);
        } else if (offset >= Reads_.at(id).End) {
            Finish(id);
        } else {
            auto& read = Reads_.at(id);
            read.AtEnd = true;
            if (read.Mode.IdleTimeout > std::chrono::milliseconds::zero() && !read.CheckPending) {
                ScheduleIdleCheck(id, read);
            }
        }
    }

    void ScheduleIdleCheck(uint64_t id, TRead& read) {
        read.CheckPending = true;
        Runtime_.Schedule<TIdleCheck>(read.LastMessage + read.Mode.IdleTimeout, Self_, Self_, TIdleCheck{.Id = id});
    }

    // A read is idle once it has taken all its partition has and had no message for its idle
    // timeout. A message since the check was set moves the check on; one not yet at the end
    // leaves it to the next end.
    void OnIdleCheck(uint64_t id) {
        auto found = Reads_.find(id);
        if (found == Reads_.end()) {
            return;
        }
        auto& read = found->second;
        read.CheckPending = false;
        if (!read.AtEnd) {
            return;
        }
        if (NNet::TClock::now() < read.LastMessage + read.Mode.IdleTimeout) {
            ScheduleIdleCheck(id, read);
            return;
        }
        read.Inbox->MarkIdle(read.Next);
    }

    void OnEndOffset(rd_kafka_event_t* event) {
        if (rd_kafka_event_type(event) != RD_KAFKA_EVENT_LISTOFFSETS_RESULT) {
            return;
        }
        const auto id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rd_kafka_event_opaque(event)));
        auto found = Reads_.find(id);
        // The scan closed its inbox meanwhile.
        if (found == Reads_.end()) {
            return;
        }
        auto& read = found->second;
        if (rd_kafka_event_error(event)) {
            Fail(id, rd_kafka_event_error_string(event));
            return;
        }
        size_t count = 0;
        const auto** infos = rd_kafka_ListOffsets_result_infos(rd_kafka_event_ListOffsets_result(event), &count);
        if (count != 1) {
            Fail(id, "the brokers sent no end offset");
            return;
        }
        const auto* partition = rd_kafka_ListOffsetsResultInfo_topic_partition(infos[0]);
        if (partition->err) {
            Fail(id, rd_kafka_err2str(partition->err));
            return;
        }
        read.End = partition->offset;
        // A request lost to a disconnect still succeeds, with no offset: the partition is not empty.
        if (read.End < 0) {
            Fail(id, "the end offset is unknown");
            return;
        }
        if (read.End == 0) {
            Finish(id);
            return;
        }
        Consume(id, read, RD_KAFKA_OFFSET_BEGINNING);
    }

    void Consume(uint64_t id, TRead& read, int64_t offset) {
        auto& client = *read.Client;
        if (rd_kafka_consume_start_queue(Topic(client, read.Topic), read.Partition, offset, client.Messages) != 0) {
            Fail(id, rd_kafka_err2str(rd_kafka_last_error()));
            return;
        }
        read.Started = true;
    }

    void OnMessage(const TClient& client, const rd_kafka_message_t& message) {
        if (message.err) {
            OnError(client, rd_kafka_topic_name(message.rkt), message.partition, message.err, message.offset,
                rd_kafka_message_errstr(&message));
            return;
        }
        auto found = ReadOf_.find(TPartitionKey{&client, rd_kafka_topic_name(message.rkt), message.partition});
        // What a stopped read had fetched.
        if (found == ReadOf_.end()) {
            return;
        }
        const auto id = found->second;
        auto& read = Reads_.at(id);
        // Past a transaction marker before the end.
        if (message.offset >= read.End) {
            Finish(id);
            return;
        }
        // Fetched again after a resume.
        if (message.offset < read.Next) {
            return;
        }
        if (read.First < 0) {
            read.First = message.offset;
        }
        read.Next = message.offset + 1;
        read.LastMessage = NNet::TClock::now();
        read.AtEnd = false;
        if (read.Batch.empty()) {
            Touched_.push_back(id);
        }
        auto value = message.len ? std::string(static_cast<const char*>(message.payload), message.len) : std::string();
        read.Batch.push_back({.Offset = message.offset, .Value = std::move(value)});
        if (read.Next >= read.End) {
            Finish(id);
        }
    }

    // The messages of the read since its last flush go to its inbox as one batch.
    void Flush(TRead& read) {
        if (!read.Batch.empty() && !read.Inbox->Push(std::exchange(read.Batch, {})) && !read.Paused) {
            SetPaused(read, true);
        }
    }

    void OnChanged(uint64_t id) {
        auto found = Reads_.find(id);
        if (found == Reads_.end()) {
            return;
        }
        auto& read = found->second;
        if (read.Inbox->Closed()) {
            if (Logger_) {
                Logger_(read.First < 0
                    ? std::format("Kafka: {} partition {} read no message until its scan closed", read.Topic,
                        read.Partition)
                    : std::format("Kafka: {} partition {} read offsets [{}, {}) until its scan closed", read.Topic,
                        read.Partition, read.First, read.Next));
            }
            Stop(id);
        } else if (read.Paused) {
            SetPaused(read, false);
        }
    }

    void SetPaused(TRead& read, bool paused) {
        auto* partitions = PartitionList(read.Topic, read.Partition);
        if (paused) {
            rd_kafka_pause_partitions(read.Client->Handle, partitions);
        } else {
            rd_kafka_resume_partitions(read.Client->Handle, partitions);
        }
        rd_kafka_topic_partition_list_destroy(partitions);
        read.Paused = paused;
    }

    void Finish(uint64_t id) {
        auto& read = Reads_.at(id);
        // A full inbox is no reason to pause a read that ends.
        if (!read.Batch.empty()) {
            read.Inbox->Push(std::exchange(read.Batch, {}));
        }
        read.Inbox->Finish();
        if (Logger_) {
            Logger_(std::format("Kafka: {} partition {} read offsets [{}, {})", read.Topic, read.Partition,
                read.First < 0 ? read.End : read.First, read.End));
        }
        Stop(id);
    }

    void Fail(uint64_t id, const std::string& error) {
        auto& read = Reads_.at(id);
        read.Inbox->Fail(std::format("Kafka topic '{}' partition {} on '{}': {}", read.Topic, read.Partition, read.Brokers, error));
        Stop(id);
    }

    void Stop(uint64_t id) {
        auto& read = Reads_.at(id);
        auto& client = *read.Client;
        if (read.Started) {
            // The pause would outlast the stop and hold the next read of the partition.
            if (read.Paused) {
                SetPaused(read, false);
            }
            // It waits for the consumer's own thread to drop the partition, with no broker round trip.
            rd_kafka_consume_stop(Topic(client, read.Topic), read.Partition);
        }
        client.Partitions.erase({read.Topic, read.Partition});
        ReadOf_.erase(TPartitionKey{&client, read.Topic, read.Partition});
        Reads_.erase(id);
    }

    IActorRuntime& Runtime_;
    const std::function<void(const std::string&)> Logger_;
    TActorId Self_;
    std::vector<std::unique_ptr<TClient>> Clients_;
    std::unordered_map<uint64_t, TRead> Reads_;
    std::map<TPartitionKey, uint64_t> ReadOf_;
    // The reads with values to flush.
    std::vector<uint64_t> Touched_;
};

} // namespace

TKafkaReader::TKafkaReader(const NRemote::TRuntimeResources& node, size_t inboxBytes,
    std::chrono::milliseconds metadataTimeout)
    : Node_(node)
    , InboxBytes_(inboxBytes)
    , MetadataTimeout_(metadataTimeout)
    , MetadataThread_([this] {
        ServeMetadata();
    })
{}

TKafkaReader::~TKafkaReader() {
    Stop();
    for (auto& [brokers, handle] : Metadata_) {
        rd_kafka_destroy(handle);
    }
}

void TKafkaReader::Stop() {
    std::deque<TMetadataRequest> dropped;
    {
        std::lock_guard lock(Mutex_);
        Stopping_ = true;
        dropped.swap(Requests_);
    }
    HasRequests_.notify_one();
    if (MetadataThread_.joinable()) {
        MetadataThread_.join();
    }
}

TActorId TKafkaReader::Actor() {
    std::call_once(Started_, [&] {
        auto& runtime = *Node_.Runtime;
        Actor_ = runtime.Register(std::make_unique<TKafkaActor>(runtime, Node_.Logger));
    });
    return Actor_;
}

void TKafkaReader::Partitions(const std::string& brokers, const std::string& topic, TPartitionsDone done) {
    // Registers the actor, which the thread sends the answer to.
    Actor();
    {
        std::lock_guard lock(Mutex_);
        // Nothing would answer it, and its `done` would keep the reader through the table.
        if (Stopping_) {
            return;
        }
        auto same = std::ranges::find_if(Requests_, [&](const TMetadataRequest& request) {
            return request.Brokers == brokers && request.Topic == topic;
        });
        if (same == Requests_.end()) {
            same = Requests_.insert(Requests_.end(), TMetadataRequest{.Brokers = brokers, .Topic = topic});
        }
        same->Done.push_back(std::move(done));
    }
    HasRequests_.notify_one();
}

void TKafkaReader::ServeMetadata() {
    std::unique_lock lock(Mutex_);
    while (true) {
        HasRequests_.wait(lock, [this] {
            return !Requests_.empty() || Stopping_;
        });
        if (Stopping_) {
            return;
        }
        // The front request stays queued during the call, so the requests for its pair join it.
        const auto brokers = Requests_.front().Brokers;
        const auto topic = Requests_.front().Topic;
        lock.unlock();
        auto partitions = AskPartitions(brokers, topic);
        lock.lock();
        if (Stopping_) {
            return;
        }
        // Sent under the lock, so nothing goes to the actor once Stop has had it.
        Node_.Runtime->Send<TPartitionsAnswer>(Actor_, Actor_, TPartitionsAnswer{
            .Done = std::move(Requests_.front().Done),
            .Partitions = std::move(partitions),
        });
        Requests_.pop_front();
    }
}

// Any live broker answers rd_kafka_metadata, which admin requests such as DescribeTopics do not:
// they wait for the controller.
std::expected<int32_t, std::string> TKafkaReader::AskPartitions(const std::string& brokers, const std::string& topic) {
    auto fail = [&](const std::string& error) {
        return std::unexpected(std::format("Kafka topic '{}' on '{}': {}", topic, brokers, error));
    };
    auto found = Metadata_.find(brokers);
    if (found == Metadata_.end()) {
        try {
            found = Metadata_.emplace(brokers, MakeConsumer(brokers)).first;
        } catch (const std::exception& e) {
            return fail(e.what());
        }
    }
    auto* known = rd_kafka_topic_new(found->second, topic.c_str(), nullptr);
    const rd_kafka_metadata_t* metadata = nullptr;
    const auto timeoutMs = static_cast<int>(MetadataTimeout_.count());
    const auto err = rd_kafka_metadata(found->second, 0, known, &metadata, timeoutMs);
    rd_kafka_topic_destroy(known);
    if (err) {
        return fail(rd_kafka_err2str(err));
    }
    std::unique_ptr<const rd_kafka_metadata_t, decltype(&rd_kafka_metadata_destroy)> owned(metadata, &rd_kafka_metadata_destroy);
    if (metadata->topic_cnt != 1 || metadata->topics[0].err || metadata->topics[0].partition_cnt <= 0) {
        return fail(metadata->topic_cnt == 1 && metadata->topics[0].err
            ? rd_kafka_err2str(metadata->topics[0].err) : "it has no partitions");
    }
    return metadata->topics[0].partition_cnt;
}

std::shared_ptr<TKafkaInbox> TKafkaReader::Read(const std::string& brokers, const std::string& topic, int32_t partition,
    TKafkaReadMode mode, TSourceWake wake)
{
    auto& runtime = *Node_.Runtime;
    const auto actor = Actor();
    const auto id = NextRead_.fetch_add(1, std::memory_order_relaxed);
    auto inbox = std::make_shared<TKafkaInbox>(InboxBytes_, std::move(wake), [&runtime, actor, id] {
        runtime.Send<TInboxChanged>(actor, actor, TInboxChanged{.Id = id});
    });
    runtime.Send<TStartRead>(actor, actor, TStartRead{
        .Id = id,
        .Brokers = brokers,
        .Topic = topic,
        .Partition = partition,
        .Mode = mode,
        .Inbox = inbox,
    });
    return inbox;
}

} // namespace NKafka
} // namespace NQdb
