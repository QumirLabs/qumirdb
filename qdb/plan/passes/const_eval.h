#pragma once

#include <qdb/kernel/annotate_type.h>

#include <qumir/parser/ast.h>

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace NQdb {

class TVmFrontendContext;

// Constant evaluation for the planning of one query. A closed expression is
// evaluated in the Qumir VM, as the kernels compute it. The evaluator owns the VM
// frontends it compiles in, each created on its first use, so the frontends
// and their compiler state are never shared between queries.
class TConstEvaluator {
public:
    // Evaluates in the query's `types` with the query's `annotation`, which types the
    // expressions and holds the modules.
    TConstEvaluator(
        NQumir::NAst::TTypeFactory& types,
        const NKernel::TAnnotationContext& annotation);
    ~TConstEvaluator();

    TConstEvaluator(const TConstEvaluator&) = delete;
    TConstEvaluator& operator=(const TConstEvaluator&) = delete;

    // The literal a closed expression evaluates to, or null when it is not a constant;
    // each expression is evaluated once per query.
    NQumir::TIntrusivePtr<NQumir::NAst::TNumberExpr> Evaluate(const NQumir::NAst::TExprPtr& expr);

    NQumir::NAst::TTypeFactory& Types() const {
        return Types_;
    }

private:
    NQumir::NAst::TExprPtr Eval(
        const NQumir::NAst::TExprPtr& expr,
        const NQumir::NAst::TTypePtr& type);

    // Without source modules, for an expression over Qumir's own types.
    NQumir::NAst::TTypeFactory& Types_;
    NKernel::TAnnotationContext Annotation_;
    std::unique_ptr<TVmFrontendContext> Builtin_;
    // With the qumirdb module, for an expression with a qdb type, function or
    // operator. Once the module is loaded, every compilation in a frontend
    // composes all of it, which costs far more than a small expression, so the
    // expressions that do not need it compile in the other one.
    std::unique_ptr<TVmFrontendContext> Qumirdb_;
    std::unordered_map<std::string, NQumir::TIntrusivePtr<NQumir::NAst::TNumberExpr>> Numbers_;
};

} // namespace NQdb
