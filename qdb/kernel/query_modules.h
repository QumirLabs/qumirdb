#pragma once

#include <qumir/error.h>
#include <qumir/frontend/source_module_loader.h>
#include <qumir/parser/ast.h>
#include <qumir/parser/type_factory.h>

#include <expected>
#include <map>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace NQdb::NKernel {

// The source modules every query may use, qumirdb.oz and row_group_interval.oz, and the kernel
// libraries, parsed once into a frozen base factory with QumirDB's named types. A process builds
// one base and passes it to its queries. The base is read without synchronization: TExpr
// reference counts are not atomic, so queries sharing a base must not compile in parallel threads.
class TModuleBase {
public:
    // Throws when a module does not load. Nothing in the base changes after it is built.
    TModuleBase();

    std::shared_ptr<const NQumir::NAst::TTypeFactory> Types() const;

    // The parsed module of `file`, a NUtils::ModuleFile path of one of the two modules.
    std::expected<const NQumir::NFrontend::TSourceModule*, NQumir::TError> Find(const std::string& file) const;

    // The parsed statements of kernel library `name` in qdb/kernel/`kind`.
    std::expected<const std::vector<NQumir::NAst::TExprPtr>*, NQumir::TError> KernelLibrary(
        const std::string& kind,
        const std::string& name) const;

    // The functions of the kernel/state libraries. The binary carries them compiled ahead of
    // time (qdb/CMakeLists.txt), so native kernels call them as extern functions.
    const std::unordered_set<std::string>& AotFunctions() const;

private:
    std::shared_ptr<NQumir::NAst::TTypeFactory> Types_ = std::make_shared<NQumir::NAst::TTypeFactory>();
    std::map<std::string, NQumir::NFrontend::TSourceModuleLoader> Loaders_;
    std::map<std::string, const NQumir::NFrontend::TSourceModule*> Modules_;
    std::map<std::pair<std::string, std::string>, std::expected<std::vector<NQumir::NAst::TExprPtr>, NQumir::TError>>
        KernelLibraries_;
    std::unordered_set<std::string> AotFunctions_;
};

// A query's type factory: a child of `base`, so the base's types are its types.
std::shared_ptr<NQumir::NAst::TTypeFactory> MakeQueryTypes(const TModuleBase& base);

// The source modules and kernel libraries of one query. Consumers compose clones of the base's
// parsed modules (cloneSourceModules), so a module's AST never changes. `types` is the query's
// factory, a child of `base`.
class TQueryModules {
public:
    TQueryModules(NQumir::NAst::TTypeFactory& types, std::shared_ptr<const TModuleBase> base);

    NQumir::NAst::TTypeFactory& Types() const;

    // Loads the module of `file`, a NUtils::ModuleFile path of a base module, into `loader`.
    std::expected<std::monostate, NQumir::TError> Load(
        NQumir::NFrontend::TSourceModuleLoader& loader,
        const std::string& file);

    // The statements of kernel library `name` in qdb/kernel/`kind`, without the functions in
    // `exclude`: a clone of the base's parse for every kernel to rewrite.
    // Rule: a clone that keeps its `Origin` is never edited before the kernel dedup and fusion,
    // because they key its text by file, name and signature.
    std::expected<std::vector<NQumir::NAst::TExprPtr>, NQumir::TError> KernelLibrary(
        const std::string& kind,
        const std::string& name,
        const std::unordered_set<std::string>& exclude = {}) const;

    const std::unordered_set<std::string>& AotFunctions() const;

private:
    NQumir::NAst::TTypeFactory& Types_;
    std::shared_ptr<const TModuleBase> Base_;
};

} // namespace NQdb::NKernel
