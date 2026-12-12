#include <qdb/kernel/finalize_fused.h>

#include <qumir/parser/core/printer.h>
#include <qumir/parser/type.h>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace NQdb {

namespace {

using namespace NQumir::NAst;
using namespace NQumir::NAst::NLiterals;

std::string KernelPrefix(std::string_view prefix, size_t index) {
  return std::string(prefix) + std::to_string(index) + "_";
}

std::string PrintDecl(const TExprPtr &expr) {
  return NCore::PrintAst(expr, NCore::TPrintOptions{.Pretty = false});
}

void AppendKeyPart(std::string &key, std::string_view part) {
  key += std::to_string(part.size());
  key += ':';
  key += part;
}

std::string TypeKeyString(const TTypePtr &type) {
  return NQumir::NAst::TypeKey(type);
}

// The function name a call or a (fnptr f) refers to, or null.
TIdentExpr *FunctionReference(const TExprPtr &expr) {
  if (auto call = TMaybeNode<TCallExpr>(expr)) {
    return TMaybeNode<TIdentExpr>(call.Cast()->Callee()).Cast();
  }
  if (auto unary = TMaybeNode<TUnaryExpr>(expr)) {
    auto *fnptr = unary.Cast();
    return fnptr->Operator == "fnptr"_op ? TMaybeNode<TIdentExpr>(fnptr->Operand).Cast() : nullptr;
  }
  return nullptr;
}

void RewriteCalls(const TExprPtr &expr,
                  const std::unordered_map<std::string, std::string> &renames) {
  if (!expr) {
    return;
  }

  if (auto *callee = FunctionReference(expr)) {
    if (auto it = renames.find(callee->Name); it != renames.end()) {
      callee->Name = it->second;
    }
  }

  for (auto &child : expr->MutableChildren()) {
    RewriteCalls(child, renames);
  }
}

void CollectLocalCalls(const TExprPtr &expr,
                       const std::unordered_set<std::string> &localNames,
                       std::unordered_set<std::string> &calls) {
  if (!expr) {
    return;
  }

  if (auto *callee = FunctionReference(expr);
      callee && localNames.contains(callee->Name)) {
    calls.insert(callee->Name);
  }

  for (const auto &child : expr->Children()) {
    CollectLocalCalls(child, localNames, calls);
  }
}

std::string FunctionSignatureKey(const TFunDecl &fun) {
  std::string key;
  key += "generics(";
  for (const auto &generic : fun.GenericParams) {
    key += generic.Name;
    key += ':';
    key += generic.Kind == TGenericParam::EKind::Type ? "type" : "value";
    key += ':';
    key += TypeKeyString(generic.ValueType);
    key += ';';
  }
  key += ")params(";
  for (const auto &param : fun.Params) {
    key += TypeKeyString(param->Type);
    key += ';';
  }
  key += ")ret(";
  key += TypeKeyString(fun.RetType);
  key += ")attrs(";
  key += fun.MangledName;
  key += ';';
  key += fun.OperatorName.value_or("");
  key += ';';
  key += fun.LiteralSuffix.value_or("");
  key += ';';
  key += fun.RequireArgsMaterialization ? "materialize" : "";
  key += ')';
  return key;
}

// A library function is a clone of the one parse of its .oz file in the query, and no clone
// is edited differently before the fusion, so its file, name and signature key its text.
std::string FunctionKey(const NQumir::TIntrusivePtr<TFunDecl> &fun,
                        const std::string &signature) {
  if (!fun->Origin) {
    return PrintDecl(fun);
  }
  std::string key = "library:";
  AppendKeyPart(key, *fun->Origin);
  AppendKeyPart(key, fun->Name);
  AppendKeyPart(key, signature);
  return key;
}

// A kernel function with the keys that compare it with the functions of the other kernels.
struct TKeyedFunction {
  NQumir::TIntrusivePtr<TFunDecl> Fun;
  std::string Signature;
  std::string Key;
};

using TFunctionGroups = std::unordered_map<std::string, std::vector<TKeyedFunction>>;

std::string TypeDeclName(const TTypeDeclStmt &typeDecl) {
  if (auto named = TMaybeType<TNamedType>(typeDecl.Type)) {
    return named.Cast()->Name;
  }
  return {};
}

class TFusedProgramBuilder {
public:
  explicit TFusedProgramBuilder(std::string_view prefix) : Prefix_(prefix) {}

  std::vector<std::string> AddKernel(
      TGeneratedKernel &kernel, size_t index,
      std::unordered_map<std::string, std::string> *outRenames = nullptr) {
    auto block = TMaybeNode<TBlockExpr>(kernel.Ast);
    if (!block) {
      throw std::logic_error("kernel '" + kernel.Name +
                               "' AST is not a top-level block");
    }

    const std::string prefix = KernelPrefix(Prefix_, index);
    std::unordered_set<TExpr *> includeTypes;
    std::unordered_set<TExpr *> includeFunctions;

    IncludeTypeDecls(*block.Cast(), includeTypes);

    std::unordered_map<std::string, std::string> functionRenames;
    DecideFunctions(*block.Cast(), prefix, kernel.Entrypoints, functionRenames,
                    includeFunctions);
    if (!functionRenames.empty()) {
      RewriteFunctionDeclNames(*block.Cast(), functionRenames);
      RewriteCalls(kernel.Ast, functionRenames);
    }

    AppendIncludedDecls(*block.Cast(), includeTypes, includeFunctions);

    if (outRenames) {
      *outRenames = functionRenames;
    }

    std::vector<std::string> result;
    result.reserve(kernel.Entrypoints.size());
    for (const auto &entrypoint : kernel.Entrypoints) {
      if (auto it = functionRenames.find(entrypoint);
          it != functionRenames.end()) {
        result.push_back(it->second);
      } else {
        result.push_back(entrypoint);
      }
      EntrypointNames_.insert(entrypoint);
    }
    return result;
  }

  TExprPtr Build() {
    std::vector<TExprPtr> stmts;
    stmts.reserve(TypeDecls_.size() + FunctionDecls_.size());
    for (auto &stmt : TypeDecls_) {
      stmts.push_back(std::move(stmt));
    }
    for (auto &stmt : FunctionDecls_) {
      stmts.push_back(std::move(stmt));
    }
    return NQumir::MakeIntrusive<TBlockExpr>(NQumir::TLocation{}, std::move(stmts));
  }

  size_t TypeDeclCount() const { return TypeDecls_.size(); }

  size_t FunctionDeclCount() const { return FunctionDecls_.size(); }

private:
  std::string Prefix_;

  // Kernel generators name their types uniquely, so in one query a name is one
  // interned type, which is declared once.
  void IncludeTypeDecls(TBlockExpr &block,
                        std::unordered_set<TExpr *> &includeTypes) {
    for (const auto &stmt : block.Stmts) {
      auto typeDecl = TMaybeNode<TTypeDeclStmt>(stmt);
      if (!typeDecl) {
        continue;
      }

      const std::string name = TypeDeclName(*typeDecl.Cast());
      if (name.empty()) {
        throw std::logic_error(
            "top-level type declaration has no named type");
      }

      auto [known, inserted] = IncludedTypes_.emplace(name, typeDecl.Cast()->Type);
      if (inserted) {
        includeTypes.insert(stmt.Get());
      } else if (known->second != typeDecl.Cast()->Type) {
        throw std::logic_error("kernels declare two types named '" + name + "'");
      }
    }
  }

  void DecideFunctions(TBlockExpr &block, const std::string &prefix,
                       const std::vector<std::string> &entrypoints,
                       std::unordered_map<std::string, std::string> &renames,
                       std::unordered_set<TExpr *> &includeFunctions) {
    std::vector<std::string> names;
    TFunctionGroups groups;
    for (const auto &stmt : block.Stmts) {
      auto fun = TMaybeNode<TFunDecl>(stmt);
      if (!fun) {
        continue;
      }
      const std::string name = fun.Cast()->Name;
      if (!groups.contains(name)) {
        names.push_back(name);
      }
      NQumir::TIntrusivePtr<TFunDecl> decl(fun.Cast());
      auto signature = FunctionSignatureKey(*decl);
      auto key = FunctionKey(decl, signature);
      groups[name].push_back({std::move(decl), std::move(signature), std::move(key)});
    }

    auto renameNames = FunctionNamesToRename(names, groups, entrypoints);
    for (const auto &component : RenameComponents(names, groups, renameNames)) {
      const std::string key = RenamedComponentKey(component, groups);
      auto known = RenamedComponents_.find(key);
      if (known != RenamedComponents_.end()) {
        renames.insert(known->second.begin(), known->second.end());
        continue;
      }

      std::unordered_map<std::string, std::string> outputs;
      for (const auto &name : component) {
        auto outputName = prefix + name;
        renames.emplace(name, outputName);
        outputs.emplace(name, std::move(outputName));
        for (const auto &fun : groups.at(name)) {
          includeFunctions.insert(fun.Fun.Get());
        }
      }
      RenamedComponents_.emplace(key, std::move(outputs));
    }

    for (const auto &name : names) {
      auto &functions = groups[name];
      if (renameNames.contains(name)) {
        continue;
      }

      for (const auto &fun : functions) {
        auto &knownBySignature = Functions_[name];
        auto known = knownBySignature.find(fun.Signature);
        if (known == knownBySignature.end()) {
          knownBySignature.emplace(fun.Signature, fun.Key);
          includeFunctions.insert(fun.Fun.Get());
        } else if (known->second != fun.Key) {
          throw std::logic_error("function conflict was not renamed: " +
                                   name);
        }
      }
    }
  }

  std::unordered_set<std::string> FunctionNamesToRename(
      const std::vector<std::string> &names, const TFunctionGroups &groups,
      const std::vector<std::string> &entrypoints) const {
    std::unordered_set<std::string> localNames(names.begin(), names.end());
    std::unordered_map<std::string, std::unordered_set<std::string>>
        callsByName;
    for (const auto &name : names) {
      auto &calls = callsByName[name];
      for (const auto &fun : groups.at(name)) {
        CollectLocalCalls(fun.Fun, localNames, calls);
      }
    }

    std::unordered_set<std::string> renameNames;
    for (const auto &entrypoint : entrypoints) {
      if (EntrypointNames_.contains(entrypoint)) {
        renameNames.insert(entrypoint);
      }
    }
    for (const auto &name : names) {
      if (MustRenameFunctionGroup(name, groups.at(name))) {
        renameNames.insert(name);
      }
    }

    bool changed = true;
    while (changed) {
      changed = false;
      for (const auto &name : names) {
        if (renameNames.contains(name)) {
          continue;
        }
        const auto &calls = callsByName.at(name);
        if (std::ranges::any_of(calls, [&](const std::string &callee) {
              return renameNames.contains(callee);
            })) {
          renameNames.insert(name);
          changed = true;
        }
      }
    }

    return renameNames;
  }

  std::vector<std::vector<std::string>> RenameComponents(
      const std::vector<std::string> &names, const TFunctionGroups &groups,
      const std::unordered_set<std::string> &renameNames) const {
    std::unordered_set<std::string> localNames(names.begin(), names.end());
    std::unordered_map<std::string, std::unordered_set<std::string>> adjacent;
    for (const auto &name : renameNames) {
      adjacent[name];
      std::unordered_set<std::string> calls;
      for (const auto &fun : groups.at(name)) {
        CollectLocalCalls(fun.Fun, localNames, calls);
      }
      for (const auto &callee : calls) {
        if (!renameNames.contains(callee)) {
          continue;
        }
        adjacent[name].insert(callee);
        adjacent[callee].insert(name);
      }
    }

    std::vector<std::vector<std::string>> components;
    std::unordered_set<std::string> seen;
    for (const auto &root : names) {
      if (!renameNames.contains(root) || !seen.insert(root).second) {
        continue;
      }
      std::vector<std::string> component;
      std::vector<std::string> pending{root};
      while (!pending.empty()) {
        auto name = std::move(pending.back());
        pending.pop_back();
        component.push_back(name);
        for (const auto &next : adjacent.at(name)) {
          if (seen.insert(next).second) {
            pending.push_back(next);
          }
        }
      }
      std::ranges::sort(component);
      components.push_back(std::move(component));
    }
    return components;
  }

  std::string RenamedComponentKey(const std::vector<std::string> &component,
                                  const TFunctionGroups &groups) const {
    std::string key;
    for (const auto &name : component) {
      AppendKeyPart(key, name);
      std::vector<std::string> variants;
      variants.reserve(groups.at(name).size());
      for (const auto &fun : groups.at(name)) {
        std::string variant;
        AppendKeyPart(variant, fun.Signature);
        AppendKeyPart(variant, fun.Key);
        variants.push_back(std::move(variant));
      }
      std::ranges::sort(variants);
      for (const auto &variant : variants) {
        AppendKeyPart(key, variant);
      }
    }
    return key;
  }

  bool MustRenameFunctionGroup(
      const std::string &name,
      const std::vector<TKeyedFunction> &functions) const {
    std::unordered_map<std::string, std::string> local;
    for (const auto &fun : functions) {
      auto localKnown = local.find(fun.Signature);
      if (localKnown != local.end() && localKnown->second != fun.Key) {
        throw std::logic_error(
            "one kernel has conflicting overloads for function '" + name + "'");
      }
      local.emplace(fun.Signature, fun.Key);

      auto byName = Functions_.find(name);
      if (byName == Functions_.end()) {
        continue;
      }
      auto bySignature = byName->second.find(fun.Signature);
      if (bySignature != byName->second.end() && bySignature->second != fun.Key) {
        return true;
      }
    }
    return false;
  }

  void RewriteFunctionDeclNames(
      TBlockExpr &block,
      const std::unordered_map<std::string, std::string> &renames) {
    for (const auto &stmt : block.Stmts) {
      auto fun = TMaybeNode<TFunDecl>(stmt);
      if (!fun) {
        continue;
      }
      if (auto it = renames.find(fun.Cast()->Name); it != renames.end()) {
        fun.Cast()->Name = it->second;
      }
    }
  }

  void
  AppendIncludedDecls(TBlockExpr &block,
                      const std::unordered_set<TExpr *> &includeTypes,
                      const std::unordered_set<TExpr *> &includeFunctions) {
    for (const auto &stmt : block.Stmts) {
      if (TMaybeNode<TUseExpr>(stmt)) {
        continue;
      }
      if (TMaybeNode<TTypeDeclStmt>(stmt)) {
        if (includeTypes.contains(stmt.Get())) {
          TypeDecls_.push_back(stmt);
        }
      } else if (TMaybeNode<TFunDecl>(stmt)) {
        if (includeFunctions.contains(stmt.Get())) {
          FunctionDecls_.push_back(stmt);
        }
      } else {
        throw std::logic_error("unsupported top-level kernel AST node '" +
                                 stmt->Kind.ToString() + "'");
      }
    }
  }

  std::vector<TExprPtr> TypeDecls_;
  std::vector<TExprPtr> FunctionDecls_;
  std::unordered_map<std::string, TTypePtr> IncludedTypes_;
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>>
      Functions_;
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>>
      RenamedComponents_;
  std::unordered_set<std::string> EntrypointNames_;
};

} // namespace

std::string MakeKernelDedupKey(const TGeneratedKernel &kernel) {
  std::string key;
  for (const auto &stmt : TMaybeNode<TBlockExpr>(kernel.Ast).Cast()->Stmts) {
    if (auto fun = TMaybeNode<TFunDecl>(stmt)) {
      NQumir::TIntrusivePtr<TFunDecl> decl(fun.Cast());
      AppendKeyPart(key, FunctionKey(decl, FunctionSignatureKey(*decl)));
    } else {
      AppendKeyPart(key, PrintDecl(stmt));
    }
  }
  key += "\n# qdb-kernel-entrypoints\n";
  for (const auto &entrypoint : kernel.Entrypoints) {
    key += std::to_string(entrypoint.size());
    key += ':';
    key += entrypoint;
    key += '\n';
  }
  return key;
}

TKernelDedup DeduplicateKernels(
    std::span<TGeneratedKernel> kernels,
    const std::function<bool(const TGeneratedKernel &)> &skip) {
  TKernelDedup out;
  std::unordered_map<std::string, size_t> uniqueByKey;
  for (auto &kernel : kernels) {
    if (!kernel.Slot) {
      throw std::logic_error("FinalizeKernels: kernel '" + kernel.Name + "' has no slot");
    }
    if (skip(kernel)) {
      continue;
    }
    auto [it, inserted] =
        uniqueByKey.emplace(MakeKernelDedupKey(kernel), out.Unique.size());
    if (inserted) {
      out.Unique.push_back(&kernel);
    }
    out.Bindings.emplace_back(&kernel, it->second);
  }
  return out;
}

TFusedProgram
BuildFusedProgram(std::span<TGeneratedKernel *const> uniqueKernels, std::string_view prefix) {
  TFusedProgramBuilder builder(prefix);
  TFusedProgram out;
  std::unordered_set<std::string> seen;
  out.UniqueEntrypoints.reserve(uniqueKernels.size());
  out.UniqueRenames.reserve(uniqueKernels.size());
  for (size_t i = 0; i < uniqueKernels.size(); ++i) {
    std::unordered_map<std::string, std::string> renames;
    auto fused = builder.AddKernel(*uniqueKernels[i], i, &renames);
    for (const auto &entrypoint : fused) {
      if (seen.insert(entrypoint).second) {
        out.Entrypoints.push_back(entrypoint);
      }
    }
    out.UniqueEntrypoints.push_back(std::move(fused));
    out.UniqueRenames.push_back(std::move(renames));
  }
  out.Program = builder.Build();
  out.TypeDeclCount = builder.TypeDeclCount();
  out.FunctionDeclCount = builder.FunctionDeclCount();
  return out;
}

void DeclareAotFunctions(const NQumir::NAst::TExprPtr& program, const std::unordered_set<std::string>& aot) {
  using namespace NQumir::NAst;
  for (auto& stmt : TMaybeNode<TBlockExpr>(program).Cast()->Stmts) {
    auto fun = TMaybeNode<TFunDecl>(stmt);
    if (!fun || !aot.contains(fun.Cast()->Name)) {
      continue;
    }
    // A new node: the kernels' own ASTs share the definition.
    auto clone = ShallowCloneNode(stmt);
    auto decl = TMaybeNode<TFunDecl>(clone).Cast();
    decl->BodyExpr() = NQumir::MakeIntrusive<TBlockExpr>(decl->Location, std::vector<TExprPtr>{});
    decl->MangledName = decl->Name;
    stmt = std::move(clone);
  }
}

} // namespace NQdb
