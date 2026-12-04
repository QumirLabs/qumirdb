#pragma once

#include <coroio/actors/actor.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <ostream>
#include <string>

namespace NQdb {
namespace NRemote {

// How long the handlers of a node's actors run, by actor kind and message: a long
// handler stalls every actor and socket of its thread. The loops of a TPoolActorSystem
// add at once, so it takes a lock.
class THandlerTimes {
public:
    // The upper bounds of the buckets; the last bucket has none.
    static constexpr std::array<std::chrono::microseconds, 6> Bounds{
        std::chrono::microseconds(100),
        std::chrono::milliseconds(1),
        std::chrono::milliseconds(10),
        std::chrono::milliseconds(50),
        std::chrono::milliseconds(100),
        std::chrono::seconds(1),
    };

    struct TRow {
        uint64_t Count = 0;
        std::chrono::nanoseconds Max{};
        std::array<uint64_t, Bounds.size() + 1> Buckets{};
    };

    // The rows of one kind by message id; they stay at their address.
    using TKind = std::map<NNet::NActors::TMessageId, TRow>;

    TKind& Kind(const std::string& name);
    void Add(TKind& kind, NNet::NActors::TMessageId message, std::chrono::nanoseconds duration);

    // Everything since the start: a line per kind and message with the count, the
    // longest run and the count of each bucket.
    void Report(std::ostream& out) const;

private:
    mutable std::mutex Mutex_;
    std::map<std::string, TKind> Kinds_;
};

// `actor` with its handlers counted in `times` under `kind`; with null `times`, `actor` itself.
// Its teardown on TPoison, BeforeUnregister and the destructor, counts as the TPoison handler.
NNet::NActors::IActor* TimeHandlers(THandlerTimes* times, const std::string& kind, NNet::NActors::IActor* actor);

} // namespace NRemote
} // namespace NQdb
