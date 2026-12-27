#include <qdb/kernel/vm_function.h>

#include <qdb/catalog/external_module.h>
#include <qdb/kernel/annotate_type.h>
#include <qdb/kernel/query_modules.h>
#include <qdb/utils/module_path.h>

#include <qumir/frontend/compose.h>
#include <qumir/frontend/source_module_loader.h>
#include <qumir/ir/builder.h>
#include <qumir/ir/eval.h>
#include <qumir/ir/lowering/lower_ast.h>
#include <qumir/ir/vmcompiler.h>
#include <qumir/modules/builtins/builtins.h>
#include <qumir/modules/system/system.h>
#include <qumir/runtime/string.h>
#include <qumir/semantics/name_resolution/name_resolver.h>
#include <qumir/semantics/transform/transform.h>

#include <bit>
#include <exception>
#include <optional>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace NQdb {

using namespace NQumir::NAst;

struct TVmFrontendContext::TImpl {
    explicit TImpl(TTypeFactory& types)
        : Types(types)
    {}

    const std::vector<TPragma> Pragmas{
        TPragma{"language", {"overloads"}, {}},
    };
    TTypeFactory& Types;
    std::shared_ptr<NQumir::NRegistry::SystemModule> System =
        std::make_shared<NQumir::NRegistry::SystemModule>(Types);
    // qumirdb.oz kernels call builtin::memcmp/cttz.
    std::shared_ptr<NQumir::NRegistry::BuiltinsModule> Builtins =
        std::make_shared<NQumir::NRegistry::BuiltinsModule>(Types);
    NQumir::NFrontend::TSourceModuleLoader Loader{Types};
    std::optional<std::string> LoadError;
    uint64_t Counter = 0;
};

TVmFrontendContext::TVmFrontendContext(TTypeFactory& types)
    : Impl_(std::make_unique<TImpl>(types))
{
}

TVmFrontendContext::TVmFrontendContext(
    NKernel::TQueryModules& modules,
    const std::vector<std::string>& moduleFiles)
    : Impl_(std::make_unique<TImpl>(modules.Types()))
{
    for (const auto& path : moduleFiles) {
        if (auto loaded = modules.Load(Impl_->Loader, path); !loaded) {
            Impl_->LoadError = loaded.error().ToString();
            break;
        }
    }
}

TVmFrontendContext::~TVmFrontendContext() = default;

TTypeFactory& TVmFrontendContext::Types() {
    return Impl_->Types;
}

std::optional<std::string> TVmFrontendContext::RegisterExternalDeclarations(
    const TExternalCatalogSnapshot& catalog)
{
    auto registered = catalog.RegisterDeclarations(Impl_->Loader);
    if (!registered) {
        return registered.error().ToString();
    }
    return std::nullopt;
}

std::string TVmFrontendContext::UniqueName(std::string_view prefix) {
    return std::string(prefix) + std::to_string(Impl_->Counter++) + "__";
}

std::vector<const NQumir::NFrontend::TSourceModule*> TVmFrontendContext::SourceModules() {
    if (Impl_->LoadError) {
        return {};
    }
    return Impl_->Loader.TopologicalOrder();
}

namespace {

std::expected<TExprPtr, std::string> TransformWithResolver(
    NQumir::NFrontend::TSourceModuleLoader& loader,
    const std::vector<TPragma>& pragmas,
    NQumir::NSemantics::TNameResolver& resolver,
    TExprPtr module,
    const std::vector<std::string>& roots,
    NQumir::NIR::TTypeTable* layout,
    bool runDefiniteAssignment = true)
{
    auto composed = NQumir::NFrontend::LoadAndCompose(
        loader, module, pragmas, /*cloneSourceModules*/ true);
    if (!composed) {
        return std::unexpected(composed.error().ToString());
    }
    // Module functions that neither the program nor `roots` reach skip the semantics.
    NQumir::NFrontend::DropUnreachableModuleFunctions(composed->Ast, roots);
    resolver.ApplyPragmas(composed->Pragmas);
    resolver.GetOrCreateRootScope()->RootLevel = false;
    if (auto error = resolver.Resolve(composed->Ast)) {
        return std::unexpected(error->ToString());
    }
    if (auto transformed = NQumir::NTransform::Pipeline(
            composed->Ast, resolver,
            {.RunDefiniteAssignment = runDefiniteAssignment, .Layout = layout});
        !transformed)
    {
        return std::unexpected(transformed.error().ToString());
    }
    return std::move(composed->Ast);
}

} // namespace

std::expected<TExprPtr, std::string> TVmFrontendContext::Transform(
    TExprPtr module)
{
    if (Impl_->LoadError) {
        return std::unexpected(*Impl_->LoadError);
    }
    NQumir::NSemantics::TNameResolver resolver(Impl_->Types);
    resolver.ApplyPragmas(Impl_->Pragmas);
    resolver.RegisterModule(Impl_->System.get());
    resolver.RegisterModule(Impl_->Builtins.get());
    (void)resolver.ImportModule(Impl_->Builtins->Name());
    // Only typed, never lowered: the host's layout folds builtin::sizeof.
    NQumir::NIR::TTypeTable layout;
    return TransformWithResolver(
        Impl_->Loader, Impl_->Pragmas, resolver, std::move(module), {}, &layout);
}

std::expected<void, std::string> TVmFrontendContext::Lower(
    TExprPtr module,
    NQumir::NIR::TModule& output,
    const std::vector<std::string>* entries)
{
    if (Impl_->LoadError) {
        return std::unexpected(*Impl_->LoadError);
    }
    // Lowered modules are independent. A fresh resolver avoids retaining
    // transformed return-normalization state between compilations, while the
    // shared loader still prevents reparsing source modules.
    NQumir::NSemantics::TNameResolver resolver(Impl_->Types);
    resolver.ApplyPragmas(Impl_->Pragmas);
    resolver.RegisterModule(Impl_->System.get());
    resolver.RegisterModule(Impl_->Builtins.get());
    (void)resolver.ImportModule(Impl_->Builtins->Name());
    auto transformed = TransformWithResolver(
        Impl_->Loader, Impl_->Pragmas, resolver, std::move(module),
        entries ? *entries : std::vector<std::string>{}, &output.Types,
        /*runDefiniteAssignment=*/false);
    if (!transformed) {
        return std::unexpected(transformed.error());
    }
    NQumir::NIR::TBuilder builder(output);
    NQumir::NIR::TAstLowerer lowerer(output, builder, resolver);
    std::optional<std::unordered_set<std::string>> entrySet;
    if (entries) {
        entrySet.emplace(entries->begin(), entries->end());
    }
    if (auto lowered = lowerer.LowerTop(*transformed, entrySet ? &*entrySet : nullptr); !lowered) {
        return std::unexpected(lowered.error().ToString());
    }
    return {};
}

struct TVmFunction::TImpl {
    NQumir::NIR::TModule Module;
    NQumir::NIR::TVMCompiler Compiler{Module};
    NQumir::NIR::TFunction* Entry = nullptr;
    std::ostringstream Out;
    std::istringstream In;
    std::unique_ptr<NQumir::NIR::TInterpreter> Interpreter;
};

TVmFunction::TVmFunction(std::unique_ptr<TImpl> impl)
    : Impl_(std::move(impl))
{}

TVmFunction::~TVmFunction() {
    if (Impl_ && Impl_->Interpreter) {
        (void)Impl_->Interpreter->Finalize();
    }
}

std::expected<std::unique_ptr<TVmFunction>, std::string> TVmFunction::Compile(
    TVmFrontendContext& context,
    TVmFunctionSpec spec)
{
    try {
        const std::string functionName =
            context.UniqueName(spec.NamePrefix);
        NQumir::TLocation loc{};
        auto fn = NQumir::MakeIntrusive<TFunDecl>(
            loc,
            functionName,
            std::vector<TGenericParam>{},
            std::move(spec.Params),
            std::move(spec.Body),
            std::move(spec.ReturnType));
        std::vector<TExprPtr> declarations;
        declarations.reserve(spec.Imports.size() + 1);
        for (auto& name : spec.Imports) {
            declarations.push_back(
                NQumir::MakeIntrusive<TUseExpr>(loc, std::move(name)));
        }
        declarations.push_back(std::move(fn));
        TExprPtr chunk = NQumir::MakeIntrusive<TBlockExpr>(
            loc, std::move(declarations));

        NKernel::EraseTemporalTypes(context.Types(), chunk);
        auto impl = std::make_unique<TImpl>();
        if (auto lowered = context.Lower(std::move(chunk), impl->Module, nullptr);
            !lowered)
        {
            return std::unexpected(lowered.error());
        }
        for (auto& function : impl->Module.Functions) {
            if (function.Name == functionName) {
                impl->Entry = &function;
                break;
            }
        }
        if (!impl->Entry) {
            return std::unexpected(
                "compiled module has no function " + functionName);
        }
        if (auto prepared = impl->Compiler.Prepare({impl->Entry}); !prepared) {
            return std::unexpected(prepared.error().ToString());
        }
        impl->Interpreter = std::make_unique<NQumir::NIR::TInterpreter>(
            impl->Module,
            impl->Compiler,
            impl->Out,
            impl->In);
        if (auto initialized = impl->Interpreter->Initialize(); !initialized) {
            return std::unexpected(initialized.error().ToString());
        }
        return std::unique_ptr<TVmFunction>(
            new TVmFunction(std::move(impl)));
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    } catch (...) {
        return std::unexpected("unknown VM compilation error");
    }
}

std::expected<std::string, std::string> TVmFunction::Eval(
    std::vector<int64_t> args) noexcept
{
    auto raw = EvalRaw(std::move(args));
    if (!raw) {
        return std::unexpected(std::move(raw.error()));
    }
    // Formats the result the way TInterpreter::Eval does.
    try {
        const auto& entry = *Impl_->Entry;
        std::ostringstream out;
        if (entry.ReturnTypeIsString) {
            auto* text = reinterpret_cast<char*>(*raw);
            out << text;
            NQumir::NRuntime::str_release(text);
        } else if (entry.ReturnTypeId >= 0) {
            Impl_->Module.Types.Format(out, std::bit_cast<uint64_t>(*raw), entry.ReturnTypeId);
        } else {
            out << *raw;
        }
        return out.str();
    } catch (...) {
        return std::unexpected("the result cannot be formatted");
    }
}

std::expected<int64_t, std::string> TVmFunction::EvalRaw(
    std::vector<int64_t> args) noexcept
{
    if (!Impl_ || !Impl_->Entry || !Impl_->Interpreter) {
        return std::unexpected("the function is not compiled");
    }
    try {
        auto result = Impl_->Interpreter->Invoke(*Impl_->Entry, std::move(args));
        if (!result) {
            // Invoke reports a throwing runtime call as "function `NAME' failed: MESSAGE";
            // the caller gets MESSAGE, as the JIT reports it.
            std::string message = result.error().what();
            const std::string context = "function `" + Impl_->Entry->Name + "' failed: ";
            if (message.starts_with(context)) {
                message.erase(0, context.size());
            }
            return std::unexpected(std::move(message));
        }
        return *result;
    } catch (...) {
        return std::unexpected("the interpreter failed");
    }
}

} // namespace NQdb
