#pragma once

#include <qdb/io/io_fwd.h>

#include <qumir/error.h>
#include <qumir/parser/ast.h>
#include <qumir/parser/type.h>

#include <array>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_set>
#include <span>
#include <vector>
#include <cstdint>

#include "stats.h"

namespace NQdb {

struct IOperator;
using TOperatorPtr = NQumir::TIntrusivePtr<IOperator>;

// A column read by an operator's own keys or expressions. Ident is the
// expression node that names the column; a key is a plain name and has none.
struct TColumnReference {
    std::string Name;
    NQumir::TIntrusivePtr<NQumir::NAst::TIdentExpr> Ident;
};

struct TRuntimeFilterUseSpec {
    uint32_t Id = 0;
    std::vector<std::string> ProbeKeys;
    // Share of the key values that pass, by the estimate of the publishing join.
    std::optional<double> PassFraction;
};

// The stream column that the event time of HOP's windows comes from, which its scan tracks.
struct TEventTime {
    const ITable* Table = nullptr;
    std::string Column;
};

// How the rows of an operator come from streams and HOP windows (wiki HOP-windows).
struct TStreamProperty {
    enum class EWindows {
        // No windows.
        Rows,
        // The rows of HOP's windows, through filters, projections, joins with a table and, over
        // tables, ORDER BY and LIMIT.
        Windowed,
        // The groups of an aggregate over windowed rows, through the same operators.
        Aggregated,
    };

    // The rows come from a stream, which never ends.
    bool Unbounded = false;
    EWindows Windows = EWindows::Rows;
    // Of the windows of a stream: their event time, or why HOP's time column has none.
    std::expected<TEventTime, NQumir::TError> EventTime = std::unexpected(NQumir::TError("no windows of a stream"));

    // The rows of tables alone: no stream or HOP below.
    bool Plain() const {
        return !Unbounded && Windows == EWindows::Rows;
    }
};

struct IOperator : NQumir::NAst::TExpr {
    // Type of Source: TFunctionType : () -> TStructType
    // Type: TFunctionType : (TStructType) -> TStructType
    static constexpr NQumir::NAst::TExprNodeId NodeId{"Rel"};
    TStatsPtr Stats_;
    IOperator()
        : NQumir::NAst::TExpr(NodeId)
    {}
    // The relation yields at most one row: SQL gives a scalar subquery a value
    // only then. Row estimates take it as a bound.
    bool AtMostOneRow = false;
    // Query-local, approximate consumer bindings placed after optimization.
    // They do not change SQL semantics or row-count estimates.
    std::vector<TRuntimeFilterUseSpec> RuntimeFilterUses;
    // Set by the first Windowing call (passes/hop_windows.h). Rewrites keep the meaning of a node,
    // and with it the property.
    std::optional<TStreamProperty> Stream;

    virtual std::string_view RelName() const = 0;

    // Columns referenced in this node's own keys and expressions, in the order
    // they appear. Excludes what input operators produce - only own references.
    virtual std::vector<TColumnReference> ColumnReferences() const = 0;

    // The names of ColumnReferences().
    std::unordered_set<std::string> ComputeReferencedColumns() const {
        std::unordered_set<std::string> names;
        for (const auto& reference : ColumnReferences()) {
            names.insert(reference.Name);
        }
        return names;
    }

    // Columns the child at `childIdx` must produce, given what this node's
    // consumer needs (`needed`). Default = pass-through (needed + own refs),
    // correct for schema-preserving single-input operators (filter, source).
    // Schema-defining operators (project, aggregate) override to return only
    // their own refs; multi-input operators (join) override to split per side.
    virtual std::unordered_set<std::string> RequiredColumnsForChild(
        size_t /*childIdx*/, const std::unordered_set<std::string>& needed) const {
        std::unordered_set<std::string> required = needed;
        auto own = ComputeReferencedColumns();
        required.insert(own.begin(), own.end());
        return required;
    }

    // Output schema: TFunctionType::ReturnType.
    NQumir::NAst::TConcreteTypePtr<NQumir::NAst::TStructType> OutputColumns() const {
        auto* functionType = static_cast<const NQumir::NAst::TFunctionType*>(Type);
        return NQumir::NAst::TMaybeType<NQumir::NAst::TStructType>(functionType->ReturnType).Cast();
    }

    // Required input schema: TFunctionType::ParamTypes[0].
    // Null for source (no upstream operator) and before typing pass.
    NQumir::NAst::TConcreteTypePtr<NQumir::NAst::TStructType> RequiredColumns() const {
        auto* fun = static_cast<const NQumir::NAst::TFunctionType*>(Type);
        return fun->ParamTypes.empty() ? nullptr : NQumir::NAst::TMaybeType<NQumir::NAst::TStructType>(fun->ParamTypes[0]).Cast();
    }

    // Relational inputs in RequiredColumnsForChild order. The mutable view can
    // replace inputs but cannot change their count. Inputs are not Children():
    // plans are walked through Inputs() only.
    virtual std::span<const TOperatorPtr> Inputs() const = 0;
    virtual std::span<TOperatorPtr> MutableInputs() = 0;

    // A new node with the same fields, which shares the inputs and the expressions of this one.
    virtual TOperatorPtr Copy() const = 0;

    // The places of this node's own expressions, null where one is absent, like the argument
    // of count(*).
    virtual std::vector<NQumir::NAst::TExprPtr*> MutableExprs() {
        return {};
    }
};

// What every operator would write alike: its name, its copy and its inputs. TInputs is an array
// of them, or a vector where their number varies.
template<typename TDerived, typename TInputs = std::array<TOperatorPtr, 1>>
class TOperatorBase : public IOperator {
public:
    std::string_view RelName() const override {
        return TDerived::OpId;
    }

    std::span<const TOperatorPtr> Inputs() const override {
        return Inputs_;
    }

    std::span<TOperatorPtr> MutableInputs() override {
        return Inputs_;
    }

    TOperatorPtr Copy() const override {
        return NQumir::MakeIntrusive<TDerived>(static_cast<const TDerived&>(*this));
    }

    TOperatorPtr Input() const requires (std::tuple_size_v<TInputs> == 1) {
        return Inputs_[0];
    }

    TOperatorPtr& MutableInput() requires (std::tuple_size_v<TInputs> == 1) {
        return Inputs_[0];
    }

protected:
    explicit TOperatorBase(TInputs inputs = {})
        : Inputs_(std::move(inputs))
    {}

    TInputs Inputs_;
};

inline NQumir::NAst::TTypePtr FieldType(
    const NQumir::NAst::TStructType* structType, const std::string& name) {
    if (!structType) {
        return nullptr;
    }
    for (const auto& [fieldName, type] : structType->Fields) {
        if (fieldName == name) {
            return type;
        }
    }
    return nullptr;
}

// Plan columns may be qualified (`t.x`); an unqualified reference reaches a
// column by this part.
inline std::string BareColumnName(const std::string& name) {
    const auto dot = name.rfind('.');
    return dot == std::string::npos
        ? name
        : name.substr(dot + 1);
}

inline std::unordered_set<std::string> OutputColumnSet(const TOperatorPtr& op) {
    std::unordered_set<std::string> names;
    if (auto schema = op->OutputColumns()) {
        for (const auto& [name, _] : schema->Fields) {
            names.insert(name);
        }
    }
    return names;
}

// True when `available` has every one of `columns`.
inline bool Covers(
    const std::unordered_set<std::string>& columns,
    const std::unordered_set<std::string>& available)
{
    for (const auto& column : columns) {
        if (!available.contains(column)) {
            return false;
        }
    }
    return true;
}

// True when all of `columns` have one qualifier (alias): a predicate over them
// constrains a single relation.
inline bool SingleRelation(const std::unordered_set<std::string>& columns) {
    std::unordered_set<std::string> relations;
    for (const auto& column : columns) {
        relations.insert(column.substr(0, column.find('.')));
    }
    return relations.size() == 1;
}

// Analogous to TMaybeNode<T> in qumir.
// Checks Kind == "Rel" AND RelName() == T::OpId.
template<typename T>
struct TMaybeOp {
    explicit TMaybeOp(TOperatorPtr node)
        : Op(node
            && IOperator::NodeId == node->Kind
            && std::string_view(T::OpId) == node->RelName()
            ? NQumir::StaticPointerCast<T>(std::move(node))
            : nullptr)
    {}

    NQumir::TIntrusivePtr<T> Cast() const {
        return NQumir::StaticPointerCast<T>(Op);
    }

    TOperatorPtr Op;
    operator bool() const { return Op != nullptr; }
};

} // namespace NQdb
