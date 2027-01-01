#pragma once

#include <qdb/kernel/backend.h>
#include <qdb/kernel/generated.h>

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace NQdb {

namespace NKernel {
class TQueryModules;
} // namespace NKernel

// Compiled native code of kernels that another process loads without compiling.
// Object is one relocatable PIC object; runtime helpers stay undefined symbols
// that the loader binds by name.
struct TKernelImage {
    std::string Object;
    // Cached library objects that Object calls; empty without a cache dir.
    std::vector<std::string> Dependencies;
    // Per kernel: the linked entry names, parallel to TGeneratedKernel::Entrypoints.
    std::vector<std::vector<std::string>> Entrypoints;

    void Fields(this auto& self, auto& v)
    {
        v(self.Object);
        v(self.Dependencies);
        v(self.Entrypoints);
    }
};

// Deduplicates and fuses `kernels` as FinalizeKernels does and compiles them once; binds no slot.
// With the llvm backend a non-empty cacheDir persists the library objects there (created if missing)
// and the image carries them in Dependencies; tpde has no cache, vm throws (an image is native code).
// Fusion rewrites the ASTs, so the kernels cannot be finalized afterwards. The kernels
// are built in the factory of the query's `modules`, which composes them.
TKernelImage CompileKernelImage(
    std::span<TGeneratedKernel> kernels,
    NKernel::TQueryModules& modules,
    EKernelBackend backend = EKernelBackend::Llvm,
    const std::string& cacheDir = {});

// Links the image into this process and binds slots[i] to kernel i. perf writes
// perf jitdump records of the linked code (Linux).
void LoadKernelImage(
    const TKernelImage& image, std::span<const std::shared_ptr<TKernelSlot>> slots, bool perf = false);

std::string SerializeKernelImage(const TKernelImage& image);
// Throws std::runtime_error on truncated or malformed input.
TKernelImage DeserializeKernelImage(std::string_view bytes);

} // namespace NQdb
