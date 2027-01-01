#include <qdb/plan/passes/top_sort.h>

#include <qdb/plan/ops/limit.h>
#include <qdb/plan/ops/sort.h>

namespace NQdb {

TOperatorPtr ApplyTopSort(NQumir::NAst::TTypeFactory& types, const TOperatorPtr& root) {
    if (!root) {
        return root;
    }

    if (auto maybeLimit = TMaybeOp<TLimitOperator>(root)) {
        auto limit = maybeLimit.Cast();
        limit->MutableInput() = ApplyTopSort(types, limit->Input());
        auto maybeSort = TMaybeOp<TSortOperator>(limit->Input());
        if (!maybeSort) {
            return root;
        }
        auto sort = maybeSort.Cast();
        return NQumir::MakeIntrusive<TTopSortOperator>(
            types, sort->Input(), sort->Keys(), limit->Limit());
    }

    for (auto& input : root->MutableInputs()) {
        input = ApplyTopSort(types, input);
    }

    return root;
}

} // namespace NQdb
