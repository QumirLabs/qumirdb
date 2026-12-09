#include <qdb/plan/passes/window_top_k.h>

#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/window.h>
#include <qdb/plan/passes/flatten_conjuncts.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>

namespace NQdb {

using namespace NQumir::NAst;
using namespace NQumir::NAst::NLiterals;

namespace {

// The greatest rank that `conjunct` lets pass, or nullopt: the conjunct bounds
// `rank` from above by a constant number, as `rank <= K`, `rank < K`,
// `K >= rank`, `K > rank` or `rank = K`.
std::optional<int64_t> RankBound(
    const TExprPtr& conjunct,
    const std::string& rank,
    TConstFolder& folder)
{
    auto maybeBinary = TMaybeNode<TBinaryExpr>(conjunct);
    if (!maybeBinary) {
        return std::nullopt;
    }
    auto binary = maybeBinary.Cast();
    auto isRank = [&](const TExprPtr& expr) {
        auto maybeIdent = TMaybeNode<TIdentExpr>(expr);
        return maybeIdent && maybeIdent.Cast()->Name == rank;
    };
    const auto op = binary->Operator;
    TExprPtr bound;
    bool strict = false;
    if ((op == "<="_op || op == "<"_op) && isRank(binary->Left())) {
        bound = binary->Right();
        strict = op == "<"_op;
    } else if ((op == ">="_op || op == ">"_op) && isRank(binary->Right())) {
        bound = binary->Left();
        strict = op == ">"_op;
    } else if (op == "=="_op && (isRank(binary->Left()) || isRank(binary->Right()))) {
        bound = isRank(binary->Left()) ? binary->Right() : binary->Left();
    }
    auto number = bound ? folder.FoldNumber(bound) : nullptr;
    if (!number) {
        return std::nullopt;
    }
    if (number->IsFloat()) {
        const double value = strict ? std::ceil(number->FloatValue) - 1 : std::floor(number->FloatValue);
        // How a NaN bound compares is an open question (#449), so no rewrite.
        if (std::isnan(value)) {
            return std::nullopt;
        }
        return static_cast<int64_t>(std::clamp(value, 0.0, 0x1p62));
    }
    if (!TMaybeType<TIntegerType>(number->Type)) {
        return std::nullopt;
    }
    const int64_t value = number->IntValue;
    if (value <= 0) {
        return 0;
    }
    return strict ? value - 1 : value;
}

// A plan optimized before (a sexpr query pasted from EXPLAIN) already has one.
bool HasPartialTopK(const TWindowOperator& window) {
    auto maybePartial = TMaybeOp<TWindowOperator>(window.Input());
    return maybePartial && maybePartial.Cast()->Partial();
}

void Rewrite(
    TTypeFactory& types,
    TFilterOperator& filter,
    TWindowOperator& window,
    TConstFolder& folder)
{
    // Any other function (sum, max, ...) reads rows the partial window drops.
    const auto& functions = window.Functions();
    if (window.Partial() || HasPartialTopK(window)
        || !std::ranges::all_of(functions, [](const TWindowFunc& func) {
            return IsRankingWindowFunction(func.Func);
        }))
    {
        return;
    }
    std::vector<TExprPtr> conjuncts;
    FlattenConjuncts(filter.Predicate(), conjuncts);
    // The tightest bound of a rank or row_number; window_keep_top has no
    // dense_rank, whose bound keeps rows that rank cuts.
    std::optional<TWindowTopK> top;
    for (const auto& conjunct : conjuncts) {
        for (const auto& func : functions) {
            // Without ORDER BY every row is a peer: rank is 1 for all of them.
            if ((func.Func != "rank" && func.Func != "row_number")
                || (window.OrderKeys().empty() && func.Func == "rank"))
            {
                continue;
            }
            const auto bound = RankBound(conjunct, func.Name, folder);
            if (bound && (!top || *bound < top->K)) {
                top = TWindowTopK{.Func = func.Func, .K = *bound};
            }
        }
    }
    if (!top) {
        return;
    }
    // Ranking functions ignore the frame.
    auto partial = NQumir::MakeIntrusive<TWindowOperator>(
        types, window.Input(), window.PartitionKeys(), window.OrderKeys(), std::nullopt,
        std::vector<TWindowFunc>{});
    partial->MutableTopK() = std::move(top);
    window.MutableInput() = std::move(partial);
}

} // namespace

void ApplyWindowTopK(
    TTypeFactory& types,
    const TOperatorPtr& root,
    TConstFolder& folder)
{
    if (!root) {
        return;
    }
    for (const auto& input : root->Inputs()) {
        ApplyWindowTopK(types, input, folder);
    }
    auto maybeFilter = TMaybeOp<TFilterOperator>(root);
    if (!maybeFilter) {
        return;
    }
    auto filter = maybeFilter.Cast();
    auto maybeWindow = TMaybeOp<TWindowOperator>(filter->Input());
    if (!maybeWindow) {
        return;
    }
    auto window = maybeWindow.Cast();
    Rewrite(types, *filter, *window, folder);
}

} // namespace NQdb
