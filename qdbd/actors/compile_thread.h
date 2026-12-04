#pragma once

#include <coroio/actors/messages.hpp>

#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace NNet {
namespace NActors {
class IActorRuntime;
class TActorSystem;
class TQueuedDelivery;
} // namespace NActors
} // namespace NNet

namespace NQdb {
namespace NRemote {

// Compiles the queries and links the kernel images of a process, one job at a time:
// a job takes up to seconds, which the actor thread spends on the exchange of other
// queries instead, and the compiler is not checked for concurrent use.
class TCompileThread {
public:
    TCompileThread();
    // Drops the jobs that have not started, waits for the running one, then the deliveries go.
    ~TCompileThread();

    TCompileThread(const TCompileThread&) = delete;
    TCompileThread& operator=(const TCompileThread&) = delete;

    // The messages of jobs for the actors of `node` go through the loop of `system`, which
    // outlives this thread. Called on the thread of the system before its loop runs.
    void Attach(NNet::NActors::TNodeId node, NNet::NActors::TActorSystem& system);
    // The same for the actors of a TPoolActorSystem: `runtime` is its Home(), whose Send takes any thread.
    void Attach(NNet::NActors::TNodeId node, NNet::NActors::IActorRuntime& runtime);

    // Frees `object` here after the jobs queued before it: the plan of a big query takes
    // tens of ms to free.
    void Free(std::shared_ptr<void> object);

    // Runs `job` after the jobs queued before it; the message it returns, if any, goes to `to`.
    // Called by the handlers of `to`'s system, from several loops at once on a pool.
    template <class TMessage>
    void Run(NNet::NActors::TActorId to, std::function<std::optional<TMessage>()> job)
    {
        using namespace NNet::NActors;
        Submit(to, TMessage::MessageId, [job = std::move(job)]() -> std::optional<TBlob> {
            auto message = job();
            if (!message) {
                return std::nullopt;
            }
            return TBlob{
                .Data = TBlob::TRawPtr(new TMessage(std::move(*message)), TBlobDeleter{[](void* object) {
                    delete static_cast<TMessage*>(object);
                }}),
                .Size = sizeof(TMessage),
                .Type = TBlob::PointerType::Near,
            };
        });
    }

private:
    void Submit(NNet::NActors::TActorId to, NNet::NActors::TMessageId messageId,
        std::function<std::optional<NNet::NActors::TBlob>()> job);
    void Push(std::function<void()> job);
    void Loop();

    std::map<NNet::NActors::TNodeId, std::unique_ptr<NNet::NActors::TQueuedDelivery>> Deliveries_;
    std::map<NNet::NActors::TNodeId, NNet::NActors::IActorRuntime*> Runtimes_;
    std::mutex Mutex_;
    std::condition_variable HasWork_;
    std::deque<std::function<void()>> Jobs_;
    bool Stopping_ = false;
    // Started last, once the members it uses exist.
    std::thread Thread_;
};

} // namespace NRemote
} // namespace NQdb
