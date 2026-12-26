#pragma once

#include <qdb/exec/stage.h>
#include <qdb/io/io_fwd.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/kernel/generated_fwd.h>

#include <qumir/parser/ast.h>
#include <qumir/parser/type_factory.h>

#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace NQumir {
class TLLVMRunner;
namespace NIR {
struct TFunction;
} // namespace NIR
} // namespace NQumir

class TStringArena;

namespace NQdb {

class TRuntimeContext;
struct TVmProgram;

// The parameters the host creates every kernel with: the query's regex handles,
// the task's string arena to allocate strings in, the stage's words; one
// instance per task, fixed between calls. KernelParams in qumirdb.oz and the
// exported browser layout mirror it.
struct TKernelParams {
    void** Regexes;
    TStringArena* Strings;
    // The stage's words from the plan.
    const int64_t* Words;
};
static_assert(sizeof(TKernelParams) == 24);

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

// Kernel ABI: arguments are pointers, integers up to 64 bits or bool; the
// result is void, an integer or bool.
template <typename T>
constexpr bool IsKernelArg() {
    if constexpr (std::is_pointer_v<T>) {
        return true;
    } else if constexpr (std::is_integral_v<T>) {
        return sizeof(T) <= sizeof(int64_t);
    } else {
        return false;
    }
}

template <typename T>
constexpr bool IsKernelResult() {
    return std::is_void_v<T> || IsKernelArg<T>();
}

template <typename>
inline constexpr bool IsKernelSignature = false;

template <typename R, typename... TArgs>
inline constexpr bool IsKernelSignature<R (*)(TArgs...)> =
    IsKernelResult<R>() && (IsKernelArg<TArgs>() && ...);

// The VM passes every argument and result as one 64-bit word.
template <typename T>
int64_t ToKernelWord(T value) {
    if constexpr (std::is_pointer_v<T>) {
        return reinterpret_cast<intptr_t>(value);
    } else {
        return static_cast<int64_t>(value);
    }
}

template <typename R, typename... TParams, typename... TArgs>
std::vector<int64_t> ToKernelWords(R (*)(TParams...), TArgs... args) {
    return {ToKernelWord<TParams>(args)...};
}

template <typename T>
T FromKernelWord(int64_t word) {
    if constexpr (std::is_same_v<T, bool>) {
        // Only the low byte of a bool register is defined.
        return (word & 0xff) != 0;
    } else if constexpr (std::is_pointer_v<T>) {
        return reinterpret_cast<T>(word);
    } else {
        return static_cast<T>(word);
    }
}

// Machine binding for one generated kernel program. Created empty at
// generation time; filled exactly once by FinalizeKernels for one backend.
struct TKernelSlot {
    // The query's type factory: declared first, so it outlives Runner and Vm,
    // whose compiled program refers to its types.
    std::shared_ptr<NQumir::NAst::TTypeFactory> Types;
    // LLVM: parallel to TGeneratedKernel::Entrypoints; nullptr until bound.
    std::vector<void*> Fns;
    // Owns the JIT'd code: the pointers are valid while this lives.
    std::shared_ptr<NQumir::TLLVMRunner> Runner;
    // Cache path and LoadKernelImage (Runner empty): keeps the LLJIT alive.
    std::shared_ptr<void> JitLifetime;
    // VM: the query's prepared program and the function of each entrypoint.
    std::shared_ptr<TVmProgram> Vm;
    std::vector<NQumir::NIR::TFunction*> VmFns;

    // Calls entrypoint `index` on the calling thread; TFn is its native
    // function pointer type. The VM runs it on the context's instance.
    template <typename TFn, typename... TArgs>
    auto Call(size_t index, TArgs... args) const {
        static_assert(IsKernelSignature<TFn>, "kernel signature violates the kernel ABI");
        using TResult = std::invoke_result_t<TFn, TArgs...>;
        if (!Vm) {
            return reinterpret_cast<TFn>(Fns[index])(args...);
        }
        if constexpr (std::is_void_v<TResult>) {
            CallVm<TFn>(index, args...);
        } else {
            return FromKernelWord<TResult>(CallVm<TFn>(index, args...));
        }
    }

private:
    // Out of line so the native call sites stay small.
    template <typename TFn, typename... TArgs>
    [[gnu::noinline, gnu::cold]] int64_t CallVm(
        size_t index, TArgs... args) const
    {
        if (auto* context = TryExecutionContext()) {
            return context->Invoke(Vm, *VmFns[index], ToKernelWords(TFn{}, args...));
        }
        // Raw callers own their allocations, as on the LLVM path. Processor
        // methods and scheduler tasks already establish a heap/context scope.
        TExecutionContext context;
        return context.Invoke(Vm, *VmFns[index], ToKernelWords(TFn{}, args...));
    }
};

// One kernel program attached to the physical plan as an AST. A finalizer
// then either JITs it (fills Slot) or compiles it to wasm.
struct TGeneratedKernel {
    std::string Name;                       // "filter", "join", "aggregate.update", ...
    std::string Stage;                      // diagnostic label; never an identity key
    TExecStageId ExecStageId = InvalidExecStageId;
    std::vector<std::string> Entrypoints;
    NQumir::NAst::TExprPtr Ast;
    // Set by FinalizeKernels: keeps the finalized program alive.
    std::shared_ptr<void> Storage;
    std::shared_ptr<TRuntimeContext> RuntimeContext;
    std::shared_ptr<TKernelSlot> Slot;
    bool ExportArtifacts = true;
    // Position in the compiler's sink (0 without a sink); equals the kernel's image index.
    uint32_t Index = 0;

    // Aggregate kernels only: the string metadata buffers of the table, for its stage words.
    std::vector<int64_t> AggStringMetadataBuffers;
    // Grouping sets only: the string metadata buffers of the merge program.
    std::vector<int64_t> AggMergeStringMetadataBuffers;
};

} // namespace NQdb
