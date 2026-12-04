#include <coroio/all.hpp>
#include <coroio/actors/threaded_inbound.hpp>

#include "compile_thread.h"

namespace NQdb {
namespace NRemote {

using namespace NNet::NActors;

TCompileThread::TCompileThread()
    : Thread_([this] {
        Loop();
    })
{}

TCompileThread::~TCompileThread()
{
    std::deque<std::function<void()>> dropped;
    {
        std::lock_guard lock(Mutex_);
        Stopping_ = true;
        dropped.swap(Jobs_);
    }
    HasWork_.notify_one();
    Thread_.join();
}

void TCompileThread::Attach(TNodeId node, TActorSystem& system)
{
    Deliveries_.emplace(node, std::make_unique<TQueuedDelivery>(system));
}

void TCompileThread::Attach(TNodeId node, IActorRuntime& runtime)
{
    Runtimes_.emplace(node, &runtime);
}

void TCompileThread::Free(std::shared_ptr<void> object)
{
    Push([object = std::move(object)] {});
}

void TCompileThread::Submit(TActorId to, TMessageId messageId, std::function<std::optional<TBlob>()> job)
{
    if (const auto runtime = Runtimes_.find(to.NodeId()); runtime != Runtimes_.end()) {
        Push([&runtime = *runtime->second, to, messageId, job = std::move(job)] {
            if (auto blob = job()) {
                runtime.Send(to, to, messageId, std::move(*blob));
            }
        });
        return;
    }
    Push([&delivery = *Deliveries_.at(to.NodeId()), to, messageId, job = std::move(job)] {
        auto blob = job();
        if (!blob) {
            return;
        }
        auto batch = std::make_unique<TEnvelopeBatch>();
        batch->Envelopes.push_back({.Sender = to, .Recipient = to, .MessageId = messageId, .Blob = std::move(*blob)});
        delivery.Deliver(std::move(batch));
    });
}

void TCompileThread::Push(std::function<void()> job)
{
    {
        std::lock_guard lock(Mutex_);
        Jobs_.push_back(std::move(job));
    }
    HasWork_.notify_one();
}

void TCompileThread::Loop()
{
    std::unique_lock lock(Mutex_);
    while (true) {
        HasWork_.wait(lock, [this] {
            return !Jobs_.empty() || Stopping_;
        });
        if (Stopping_) {
            return;
        }
        auto job = std::move(Jobs_.front());
        Jobs_.pop_front();
        lock.unlock();
        job();
        // What the job holds, such as the plan of a cancelled query, is freed here, off the actor thread.
        job = nullptr;
        lock.lock();
    }
}

} // namespace NRemote
} // namespace NQdb
