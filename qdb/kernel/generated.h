#pragma once

#include <qdb/exec/stage.h>
#include <qdb/kernel/execution_context.h>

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
struct TRowSet;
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
};
inline constexpr int64_t KernelNoInput = -1;
using TKernelCreateFn = void* (*)(const TKernelParams* params);
using TKernelExecuteFn = int64_t (*)(void* state, int64_t port, TRowSet* input, TRowSet* output);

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

    // Sort kernels only: resolved key metadata retained with the lowered plan.
    struct TSortKeyMeta {
        int32_t Index = 0;
        int32_t WidthBytes = 0;
        bool IsString = false;
        // i64 work slots per row that this key's sort needs (RowIdSortOf).
        int32_t WorkSlots = 1;
        bool Desc = false;
    };
    std::vector<TSortKeyMeta> SortKeys;

    // Aggregate kernels only: output layout retained with the lowered plan.
    // Agg-output nullability is a kernel property (sum/min/max over a nullable
    // argument) that the plan's output schema does not carry.
    struct TAggKeyMeta {
        bool IsString = false;
        bool IsNullable = false;
    };
    struct TAggValueMeta {
        bool IsNullable = false;
    };
    std::vector<int64_t> AggStringMetadataBuffers;
    std::vector<TAggKeyMeta> AggKeys;
    std::vector<TAggValueMeta> AggValues;
};

} // namespace NQdb
