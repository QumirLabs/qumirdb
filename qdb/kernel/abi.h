#pragma once

#include <qdb/io/io_fwd.h>

#include <cstdint>

class TStringArena;

namespace NQdb {

// A query error that a kernel stops on: it sets Failure in its counters and returns
// KernelError, and the task throws the error.
enum EKernelFailure : int64_t {
    KernelFailureNone = 0,
    // A windowed aggregate got a row of a closed window, and `late` of its stream is fail.
    KernelFailureLateWindowRow = 1,
    // A windowed aggregate holds more groups in its open windows than stream:max_window_groups.
    KernelFailureWindowGroups = 2,
};

// The numbers a kernel reports: memory of its task, which the kernel writes in its calls
// and the task reads between them.
struct TKernelCounters {
    // Copies of rows into closed windows that a windowed aggregate dropped (late = drop).
    int64_t LateWindowRows = 0;
    // An EKernelFailure, and those of KernelFailureWindowGroups: the open groups, the cap, the
    // window bound and the EValueKind of its time.
    int64_t Failure = 0;
    int64_t Groups = 0;
    int64_t MaxGroups = 0;
    uint64_t Bound = 0;
    int64_t Time = 0;
};

// The parameters the host creates every kernel with: the query's regex handles,
// the task's string arena to allocate strings in, the stage's words, the task's
// counters, the cache a core has to itself; one instance per task, fixed between
// calls. KernelParams in qumirdb.oz mirrors it.
struct TKernelParams {
    void** Regexes;
    TStringArena* Strings;
    // The stage's words from the plan.
    const int64_t* Words;
    TKernelCounters* Counters;
    // The host's own L2CacheBytesPerCore: the plan may come from another machine.
    int64_t CacheBytes;
};

// The stage kernel ABI (#298). Entry 0 creates the state, opaque to the host,
// from its parameters. Entry 1, execute, takes the next batch of input port
// `port` (null at its end), or with KernelNoInput none, fills at most one output
// and returns an EKernelStatus. An output with an owner record (Private) owns it
// even without rows; the host releases such an output at once. No kernel has a
// destroy entry yet: the state lives in the task heap, which the query frees.
enum EKernelStatus : int64_t {
    // NEED_INPUT(p) is KernelNeedInput + p, p >= 0: the next batch of input port p.
    KernelNeedInput = 0,
    // The next output: a call with port KernelNoInput.
    KernelHasOutput = -2,
    KernelFinished = -3,
    // The kernel failed, and the task fails the query. Not a port: a call without
    // input has port KernelNoInput.
    KernelError = -1,
    // PREFER_INPUT(p) is KernelPreferInput - p, p >= 0: the next batch of port p, or
    // of any other open port while p has none. Tasks of one stage that each wait for
    // a different port block each other's shuffles for good.
    KernelPreferInput = -4,
};
inline constexpr int64_t KernelNoInput = -1;
// Entry 2, flush, takes a watermark of input port `port`: every later row of the port has an
// event time at or after `bound` (TWatermark). The host calls it only while the last execute
// asked for input, and the kernel answers an EKernelFlush. Execute's statuses leave no room
// for it, so it is an entry of its own.
//
// The answers as the host sees them. Lanes move right: on a lane, the item farthest right
// went first. b{7,9} is a batch with rows at event times 7 and 9; W10 is a watermark of 10.
//
// Passed: a filter keeps no rows between batches, so the same W10 goes on after b{9}.
//
//                                    +----------------+
//   -- b{11,14} -- W10 -- b{7,9} --> | filter         | -- b{11,14} -- W10 -- b{9} -->
//                                    | flush(0, 10)   |
//                                    |   => Passed    |
//                                    +----------------+
//
// Held: until the table ends, the stored probe rows 7 and 9 can still pair with a new table
// row, and a pair carries the probe's time. A W of the table side is never passed on.
//
//   probe -- b{11} -- W10 -- b{7,9} ----+
//                                       |    +-----------+
//                                       +--> | hash join | --> pairs
//                                       |    +-----------+
//   table -- end -- t2 -- t1 -----------+
//
//   step  arrives       kernel                           goes out
//   ----  ------------  -------------------------------  ----------------------------
//   1     table t1      stores t1                        -
//   2     probe b{7,9}  stores 7, 9, pairs them with t1  pairs at 7, 9
//   3     probe W10     flush(probe, 10) => Held         nothing: the host keeps W10
//   4     table t2      pairs the stored 7, 9 with t2    pairs at 7, 9, older than 10
//   5     table end     flush again => Passed            W10
//   6     probe b{11}   pairs 11 with the table          pairs at 11
//
// Output and Taken (a windowed aggregate; w0 is the window that starts at 0): each call fills
// one batch, which the host pushes before it calls again with the same bound. Taken keeps W.
//
//                          +------------------------+
//   -- W10 -- b{w0,w5} --> | windowed aggregate     | -- rows of w5 -- rows of w0 -->
//                          | flush(0, 10) => Output | <- the rows of w0
//                          | flush(0, 10) => Output | <- the rows of w5
//                          | flush(0, 10) => Taken  | <- frees w0 and w5; W10 stops
//                          +------------------------+
//
//                                  +------------------------+
//   -- b{w15} -- W10 -- b{w10} --> | windowed aggregate     | --> nothing yet
//                                  | flush(0, 10) => Taken  | <- no window starts before 10
//                                  +------------------------+
enum EKernelFlush : int64_t {
    // It filled `output`: the host pushes it, then calls flush again with the same bound.
    KernelFlushOutput = 0,
    // The bound holds for the output too: the host passes it on.
    KernelFlushPassed = 1,
    // The kernel keeps the bound for itself.
    KernelFlushTaken = 2,
    // Rows before the bound may still come out: the host calls flush again after the next
    // execute that asks for input, until the port ends.
    KernelFlushHeld = 3,
};
// How the host drives the three entries (TKernelTask). held[p] is the last bound of port p
// whose flush answered Held, none at first (TKernelTask::Held_).
//
//   state  = create(&params)                              once, before the first execute
//   status = execute(state, KernelNoInput, null, &out)    the kernel says what it wants
//   loop:
//     push out if it has rows                             at most one output per call
//     switch status:
//       NEED_INPUT(p)     read the next item of port p:
//                           a batch      -> status = execute(state, p, &batch, &out)
//                           its end      -> status = execute(state, p, null, &out);
//                                           held[p] = none
//                           a watermark  -> on_watermark(p, bound); status stays as it was
//                           nothing yet  -> the task sleeps until p has an item
//       PREFER_INPUT(p)   the same, from p or, while p has none, from any other open port
//       HAS_OUTPUT        status = execute(state, KernelNoInput, null, &out)
//       FINISHED          end the output lane; no more calls
//       ERROR             fail the query
//     after an execute that asks for input, for each port q with held[q]:
//       on_watermark(q, held[q]), stopping at the first that hands something on
//
//   on_watermark(p, bound):
//     loop:
//       answer = flush(state, p, bound, &out)
//       push out if it has rows
//       Output -> call flush again with the same bound    more rows come before the bound
//       Passed -> push the watermark bound after out; held[p] = none; stop
//       Held   -> held[p] = bound; stop                   retried after the next ask
//       Taken  -> held[p] = none; stop                    the kernel keeps it
//
// The batch is lent for the call: a kernel that keeps it moves it out, else the host releases
// it after the call.
using TKernelCreateFn = void* (*)(const TKernelParams* params);
using TKernelExecuteFn = int64_t (*)(void* state, int64_t port, TRowSet* input, TRowSet* output);
using TKernelFlushFn = int64_t (*)(void* state, int64_t port, uint64_t bound, TRowSet* output);

} // namespace NQdb
