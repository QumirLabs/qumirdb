#include <coroio/all.hpp>
#include <coroio/actors/actor.hpp>

#include "compile_thread.h"

#include <system_error>

namespace NQdb {
namespace NRemote {

using namespace NNet::NActors;

TCompileThread::TCompileThread()
{
    // Parsing, planning and lowering recurse once per level of the query. macOS gives threads other than
    // the main one 512 KB, which ends near 135 nested calls (#938); glibc gives them RLIMIT_STACK, 8 MB.
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, size_t{8} << 20);
    const int error = pthread_create(&Thread_, &attr, [](void* self) -> void* {
        static_cast<TCompileThread*>(self)->Loop();
        return nullptr;
    }, this);
    pthread_attr_destroy(&attr);
    if (error != 0) {
        throw std::system_error(error, std::generic_category(), "cannot start the compile thread");
    }
}

TCompileThread::~TCompileThread()
{
    std::deque<std::function<void()>> dropped;
    {
        std::lock_guard lock(Mutex_);
        Stopping_ = true;
        dropped.swap(Jobs_);
    }
    HasWork_.notify_one();
    pthread_join(Thread_, nullptr);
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
    Push([&runtime = *Runtimes_.at(to.NodeId()), to, messageId, job = std::move(job)] {
        if (auto blob = job()) {
            runtime.Send(to, to, messageId, std::move(*blob));
        }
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
