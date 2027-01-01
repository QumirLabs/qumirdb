#include <qdb/plan/passes/push_limit.h>

#include <qdb/plan/ops/limit.h>
#include <qdb/plan/ops/project.h>

#include <limits>

namespace NQdb {

TOperatorPtr PushDownLimits(NQumir::NAst::TTypeFactory& types, const TOperatorPtr& root) {
    if (!root) {
        return root;
    }

    if (auto limit = TMaybeOp<TLimitOperator>(root)) {
        auto input = PushDownLimits(types, limit.Cast()->Input());
        if (auto project = TMaybeOp<TProjectOperator>(input)) {
            auto pushed = NQumir::MakeIntrusive<TLimitOperator>(
                types, project.Cast()->Input(),
                limit.Cast()->Limit());
            project.Cast()->MutableInput() = PushDownLimits(types, pushed);
            return project.Cast();
        }
        if (auto skip = TMaybeOp<TSkipOperator>(input)) {
            const int64_t rows = limit.Cast()->Limit();
            const int64_t skipped = skip.Cast()->Rows();
            // LIMIT 0 stays above: it reads nothing, and below it would read the skipped rows.
            if (rows > 0 && rows <= std::numeric_limits<int64_t>::max() - skipped) {
                auto pushed = NQumir::MakeIntrusive<TLimitOperator>(
                    types, skip.Cast()->Input(), rows + skipped);
                skip.Cast()->MutableInput() = PushDownLimits(types, pushed);
                return skip.Cast();
            }
        }
        limit.Cast()->MutableInput() = input;
        return root;
    }

    if (auto skip = TMaybeOp<TSkipOperator>(root)) {
        auto input = PushDownLimits(types, skip.Cast()->Input());
        if (auto project = TMaybeOp<TProjectOperator>(input)) {
            auto pushed = NQumir::MakeIntrusive<TSkipOperator>(
                types, project.Cast()->Input(),
                skip.Cast()->Rows());
            project.Cast()->MutableInput() = PushDownLimits(types, pushed);
            return project.Cast();
        }
        skip.Cast()->MutableInput() = input;
        return root;
    }

    for (auto& input : root->MutableInputs()) {
        input = PushDownLimits(types, input);
    }

    return root;
}

} // namespace NQdb
