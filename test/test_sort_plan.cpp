#include <gtest/gtest.h>
#include "mock_source.h"

#include <qdb/io/schema.h>
#include "plan_runner.h"
#include "test_types.h"
#include "sql_plan.h"
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/plan/build.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/late_materialize.h>
#include <qdb/plan/ops/limit.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/sort.h>
#include <qdb/plan/ops/union.h>
#include <qdb/plan/ops/window.h>
#include <qdb/plan/passes/column_pruning.h>
#include <qdb/plan/passes/qualify_columns.h>
#include <qdb/plan/passes/top_sort.h>
#include <qdb/plan/passes/push_limit.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/lang/sql/parser.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/ast.h>
#include <qumir/parser/core/printer.h>
#include <qumir/parser/type.h>

#include <algorithm>
#include <expected>
#include <memory>
#include <numeric>
#include <sstream>
#include <string_view>
#include <tuple>
#include <vector>

using namespace NQdb;

namespace {

NQumir::NAst::TExprPtr Ident(std::string name) {
    return NQumir::MakeIntrusive<NQumir::NAst::TIdentExpr>(
        NQumir::TLocation{}, std::move(name));
}

std::vector<std::string> FieldNames(const NQumir::NAst::TTypePtr& type) {
    auto* st = static_cast<const NQumir::NAst::TStructType*>(type);
    std::vector<std::string> names;
    if (!st) {
        return names;
    }
    for (const auto& [name, _] : st->Fields) {
        names.push_back(name);
    }
    return names;
}

} // namespace

TEST(SortPlan, BuildPlanWrapsOrderByAfterProjection) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"a", i64}, {"b", i64}});
    auto plan = TryBuildSqlPlan("SELECT a AS k FROM t ORDER BY k DESC NULLS LAST", source);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    auto sort = TMaybeOp<TSortOperator>(*plan);
    ASSERT_TRUE(sort);
    ASSERT_EQ(sort.Cast()->Keys().size(), 1u);
    EXPECT_EQ(sort.Cast()->Keys()[0].Column, "k");
    EXPECT_EQ(sort.Cast()->Keys()[0].Direction, ESortDirection::Desc);
    EXPECT_EQ(sort.Cast()->Keys()[0].Nulls, ESortNulls::Last);

    auto project = TMaybeOp<TProjectOperator>(sort.Cast()->Input());
    ASSERT_TRUE(project);
    ASSERT_EQ(project.Cast()->Projections().size(), 1u);
    EXPECT_EQ(project.Cast()->Projections()[0].Name, "k");
}

TEST(SortPlan, BuildPlanKeepsLimitAboveSort) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"a", i64}, {"b", i64}});
    auto plan = TryBuildSqlPlan("SELECT a FROM t ORDER BY a LIMIT 3", source);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    auto limit = TMaybeOp<TLimitOperator>(*plan);
    ASSERT_TRUE(limit);
    EXPECT_EQ(limit.Cast()->Limit(), 3);
    auto sort = TMaybeOp<TSortOperator>(limit.Cast()->Input());
    ASSERT_TRUE(sort);
    ASSERT_EQ(sort.Cast()->Keys().size(), 1u);
    EXPECT_EQ(sort.Cast()->Keys()[0].Column, "a");
}

TEST(SortPlan, TopSortPassRewritesLimitOverSort) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"a", i64}, {"b", i64}});
    auto plan = TryBuildSqlPlan("SELECT a FROM t ORDER BY a DESC LIMIT 3", source);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    auto optimized = ApplyTopSort(TestTypes(), *plan);

    auto topSort = TMaybeOp<TTopSortOperator>(optimized);
    ASSERT_TRUE(topSort);
    EXPECT_EQ(topSort.Cast()->Limit(), 3);
    ASSERT_EQ(topSort.Cast()->Keys().size(), 1u);
    EXPECT_EQ(topSort.Cast()->Keys()[0].Column, "a");
    EXPECT_EQ(topSort.Cast()->Keys()[0].Direction, ESortDirection::Desc);
    auto project = TMaybeOp<TProjectOperator>(topSort.Cast()->Input());
    ASSERT_TRUE(project);
}

TEST(SortPlan, LimitPushdownEnablesTopSortThroughStripProjection) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"a", i64}, {"b", i64}});
    auto plan = TryBuildSqlPlan("SELECT a FROM t ORDER BY b LIMIT 3", source);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    ASSERT_TRUE(TMaybeOp<TLimitOperator>(*plan));

    auto pushed = PushDownLimits(TestTypes(), *plan);
    auto optimized = ApplyTopSort(TestTypes(), pushed);

    auto project = TMaybeOp<TProjectOperator>(optimized);
    ASSERT_TRUE(project);
    auto topSort = TMaybeOp<TTopSortOperator>(project.Cast()->Input());
    ASSERT_TRUE(topSort);
    EXPECT_EQ(topSort.Cast()->Limit(), 3);
}

TEST(SortPlan, LimitPushdownStaysAboveOtherOperators) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"a", i64}});
    auto plan = TryBuildSqlPlan("SELECT a FROM t", source);
    ASSERT_TRUE(plan.has_value());
    auto filter = MakeFilter(TestTypes(), *plan, "(> a 0)");
    ASSERT_TRUE(filter.has_value());

    std::vector<TSortKey> sortKeys{{.Column = "a"}};
    std::vector<TOperatorPtr> barriers = {
        *filter,
        NQumir::MakeIntrusive<TJoinOperator>(TestTypes(),
            *plan, *plan, std::vector<TJoinKey>{{"a", "a"}}, EJoinType::LeftSemi, nullptr),
        NQumir::MakeIntrusive<TAggregateOperator>(TestTypes(),
            *plan, std::vector<std::string>{"a"}, std::vector<TAggregateSpec>{}),
        NQumir::MakeIntrusive<TSortOperator>(TestTypes(), *plan, sortKeys),
        NQumir::MakeIntrusive<TTopSortOperator>(TestTypes(), *plan, sortKeys, 8),
        NQumir::MakeIntrusive<TLimitOperator>(TestTypes(), (*plan)->Inputs().front(), 7),
        NQumir::MakeIntrusive<TUnionAllOperator>(TestTypes(), std::vector<TOperatorPtr>{*plan, *plan}),
        NQumir::MakeIntrusive<TWindowOperator>(TestTypes(),
            *plan, std::vector<std::string>{}, sortKeys, std::nullopt,
            std::vector<TWindowFunc>{{.Name = "r", .Func = "rank"}}),
        NQumir::MakeIntrusive<TLateMaterializeOperator>(TestTypes(),
            *plan, "a", std::vector<TLateMaterializeColumn>{
                {.PhysicalName = "a", .OutputName = "a", .Type = i64},
            }),
    };

    for (const auto& barrier : barriers) {
        SCOPED_TRACE(barrier->RelName());
        auto limit = NQumir::MakeIntrusive<TLimitOperator>(TestTypes(), barrier, 3);
        auto optimized = PushDownLimits(TestTypes(), limit);
        ASSERT_EQ(optimized, limit);
        EXPECT_EQ(limit->Input(), barrier);
        EXPECT_EQ(limit->Limit(), 3);
    }
}

// LIMIT 0 reads nothing above the skip, and a sum of the rows that overflows bounds nothing.
TEST(SortPlan, LimitStaysAboveSkip) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"a", i64}});
    for (const std::string limit : {"0", "9223372036854775807"}) {
        SCOPED_TRACE(limit);
        auto plan = TryBuildSqlPlan("SELECT a FROM t ORDER BY a LIMIT " + limit + " OFFSET 1", source);
        ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

        auto optimized = ApplyTopSort(TestTypes(), PushDownLimits(TestTypes(), *plan));

        auto top = TMaybeOp<TLimitOperator>(optimized);
        ASSERT_TRUE(top);
        EXPECT_EQ(std::to_string(top.Cast()->Limit()), limit);
        auto skip = TMaybeOp<TSkipOperator>(top.Cast()->Input());
        ASSERT_TRUE(skip);
        EXPECT_TRUE(TMaybeOp<TSortOperator>(skip.Cast()->Input()));
    }
}

TEST(SortPlan, LimitAndTopSortPassesTraverseUnionUnderTopSort) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"a", i64}, {"b", i64}});
    auto first = TryBuildSqlPlan("SELECT a FROM t ORDER BY b LIMIT 3", source);
    auto second = TryBuildSqlPlan("SELECT a FROM t ORDER BY b LIMIT 5", source);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());

    auto unionAll = NQumir::MakeIntrusive<TUnionAllOperator>(TestTypes(),
        std::vector<TOperatorPtr>{*first, *second});
    auto root = NQumir::MakeIntrusive<TTopSortOperator>(TestTypes(),
        unionAll, std::vector<TSortKey>{{.Column = "a"}}, 2);
    auto optimized = ApplyTopSort(TestTypes(), PushDownLimits(TestTypes(), root));

    ASSERT_EQ(optimized, root);
    ASSERT_EQ(root->Input(), unionAll);
    ASSERT_EQ(unionAll->Inputs().size(), 2u);
    std::vector<int64_t> limits;
    for (const auto& input : unionAll->Inputs()) {
        auto project = TMaybeOp<TProjectOperator>(input);
        ASSERT_TRUE(project);
        auto topSort = TMaybeOp<TTopSortOperator>(project.Cast()->Input());
        ASSERT_TRUE(topSort);
        ASSERT_EQ(topSort.Cast()->Keys().size(), 1u);
        EXPECT_EQ(topSort.Cast()->Keys()[0].Column, "__sort_0");
        limits.push_back(topSort.Cast()->Limit());
    }
    EXPECT_EQ(limits, (std::vector<int64_t>{3, 5}));
}

TEST(SortPlan, QualifyColumnsUpdatesTopSortKeys) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"s_name", i64}});
    auto sourceOp = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(source), "supplier.parquet");
    auto aggregate = NQumir::MakeIntrusive<TAggregateOperator>(TestTypes(),
        sourceOp,
        std::vector<std::string>{"s_name"},
        std::vector<TAggregateSpec>{{.Name = "numwait", .Func = "count"}});
    auto topSort = NQumir::MakeIntrusive<TTopSortOperator>(TestTypes(),
        aggregate,
        std::vector<TSortKey>{
            {.Column = "numwait", .Direction = ESortDirection::Desc},
            {.Column = "s_name", .Direction = ESortDirection::Asc},
        },
        100);

    AssignSourceAliases(TestTypes(), topSort);
    QualifyColumns(TestTypes(), topSort);

    ASSERT_EQ(aggregate->GroupKeys().size(), 1u);
    EXPECT_EQ(aggregate->GroupKeys()[0], "supplier.s_name");
    ASSERT_EQ(topSort->Keys().size(), 2u);
    EXPECT_EQ(topSort->Keys()[0].Column, "numwait");
    EXPECT_EQ(topSort->Keys()[1].Column, "supplier.s_name");
}

TEST(SortPlan, OrderByInputNameReusesSelectedGroupKey) {
    // ORDER BY on an unqualified name of a qualified group key binds as the SELECT
    // list does, so it sorts on the selected output instead of a hidden column.
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"a", i64}, {"b", i64}});
    auto plan = TryBuildSqlPlan(
        "SELECT d1.a AS x, count(*) AS c FROM t d1 GROUP BY d1.a ORDER BY a", source);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    auto sort = TMaybeOp<TSortOperator>(*plan);
    ASSERT_TRUE(sort);
    ASSERT_EQ(sort.Cast()->Keys().size(), 1u);
    EXPECT_EQ(sort.Cast()->Keys()[0].Column, "x");
}

TEST(SortPlan, GroupBySelectAliasMaterializesAliasedExpression) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"a", i64}, {"b", i64}});
    auto plan = TryBuildSqlPlan(
        "SELECT a + b AS k, count(*) AS c FROM t src GROUP BY k", source);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    auto topProject = TMaybeOp<TProjectOperator>(*plan);
    ASSERT_TRUE(topProject);
    EXPECT_EQ(
        NQumir::NAst::NCore::PrintAst(
            topProject.Cast()->Projections()[0].Expression),
        "k");

    auto aggregate = TMaybeOp<TAggregateOperator>(topProject.Cast()->Input());
    ASSERT_TRUE(aggregate);
    EXPECT_EQ(aggregate.Cast()->GroupKeys(), (std::vector<std::string>{"k"}));

    auto keyProject = TMaybeOp<TProjectOperator>(aggregate.Cast()->Input());
    ASSERT_TRUE(keyProject);
    ASSERT_FALSE(keyProject.Cast()->Projections().empty());
    EXPECT_EQ(keyProject.Cast()->Projections()[0].Name, "k");
    EXPECT_EQ(
        NQumir::NAst::NCore::PrintAst(
            keyProject.Cast()->Projections()[0].Expression),
        "(+ |src.a| |src.b|)");

    AssignSourceAliases(TestTypes(), *plan);
    QualifyColumns(TestTypes(), *plan);
    EXPECT_NO_THROW(AnnotateTypes(TestTypes(), *plan, TestAnnotation()));
}

TEST(SortPlan, GroupByDropsConstantFromCompositeKey) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"url", i64}});
    auto plan = TryBuildSqlPlan(
        "SELECT 1, url, count(*) AS c FROM t GROUP BY 1, url", source);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    auto topProject = TMaybeOp<TProjectOperator>(*plan);
    ASSERT_TRUE(topProject);
    EXPECT_EQ(
        NQumir::NAst::NCore::PrintAst(
            topProject.Cast()->Projections()[0].Expression),
        "1");

    auto aggregate = TMaybeOp<TAggregateOperator>(topProject.Cast()->Input());
    ASSERT_TRUE(aggregate);
    EXPECT_EQ(aggregate.Cast()->GroupKeys(), (std::vector<std::string>{"t.url"}));
    EXPECT_TRUE(TMaybeOp<TSourceOperator>(aggregate.Cast()->Input()));

    AssignSourceAliases(TestTypes(), *plan);
    QualifyColumns(TestTypes(), *plan);
    EXPECT_NO_THROW(AnnotateTypes(TestTypes(), *plan, TestAnnotation()));
}

TEST(SortPlan, GroupByDropsAffineKeysDeterminedByRetainedColumn) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"client_ip", i64}});
    auto plan = TryBuildSqlPlan(
        "SELECT client_ip, client_ip - 1, client_ip - 2, client_ip - 3, "
        "count(*) AS c FROM t GROUP BY client_ip, client_ip - 1, "
        "client_ip - 2, client_ip - 3",
        source);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    auto topProject = TMaybeOp<TProjectOperator>(*plan);
    ASSERT_TRUE(topProject);
    EXPECT_EQ(
        NQumir::NAst::NCore::PrintAst(
            topProject.Cast()->Projections()[1].Expression),
        "(- |t.client_ip| 1)");

    auto aggregate = TMaybeOp<TAggregateOperator>(topProject.Cast()->Input());
    ASSERT_TRUE(aggregate);
    EXPECT_EQ(
        aggregate.Cast()->GroupKeys(),
        (std::vector<std::string>{"t.client_ip"}));
    EXPECT_TRUE(TMaybeOp<TSourceOperator>(aggregate.Cast()->Input()));

    AssignSourceAliases(TestTypes(), *plan);
    QualifyColumns(TestTypes(), *plan);
    EXPECT_NO_THROW(AnnotateTypes(TestTypes(), *plan, TestAnnotation()));
}

TEST(SortPlan, GroupByKeepsAffineKeyWithoutItsBaseKey) {
    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"client_ip", i64}});
    auto plan = TryBuildSqlPlan(
        "SELECT client_ip - 1, count(*) AS c FROM t GROUP BY client_ip - 1",
        source);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());

    auto topProject = TMaybeOp<TProjectOperator>(*plan);
    ASSERT_TRUE(topProject);
    auto aggregate = TMaybeOp<TAggregateOperator>(topProject.Cast()->Input());
    ASSERT_TRUE(aggregate);
    EXPECT_EQ(aggregate.Cast()->GroupKeys(), (std::vector<std::string>{"gb_0"}));
    EXPECT_TRUE(TMaybeOp<TProjectOperator>(aggregate.Cast()->Input()));
}

TEST(SortPlan, ColumnPruningKeepsSortKeyColumns) {
    using namespace NQumir::NAst;

    auto i64 = TestTypes().MakeInteger();
    NQdb::TMockSource source(TMockColumns{}, {{"a", i64}, {"b", i64}, {"c", i64}});
    auto sourceOp = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(source), "t");
    auto sort = NQumir::MakeIntrusive<TSortOperator>(TestTypes(), sourceOp, std::vector<TSortKey>{
        {.Column = "b", .Direction = ESortDirection::Asc},
    });
    auto project = NQumir::MakeIntrusive<TProjectOperator>(TestTypes(), sort, std::vector<TProjectionSpec>{
        {.Name = "a", .Expression = Ident("a")},
    });

    ApplyColumnPruning(TestTypes(), project);

    EXPECT_EQ(FieldNames(sourceOp->OutputColumns()), (std::vector<std::string>{"a", "b"}));
    EXPECT_EQ(FieldNames(sort->RequiredColumns()), (std::vector<std::string>{"a", "b"}));
}

// Sorts a nullable integer key over two batches by `order` and returns the
// payload (the row's input position) in output order.
template<typename TInt>
std::vector<int64_t> SortIntKeyPayload(const std::vector<TInt>& keys, int64_t nullRow, const char* order) {
    const auto half = std::ssize(keys) / 2;
    auto batch = [&](int64_t from) {
        const std::vector<TInt> part(keys.begin() + from, keys.begin() + from + half);
        if constexpr (std::is_same_v<TInt, int32_t>) {
            return TBatch(I32(part).Null({nullRow}), I64(Range(from, half)));
        } else {
            return TBatch(I64(part).Null({nullRow}), I64(Range(from, half)));
        }
    };
    TMockTable source({"k", "payload"}, batch(0), batch(half));
    auto plan = TryBuildSqlPlan(std::string("SELECT k, payload FROM t ORDER BY ") + order, source);
    EXPECT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
    if (!plan) {
        return {};
    }
    return Values<int64_t>(RunPlan(*plan)->TakeOutputs(), 1);
}

// The expected payload of SortIntKeyPayload: a stable sort of the input positions.
template<typename TInt>
std::vector<int64_t> StableIntKeyOrder(const std::vector<TInt>& keys, uint8_t nullRow, bool desc, bool nullsFirst) {
    const size_t half = keys.size() / 2;
    auto isNull = [&](int64_t row) {
        return static_cast<size_t>(row) % half == nullRow;
    };
    std::vector<int64_t> rows(keys.size());
    std::iota(rows.begin(), rows.end(), 0);
    std::stable_sort(rows.begin(), rows.end(), [&](int64_t a, int64_t b) {
        if (isNull(a) || isNull(b)) {
            return isNull(a) != isNull(b) && isNull(a) == nullsFirst;
        }
        return desc ? keys[b] < keys[a] : keys[a] < keys[b];
    });
    return rows;
}

// The radix sort skips a pass in which every key has the same byte, and the
// row ids end in the caller's array after an odd number of moving passes.
TEST(SortExec, IntegerKeysSkipPassesThatMoveNothing) {
    // Keys that differ in 1, 2 or 3 bytes, with repeats so that ties show stability.
    const std::vector<std::vector<int64_t>> keys64 = {
        {0x0102030405060700 + 7, 0x0102030405060700 + 3, 0x0102030405060700 + 9, 0x0102030405060700 + 3,
         0x0102030405060700 + 0, 0x0102030405060700 + 3, 0x0102030405060700 + 255, 0x0102030405060700 + 9,
         0x0102030405060700 + 1, 0x0102030405060700 + 7},
        {0x1200 + 7, 0x3400 + 3, 0x1200 + 9, 0x3400 + 3, 0x0000 + 0, 0x3400 + 7, 0x1200 + 3, 0x0000 + 9, 0x3400 + 3, 0x1200 + 7},
        {(int64_t(3) << 40) | (1 << 16) | 5, (int64_t(1) << 40) | (2 << 16) | 9, (int64_t(3) << 40) | (1 << 16) | 2,
         (int64_t(2) << 40) | 5, (int64_t(3) << 40) | (1 << 16) | 5, (int64_t(1) << 40) | (7 << 16) | 1,
         (int64_t(2) << 40) | 5, (int64_t(3) << 40) | 2, (int64_t(1) << 40) | (2 << 16) | 9,
         (int64_t(2) << 40) | (1 << 16)},
    };
    for (const auto& keys : keys64) {
        for (const auto& [order, desc, nullsFirst] : {
                 std::tuple{"k DESC NULLS FIRST", true, true},
                 std::tuple{"k DESC NULLS LAST", true, false},
                 std::tuple{"k ASC NULLS FIRST", false, true},
                 std::tuple{"k ASC NULLS LAST", false, false}})
        {
            EXPECT_EQ(SortIntKeyPayload(keys, 2, order), StableIntKeyOrder(keys, 2, desc, nullsFirst)) << order;
            std::vector<int32_t> narrow;
            for (int64_t key : keys) {
                narrow.push_back(static_cast<int32_t>(key ^ (key >> 32)));
            }
            EXPECT_EQ(SortIntKeyPayload(narrow, 2, order), StableIntKeyOrder(narrow, 2, desc, nullsFirst)) << order;
        }
    }
}

TEST(SortExec, TopSortMergesBatchesStably) {
    TMockTable source({"k", "payload"},
        TBatch(I64({1, 2, 2}), I64({10, 20, 21})), TBatch(I64({0, 2, 1}), I64({0, 22, 11})));
    auto plan = TryBuildSqlPlan("SELECT k, payload FROM t ORDER BY k LIMIT 5", source);
    ASSERT_TRUE(plan.has_value()) << (plan ? "" : plan.error().ToString());
    auto optimized = ApplyTopSort(TestTypes(), *plan);
    ASSERT_TRUE(TMaybeOp<TTopSortOperator>(optimized));

    EXPECT_EQ((AllRows<int64_t, int64_t>(RunPlan(optimized)->TakeOutputs())),
        (TRowsOf<int64_t, int64_t>{{0, 0}, {1, 10}, {1, 11}, {2, 20}, {2, 21}}));
}

TEST(SortExec, HeapTopSortMergesReducedBatchesStably) {
    constexpr int64_t batchRows = 128;
    constexpr int64_t limit = 7;
    const auto keys1 = Each(batchRows, [](int64_t row) { return row * 37 % 23; });
    const auto keys2 = Each(batchRows, [](int64_t row) { return (row + 11) * 29 % 23; });
    TMockTable source({"k", "payload"},
        TBatch(I64(keys1), I64(Range(0, batchRows))),
        TBatch(I64(keys2), I64(Range(batchRows, batchRows))));
    auto sourceOp = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(source), "t");
    auto root = NQumir::MakeIntrusive<TTopSortOperator>(TestTypes(),
        sourceOp,
        std::vector<TSortKey>{
            {.Column = "k", .Direction = ESortDirection::Asc},
        },
        limit);

    auto expected = Range(0, batchRows * 2);
    auto keyAt = [&](int64_t row) {
        return row < batchRows
            ? keys1[row]
            : keys2[row - batchRows];
    };
    std::stable_sort(expected.begin(), expected.end(),
        [&](int64_t left, int64_t right) {
            return keyAt(left) < keyAt(right);
        });
    expected.resize(limit);
    EXPECT_EQ(Values<int64_t>(RunPlan(root)->TakeOutputs(), 1), expected);
}

TEST(SortExec, AllEqualNumericKeysKeepInputOrderWithRadixKernel) {
    TMockTable source({"k", "payload"}, TBatch(I64({7, 7, 7, 7}), I64({10, 20, 30, 40})));
    auto sourceOp = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(source), "t");
    auto root = NQumir::MakeIntrusive<TSortOperator>(TestTypes(), sourceOp, std::vector<TSortKey>{
        {.Column = "k", .Direction = ESortDirection::Desc},
    });

    EXPECT_EQ(Values<int64_t>(RunPlan(root)->TakeOutputs(), 1), (std::vector<int64_t>{10, 20, 30, 40}));
}

TEST(SortExec, MaterializesNullableDecimalPayload) {
    // DECIMAL(20,2) is stored in i128 (BinInt); one of p <= 18 would be a plain i64.
    TMockTable source({"k", "amount"}, TBatch(I64({2, 1, 3}), Dec({20, 2}, {2000, 9999, 3000}).Null({1})));
    auto sourceOp = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(source), "t");
    auto sort = NQumir::MakeIntrusive<TSortOperator>(TestTypes(), sourceOp, std::vector<TSortKey>{
        {.Column = "k", .Direction = ESortDirection::Asc},
    });

    auto runtime = RunPlan(sort);

    TRowSet out{};
    ASSERT_TRUE(runtime->Next(out));
    EXPECT_EQ((Rows<int64_t, __int128>(out)),
        (TRowsOf<int64_t, __int128>{{1, std::nullopt}, {2, 2000}, {3, 3000}}));
    // The output has a zero under its NULL, not the 9999 of the input.
    EXPECT_TRUE(reinterpret_cast<const __int128*>(out.Columns[1].Data)[0] == 0);
    Release(&out);
}

TEST(SortExec, RespectsInputSelection) {
    TMockTable source({"name", "score"}, TBatch(Str({"c", "a", "b"}), I64({3, 1, 2})).Select({1, 0, 1}));
    auto sourceOp = NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(source), "t");
    auto root = NQumir::MakeIntrusive<TSortOperator>(TestTypes(), sourceOp, std::vector<TSortKey>{
        {.Column = "score", .Direction = ESortDirection::Asc},
    });

    EXPECT_EQ((AllRows<std::string, int64_t>(RunPlan(root)->TakeOutputs())),
        (TRowsOf<std::string, int64_t>{{"b", 2}, {"c", 3}}));
}

int main(int argc, char** argv) {
    NQumir::NCodeGen::TLLVMInitializer initializer;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
