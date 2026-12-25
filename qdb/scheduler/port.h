#pragma once

#include <qdb/scheduler/connection.h>

#include <cstddef>
#include <cstdint>
#include <optional>

namespace NQdb {

struct TRowSetInstrumentation;

namespace NScheduler {

struct TInputPort {
    IConnection* Connection = nullptr;
    size_t Lane = 0;
    TRowSetInstrumentation* Instrumentation = nullptr;

    // For a task that takes no watermark: one on its lane is a bug (std::logic_error).
    EFetchResult Fetch(TRowSet& rowSet) const;
    // OK with a row set, or WATERMARK with its time in `watermark`.
    EFetchResult Fetch(TRowSet& rowSet, uint64_t& watermark) const;
};

struct TOutputPort {
    IConnection* Connection = nullptr;
    size_t Lane = 0;
    TRowSetInstrumentation* Instrumentation = nullptr;

    bool CanPush() const;
    bool Push(TRowSet&& rowSet) const;
    // A watermark counts no rows or bytes.
    bool PushWatermark(uint64_t time) const;
    void Finish() const;
};

// A watermark a task passes on. It goes out before the task reads on, so it never
// overtakes a row set; a later one replaces it.
struct TPendingWatermark {
    std::optional<uint64_t> Time;

    // Pushes it, if any; false while the output is full.
    bool Push(const TOutputPort& output);
};

enum class EPortKind { Input, Output };

// Moves the task port of Kind bound to {From, FromLane} to {To, ToLane}; an
// unbound port has a null From. The port keeps its instrumentation.
struct TPortRebind {
    EPortKind Kind = EPortKind::Input;
    const IConnection* From = nullptr;
    size_t FromLane = 0;
    IConnection* To = nullptr;
    size_t ToLane = 0;

    // Whether `port` matched and moved.
    bool Apply(TInputPort& port) const;
    bool Apply(TOutputPort& port) const;
};

} // namespace NScheduler
} // namespace NQdb
