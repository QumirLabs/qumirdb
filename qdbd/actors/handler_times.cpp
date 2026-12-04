#include "handler_times.h"

#include <coroio/actors/actorsystem.hpp>

#include <algorithm>
#include <format>
#include <memory>
#include <optional>

namespace NQdb {
namespace NRemote {

using namespace NNet::NActors;

namespace {

using TClock = std::chrono::steady_clock;

double Milliseconds(std::chrono::nanoseconds duration)
{
    return std::chrono::duration<double, std::milli>(duration).count();
}

class TTimedActor : public IActor {
public:
    TTimedActor(THandlerTimes& times, THandlerTimes::TKind& kind, IActor* actor)
        : Times_(times)
        , Kind_(kind)
        , Actor_(actor)
    {}

    // A teardown starts in BeforeUnregister; the actor system destroys its actors without it.
    ~TTimedActor() override
    {
        const auto start = TClock::now();
        Actor_.reset();
        if (Teardown_) {
            Times_.Add(Kind_, TPoison::MessageId, *Teardown_ + (TClock::now() - start));
        }
    }

    void Receive(TMessageId messageId, TBlob blob, TActorContext::TPtr ctx) override
    {
        const auto start = TClock::now();
        Actor_->Receive(messageId, std::move(blob), std::move(ctx));
        Times_.Add(Kind_, messageId, TClock::now() - start);
    }

    void AfterRegister(TActorContext::TPtr ctx) override
    {
        Actor_->AfterRegister(std::move(ctx));
    }

    void BeforeUnregister(TActorContext::TPtr ctx) override
    {
        const auto start = TClock::now();
        Actor_->BeforeUnregister(std::move(ctx));
        Teardown_ = TClock::now() - start;
    }

private:
    THandlerTimes& Times_;
    THandlerTimes::TKind& Kind_;
    std::unique_ptr<IActor> Actor_;
    std::optional<std::chrono::nanoseconds> Teardown_;
};

} // namespace

THandlerTimes::TKind& THandlerTimes::Kind(const std::string& name)
{
    std::lock_guard lock(Mutex_);
    return Kinds_[name];
}

void THandlerTimes::Add(TKind& kind, TMessageId message, std::chrono::nanoseconds duration)
{
    std::lock_guard lock(Mutex_);
    auto& row = kind[message];
    ++row.Count;
    row.Max = std::max(row.Max, duration);
    const auto bucket = std::ranges::find_if(Bounds, [&](auto bound) {
        return duration <= bound;
    });
    ++row.Buckets[bucket - Bounds.begin()];
}

void THandlerTimes::Report(std::ostream& out) const
{
    std::lock_guard lock(Mutex_);
    out << "[QumirDB] actor handlers: kind message count max_ms, then the count up to";
    for (const auto bound : Bounds) {
        out << ' ' << Milliseconds(bound);
    }
    out << " ms and above\n";
    for (const auto& [name, kind] : Kinds_) {
        for (const auto& [message, row] : kind) {
            out << std::format("[QumirDB]   {} {} {} {:.3f} |", name, message, row.Count, Milliseconds(row.Max));
            for (const auto count : row.Buckets) {
                out << ' ' << count;
            }
            out << '\n';
        }
    }
}

IActor* TimeHandlers(THandlerTimes* times, const std::string& kind, IActor* actor)
{
    if (!times) {
        return actor;
    }
    return new TTimedActor(*times, times->Kind(kind), actor);
}

} // namespace NRemote
} // namespace NQdb
