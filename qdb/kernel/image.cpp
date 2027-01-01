#include <qdb/kernel/image.h>

#include <qdb/kernel/compiler.h>
#include <qdb/kernel/finalize_fused.h>
#include <qdb/kernel/query_modules.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/utils/binary_io.h>

#include <qumir/codegen/llvm/llvm_runner.h>
#ifdef QUMIR_ENABLE_TPDE
#include <qumir/codegen/tpde/tpde_backend.h>
#endif

#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

namespace NQdb {

namespace {

std::string ReadFile(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream bytes;
    bytes << in.rdbuf();
    if (!in && !in.eof()) {
        throw std::runtime_error("cannot read cached object " + path);
    }
    return bytes.str();
}

} // namespace

TKernelImage CompileKernelImage(
    std::span<TGeneratedKernel> kernels,
    NKernel::TQueryModules& modules,
    EKernelBackend backend,
    const std::string& cacheDir)
{
    if (backend == EKernelBackend::Vm) {
        throw NQumir::TError("kernel images hold native code, kernel.backend=vm is not supported");
    }
    // TODO: check that the slots are not bound yet.
    auto dedup = DeduplicateKernels(kernels, [](const TGeneratedKernel&) {
        return false;
    });
    auto fused = BuildFusedProgram(dedup.Unique);
    DeclareAotFunctions(fused.Program, modules.AotFunctions());

    auto options = KernelRunnerOptions();
    options.NativeCode = true;
    std::unique_ptr<NQumir::NCodeGen::ICodegenBackend> codegen;
#ifdef QUMIR_ENABLE_TPDE
    if (backend == EKernelBackend::Tpde) {
        codegen = std::make_unique<NQumir::NCodeGen::TTpdeBackend>();
    }
#endif
    NQumir::TLLVMRunner runner(std::move(options), std::move(codegen), &modules.Types());
    TKernelImage image;
    // The object cache is built on the partitioned LLVM codegen.
    if (cacheDir.empty() || backend != EKernelBackend::Llvm) {
        auto object = CompileKernelAstToObject(
            runner, modules, {.Ast = fused.Program}, fused.Entrypoints);
        if (!object) {
            throw NQumir::TError(
                std::string("kernel image compilation failed: ") + object.error().what());
        }
        image.Object = std::move(*object);
    } else {
        auto compiled = CompileKernelAstToObjectsCached(
            runner, modules, fused.Program, fused.Entrypoints, cacheDir);
        if (!compiled) {
            throw NQumir::TError(
                std::string("kernel image compilation failed: ") + compiled.error().what());
        }
        for (const auto& path : compiled->ObjectFiles) {
            image.Dependencies.push_back(ReadFile(path));
        }
        for (auto& blob : compiled->ObjectBlobs) {
            image.Dependencies.push_back(std::move(blob));
        }
        image.Object = std::move(compiled->KernelObject);
    }
    for (const auto& [kernel, uniqueIndex] : dedup.Bindings) {
        (void)kernel;
        image.Entrypoints.push_back(fused.UniqueEntrypoints[uniqueIndex]);
    }
    return image;
}

void LoadKernelImage(const TKernelImage& image, std::span<const std::shared_ptr<TKernelSlot>> slots, bool perf)
{
    // TODO: check that the image was compiled by the same binary and CPU.
    // TODO: check that the slot count matches and the slots are not bound yet;
    // FinalizeKernels treats a slot as bound by Runner || Vm, so an image slot would be recompiled.
    NQumir::NRegistry::EnsureQumirDbRuntimeSymbolsLinked();

    std::vector<std::string> names;
    for (const auto& kernelNames : image.Entrypoints) {
        names.insert(names.end(), kernelNames.begin(), kernelNames.end());
    }
    NQumir::NCodeGen::TLlvmRunner linker({.EnablePerfJitEventListener = perf});
    std::string error;
    auto blobs = image.Dependencies;
    blobs.push_back(image.Object);
    auto linked = linker.LinkAndLookup({}, blobs, nullptr, true, names, &error);
    if (linked.Entries.empty() && !names.empty()) {
        throw std::runtime_error("kernel image link failed: " + error);
    }

    for (size_t i = 0; i < slots.size(); ++i) {
        auto& slot = *slots[i];
        slot.Fns.clear();
        for (const auto& name : image.Entrypoints.at(i)) {
            slot.Fns.push_back(linked.Entries.at(name));
        }
        slot.JitLifetime = linked.Lifetime;
    }
}

std::string SerializeKernelImage(const TKernelImage& image)
{
    return ToBinary(image);
}

TKernelImage DeserializeKernelImage(std::string_view bytes)
{
    return ReadBinary<TKernelImage>(bytes, "kernel image");
}

} // namespace NQdb
