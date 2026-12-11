#include <qdb/kernel/finalize.h>

#include <qdb/catalog/external_module.h>
#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/finalize_fused.h>
#include <qdb/kernel/query_modules.h>
#include <qdb/kernel/vm_program.h>

#ifdef QUMIR_ENABLE_TPDE
#include <qumir/codegen/tpde/tpde_backend.h>
#endif

#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace NQdb {

namespace {

// Kept alive as long as any bound slot lives; owns the fused AST.
struct TFusedKernelStorage {
    NQumir::NAst::TExprPtr Program;
    // Native external runtimes must remain loaded while any generated entry
    // point can still be called.
    std::shared_ptr<const TExternalCatalogSnapshot> ExternalCatalog;
};

} // namespace

void FinalizeKernels(
    std::span<TGeneratedKernel> kernels,
    std::shared_ptr<NQumir::NAst::TTypeFactory> types,
    const NKernel::TAnnotationContext& annotation,
    EKernelBackend backend,
    std::ostream* diagnostics,
    const std::string& cacheDir,
    bool perf)
{
    const auto& externalCatalog = annotation.ExternalCatalog;
    auto [unique, bindings] = DeduplicateKernels(kernels, [&](const TGeneratedKernel& kernel) {
        if (kernel.Slot->Runner || kernel.Slot->Vm) {
            if ((kernel.Slot->Vm != nullptr) != (backend == EKernelBackend::Vm)) {
                throw std::logic_error(
                    "FinalizeKernels: kernel '" + kernel.Name + "' is bound for the other backend");
            }
            return true; // already bound
        }
        return false;
    });

    if (unique.empty()) {
        return;
    }

    auto fused = BuildFusedProgram(unique);
    // The object cache is built on the partitioned LLVM codegen.
    const bool useCache = !cacheDir.empty() && backend == EKernelBackend::Llvm;

    if (diagnostics) {
        *diagnostics << "\n========== RUNTIME FUSED FINALIZE ==========\n"
                     << "[kernel-fusion] kernels: " << bindings.size()
                     << ", unique kernels: " << unique.size()
                     << ", type decls: " << fused.TypeDeclCount
                     << ", function decls: " << fused.FunctionDeclCount
                     << ", entrypoints: " << fused.Entrypoints.size()
                     << (backend == EKernelBackend::Vm ? ", backend: vm" : "")
#ifdef QUMIR_ENABLE_TPDE
                     << (backend == EKernelBackend::Tpde ? ", backend: tpde" : "")
#endif
                     << (useCache ? ", cache: on" : "")
                     << "\n";
    }

    auto storage = std::make_shared<TFusedKernelStorage>();
    storage->ExternalCatalog = externalCatalog;
    storage->Program = std::move(fused.Program);

    if (backend == EKernelBackend::Vm) {
        // The VM runs oz code only, not the bitcode or native code of an external module.
        if (externalCatalog && externalCatalog->ReferencesModules(storage->Program)) {
            throw NQumir::TError(
                "the vm kernel backend does not run external modules; use --kernel:backend=llvm");
        }
        auto program = PrepareVmProgram(*annotation.Modules, storage->Program, fused.Entrypoints);
        if (diagnostics) {
            *diagnostics << "========== END RUNTIME FUSED FINALIZE ==========\n";
        }
        for (const auto& [kernel, uniqueIndex] : bindings) {
            kernel->Slot->Types = types;
            kernel->Slot->Vm = program;
            kernel->Slot->VmFns.clear();
            for (const auto& name : fused.UniqueEntrypoints[uniqueIndex]) {
                kernel->Slot->VmFns.push_back(program->Entries.at(name));
            }
            kernel->Storage = storage;
        }
        return;
    }

    DeclareAotFunctions(storage->Program, annotation.Modules->AotFunctions());
    auto options = KernelRunnerOptions();
    options.CoreInput = !(externalCatalog && externalCatalog->HasKumirModules());
    options.NativeCode = true;
    options.EnablePerfJitEventListener = perf;
    options.PrintIr = diagnostics != nullptr;
    options.PrintLlvm = diagnostics != nullptr;
    std::unique_ptr<NQumir::NCodeGen::ICodegenBackend> codegen;
#ifdef QUMIR_ENABLE_TPDE
    if (backend == EKernelBackend::Tpde) {
        codegen = std::make_unique<NQumir::NCodeGen::TTpdeBackend>();
    }
#endif
    auto runner = std::make_shared<NQumir::TLLVMRunner>(std::move(options), std::move(codegen), &annotation.Modules->Types());

    std::expected<std::unordered_map<std::string, void*>, NQumir::TError> compiled;
    std::shared_ptr<void> jitLifetime;
    std::optional<NQumir::NFrontend::TComposeResult> externalProgram;
    if (externalCatalog) {
        auto composed = externalCatalog->ComposeReferenced(storage->Program);
        if (!composed) {
            throw NQumir::TError(composed.error().ToString());
        }
        externalProgram = std::move(*composed);
    }
    auto& modules = *annotation.Modules;
    if (externalProgram) {
        if (diagnostics && !cacheDir.empty()) {
            *diagnostics << "[external-modules] persistent JIT cache bypassed\n";
        }
        compiled = CompileKernelAst(
            *runner, modules, std::move(*externalProgram), fused.Entrypoints);
    } else if (useCache) {
        auto linked = CompileKernelAstCached(
            *runner, modules, storage->Program, fused.Entrypoints, cacheDir);
        if (linked) {
            compiled = std::move(linked->Entries);
            jitLifetime = std::move(linked->Lifetime);
        } else {
            compiled = std::unexpected(std::move(linked.error()));
        }
    } else {
        compiled = CompileKernelAst(
            *runner, modules, {.Ast = storage->Program}, fused.Entrypoints);
    }
    if (diagnostics) {
        *diagnostics << "========== END RUNTIME FUSED FINALIZE ==========\n";
    }

    // A failed compilation reports through the first entry, as a missing entry does.
    static const std::unordered_map<std::string, void*> noEntries;
    const auto& fns = compiled ? *compiled : noEntries;
    std::vector<std::vector<void*>> uniqueFns(unique.size());
    for (size_t u = 0; u < unique.size(); ++u) {
        const auto& fusedEntrypoints = fused.UniqueEntrypoints[u];
        uniqueFns[u].resize(fusedEntrypoints.size(), nullptr);
        for (size_t i = 0; i < fusedEntrypoints.size(); ++i) {
            auto it = fns.find(fusedEntrypoints[i]);
            if (it == fns.end() || !it->second) {
                const std::string failure = "kernel '" + unique[u]->Name + "' entry '" +
                    unique[u]->Entrypoints[i] + "' compilation failed: ";
                if (!compiled) {
                    throw NQumir::TError(failure + compiled.error().what());
                }
                throw std::logic_error(failure);
            }
            uniqueFns[u][i] = it->second;
        }
    }

    for (const auto& [kernel, uniqueIndex] : bindings) {
        kernel->Slot->Types = types;
        kernel->Slot->Fns = uniqueFns[uniqueIndex];
        kernel->Slot->Runner = runner;
        kernel->Slot->JitLifetime = jitLifetime;
        kernel->Storage = storage;
    }
}

} // namespace NQdb
