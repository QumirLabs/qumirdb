#include <gtest/gtest.h>
#include "mock_source.h"
#include "plan_runner.h"
#include "test_types.h"
#include "test_util.h"

#include <qdb/exec/join_exec.h>
#include <qdb/exec/planner_helpers.h>
#include <qdb/io/rowset.h>
#include <qdb/plan/ops/aggregate.h>
#include <qdb/plan/ops/filter.h>
#include <qdb/plan/ops/join.h>
#include <qdb/plan/ops/operator.h>
#include <qdb/plan/ops/project.h>
#include <qdb/plan/ops/source.h>
#include <qdb/plan/ops/union.h>
#include <qdb/plan/ops/stats.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/plan/passes/runtime_filters.h>
#include <qdb/plan/passes/typing.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/type.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace NQdb;
using namespace NQdb::NScheduler;
using namespace NQumir::NAst;
using namespace NQumir::NAst::NLiterals;

namespace {

TTypePtr I64Type() { return TestTypes().MakeInteger(TIntegerType::I64); }

TTypePtr KeyValSchema(const std::string& key, const std::string& val, bool nullableKey = false) {
    return TestTypes().MakeStruct(std::vector<std::pair<std::string, TTypePtr>>{
        {key, nullableKey ? MakeNullableType(TestTypes(), I64Type()) : I64Type()},
        {val, I64Type()}});
}

struct TOut4 {
    int64_t Lk, Lv, Rk, Rv;
    auto operator<=>(const TOut4&) const = default;
};

// A compiled join stage: its kernel and its words.
struct TJoinStage {
    std::shared_ptr<TKernelSlot> Slot;
    std::vector<int64_t> Words;
};

TJoinStage JoinStage(const TJoinKernels& kernels, EJoinType type, EJoinBuildSide buildSide)
{
    return {kernels.Slot, JoinStageWords(kernels, type, buildSide)};
}

// The join on the row join table.
TJoinStage RowJoinStage(TKernelCompiler& compiler, const NKernel::TOperatorKernelSpec& spec,
    EJoinBuildSide buildSide, uint64_t probeHoldBytes)
{
    const auto kernels = compiler.CompileRowJoin(spec, buildSide == EJoinBuildSide::Left);
    return {kernels.Slot, RowJoinStageWords(kernels, buildSide, probeHoldBytes)};
}

TJoinKernels CompileJoin(TKernelCompiler& compiler,
    const TTypePtr& leftType, const TTypePtr& rightType, EJoinType type)
{
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
        static_cast<const TStructType&>(*leftType),
        static_cast<const TStructType&>(*rightType),
        {{"lk", "rk"}}, type, nullptr);
    return compiler.CompileJoin(spec);
}

using TFetch = std::function<EFetchResult(TRowSet&)>;

// An input that pulls the next batch of its source when the task fetches it.
class TPullConnection final : public TOneToOneConnection {
public:
    TPullConnection(const TFetch& source, int port, std::vector<int>* asked)
        : Source_(source)
        , Port_(port)
        , Asked_(asked)
    {}

    EFetchResult Fetch(size_t, TRowSet& rowSet, TWatermark*) override {
        const auto fetched = Source_(rowSet);
        if (fetched != EFetchResult::NO_DATA && Asked_) {
            Asked_->push_back(Port_);
        }
        return fetched;
    }

private:
    const TFetch& Source_;
    int Port_;
    std::vector<int>* Asked_;
};

// Runs a join stage as the scheduler does, handing it a batch of an input only
// when it fetches that input. `asked` gets the inputs in the order it reads
// them, end included; `afterCall` runs after every task call.
std::vector<TRowSet> RunStage(
    std::shared_ptr<TKernelSlot> slot, std::vector<int64_t> words,
    const TFetch& left, const TFetch& right,
    std::vector<int>* asked = nullptr,
    const std::function<void()>& afterCall = {})
{
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TPullConnection leftInput(left, 0, asked);
    TPullConnection rightInput(right, 1, asked);
    TOneToOneConnection output(1);
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = std::move(slot), .Words = std::move(words)}),
        {TInputPort{.Connection = &leftInput}, TInputPort{.Connection = &rightInput}},
        TOutputPort{.Connection = &output});
    std::vector<TRowSet> outputs;
    for (;;) {
        const auto result = task.Execute();
        if (afterCall) {
            afterCall();
        }
        TRowSet batch;
        while (output.Fetch(0, batch) == EFetchResult::OK) {
            outputs.push_back(batch);
        }
        if (result == ETaskResult::FINISHED) {
            return outputs;
        }
    }
}

// The same for the hash join stage.
std::vector<TRowSet> RunJoinStage(
    const TJoinKernels& kernels, EJoinType type, EJoinBuildSide buildSide,
    const TFetch& left, const TFetch& right,
    std::vector<int>* asked = nullptr,
    const std::function<void()>& afterCall = {})
{
    return RunStage(kernels.Slot, JoinStageWords(kernels, type, buildSide), left, right, asked, afterCall);
}

// The build input is read whole, its end included, before the other one.
void ExpectBuildReadFirst(const std::vector<int>& asked, EJoinBuildSide buildSide) {
    const int build = buildSide == EJoinBuildSide::Right ? 1 : 0;
    EXPECT_TRUE(std::ranges::is_sorted(asked, {}, [build](int port) { return port != build; }))
        << "the other input was read during the build";
}

struct TOut2 {
    int64_t Lk, Lv;
    auto operator<=>(const TOut2&) const = default;
};

// A way to run a SEMI/ANTI join: the symmetric table builds either side or
// both (Auto), the row join table either side.
struct TSemiAntiPlan {
    EJoinBuildSide BuildSide;
    bool RowTable = false;
};

const std::array<TSemiAntiPlan, 5> SemiAntiPlans = {{
    {EJoinBuildSide::Auto},
    {EJoinBuildSide::Left},
    {EJoinBuildSide::Right},
    {EJoinBuildSide::Left, true},
    {EJoinBuildSide::Right, true},
}};

std::string SemiAntiPlanName(const TSemiAntiPlan& plan) {
    return std::string(plan.RowTable ? "row" : "symmetric") + " table, build "
        + std::string(JoinBuildSideName(plan.BuildSide));
}

// Duplicate right keys must not duplicate SEMI output. The row join table holds
// no probe batch here, so neither processor reads its probe side early.
std::vector<TOut2> RunSemiAnti(
    EJoinType type, TSemiAntiPlan plan, bool nullableKeys = false,
    bool nullsEqual = false)
{
    const auto buildSide = plan.BuildSide;
    std::vector<int64_t> lk0 = {1, 2}, lv0 = {10, 20};
    std::vector<int64_t> lk1 = {1, 3}, lv1 = {30, 40};
    std::vector<int64_t> rk0 = {1, 1}, rv0 = {100, 200};
    std::vector<int64_t> rk1 = {2}, rv1 = {300};
    std::vector<TColumn> lcols0, lcols1, rcols0, rcols1;

    auto leftType = KeyValSchema("lk", "lv", nullableKeys);
    auto rightType = KeyValSchema("rk", "rv", nullableKeys);
    auto leftBatch0 = KeyValBatch(lk0.data(), lv0.data(), 2, lcols0);
    auto leftBatch1 = KeyValBatch(lk1.data(), lv1.data(), 2, lcols1);
    auto rightBatch0 = KeyValBatch(rk0.data(), rv0.data(), 2, rcols0);
    auto rightBatch1 = KeyValBatch(rk1.data(), rv1.data(), 1, rcols1);

    uint8_t valid = 0b00000001;
    uint8_t invalid = 0;
    if (nullableKeys) {
        lcols0[0].Mask = &valid;
        lcols1[0].Mask = &valid;
        rcols0[0].Mask = &valid;
        rcols1[0].Mask = &invalid;
    }

    int rightIndex = 0;
    int leftIndex = 0;
    auto right = [&](TRowSet& rowSet) {
        if (rightIndex == 0) { rowSet = rightBatch0; ++rightIndex; return EFetchResult::OK; }
        if (rightIndex == 1) { rowSet = rightBatch1; ++rightIndex; return EFetchResult::OK; }
        return EFetchResult::FINISHED;
    };
    auto left = [&](TRowSet& rowSet) {
        if (leftIndex == 0) { rowSet = leftBatch0; ++leftIndex; return EFetchResult::OK; }
        if (leftIndex == 1) { rowSet = leftBatch1; ++leftIndex; return EFetchResult::OK; }
        return EFetchResult::FINISHED;
    };

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
        static_cast<const TStructType&>(*leftType),
        static_cast<const TStructType&>(*rightType),
        {{"lk", "rk", nullsEqual}}, type, nullptr);
    std::vector<int> asked;
    const auto stage = plan.RowTable ? RowJoinStage(compiler, spec, buildSide, /*probeHoldBytes=*/0)
                                     : JoinStage(compiler.CompileJoin(spec), type, buildSide);
    auto outputs = RunStage(stage.Slot, stage.Words, left, right, &asked);
    if (buildSide != EJoinBuildSide::Auto) {
        ExpectBuildReadFirst(asked, buildSide);
    }

    std::vector<TOut2> got;
    for (auto& out : outputs) {
        EXPECT_EQ(out.ColumnCount, 2) << "semi/anti emits left columns only";
        const auto* c0 = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
        const auto* c1 = reinterpret_cast<const int64_t*>(out.Columns[1].Data);
        for (int64_t i = 0; i < out.RowCount; ++i) {
            const bool validKey = !out.Columns[0].Mask ||
                ((out.Columns[0].Mask[i / 8] >> (i % 8)) & 1);
            if (nullableKeys) {
                EXPECT_EQ(validKey, c1[i] == 10 || c1[i] == 30);
            }
            got.push_back({validKey ? c0[i] : 0, c1[i]});
        }
        Release(&out);
    }
    std::sort(got.begin(), got.end());
    return got;
}

std::vector<TOut2> ExpectedSemiAnti(EJoinType type) {
    std::vector<TOut2> e = type == EJoinType::LeftAnti
        ? std::vector<TOut2>{{3, 40}}
        : std::vector<TOut2>{{1, 10}, {1, 30}, {2, 20}};
    std::sort(e.begin(), e.end());
    return e;
}

// Runs the stage with a one-batch build side and a two-batch probe side, which
// it reads only after the whole build side; returns the inner-join rows.
std::vector<TOut4> RunAsymmetric(EJoinBuildSide buildSide) {
    std::vector<int64_t> lk = {1, 2, 1}, lv = {10, 20, 30};
    std::vector<int64_t> rk0 = {1, 1}, rv0 = {100, 200};
    std::vector<int64_t> rk1 = {3}, rv1 = {300};
    std::vector<TColumn> lcols, rcols0, rcols1;

    auto leftType = KeyValSchema("lk", "lv");
    auto rightType = KeyValSchema("rk", "rv");
    auto leftBatch = KeyValBatch(lk.data(), lv.data(), 3, lcols);
    auto rightBatch0 = KeyValBatch(rk0.data(), rv0.data(), 2, rcols0);
    auto rightBatch1 = KeyValBatch(rk1.data(), rv1.data(), 1, rcols1);

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto kernels = CompileJoin(compiler, leftType, rightType, EJoinType::Inner);

    int rightIndex = 0;
    int leftIndex = 0;
    auto right = [&](TRowSet& rowSet) {
        if (rightIndex == 0) { rowSet = rightBatch0; ++rightIndex; return EFetchResult::OK; }
        if (rightIndex == 1) { rowSet = rightBatch1; ++rightIndex; return EFetchResult::OK; }
        return EFetchResult::FINISHED;
    };
    auto left = [&](TRowSet& rowSet) {
        if (leftIndex == 0) { rowSet = leftBatch; ++leftIndex; return EFetchResult::OK; }
        return EFetchResult::FINISHED;
    };

    std::vector<int> asked;
    auto outputs = RunJoinStage(kernels, EJoinType::Inner, buildSide, left, right, &asked);
    ExpectBuildReadFirst(asked, buildSide);
    std::vector<TOut4> got;
    for (auto& out : outputs) {
        const auto* c0 = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
        const auto* c1 = reinterpret_cast<const int64_t*>(out.Columns[1].Data);
        const auto* c2 = reinterpret_cast<const int64_t*>(out.Columns[2].Data);
        const auto* c3 = reinterpret_cast<const int64_t*>(out.Columns[3].Data);
        for (int64_t i = 0; i < out.RowCount; ++i) {
            got.push_back({c0[i], c1[i], c2[i], c3[i]});
        }
        Release(&out);
    }
    std::sort(got.begin(), got.end());
    return got;
}

std::vector<TOut4> ExpectedInner() {
    // lk {1,2,1} x rk {1,1,3}: key 1 matches (l rows 10,30) x (r rows 100,200).
    std::vector<TOut4> e = {
        {1, 10, 1, 100}, {1, 10, 1, 200}, {1, 30, 1, 100}, {1, 30, 1, 200}};
    std::sort(e.begin(), e.end());
    return e;
}

// Most tests choose a build side on the default table; a few check the ratio
// rule that only the symmetric table keeps.
const auto DefaultTable = NScheduler::TJoinSettings{}.Table;
constexpr auto SymmetricTable = NScheduler::EJoinTableKind::Symmetric;

TStatsPtr Rows(uint64_t n) {
    auto s = std::make_shared<TStats>();
    s->RowCount = n;
    return s;
}

TOperatorPtr JoinOfType(EJoinType type) {
    auto left = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"lk", I64Type()}, {"lv", I64Type()}});
    auto right = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"rk", I64Type()}, {"rv", I64Type()}});
    auto join = MakeJoin(TestTypes(), left, right, {{"lk", "rk"}}, type);
    EXPECT_TRUE(join.has_value()) << (join ? "" : join.error().ToString());
    return NQumir::StaticPointerCast<IOperator>(join.value_or(nullptr));
}

TOperatorPtr InnerJoin() {
    auto left = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"lk", I64Type()}, {"lv", I64Type()}});
    auto right = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"rk", I64Type()}, {"rv", I64Type()}});
    auto join = MakeJoin(TestTypes(), left, right, {{"lk", "rk"}}, EJoinType::Inner);
    EXPECT_TRUE(join.has_value()) << (join ? "" : join.error().ToString());
    return NQumir::StaticPointerCast<IOperator>(join.value_or(nullptr));
}

} // namespace

TEST(AsymmetricJoin, BuildRightMatchesSymmetric) {
    EXPECT_EQ(RunAsymmetric(EJoinBuildSide::Right), ExpectedInner());
}

TEST(AsymmetricJoin, BuildLeftMatchesSymmetric) {
    EXPECT_EQ(RunAsymmetric(EJoinBuildSide::Left), ExpectedInner());
}

TStatsPtr RowsWithKeyNdv(uint64_t rows, const std::string& column,
    uint64_t ndv, bool exact = false) {
    auto s = std::make_shared<TStats>();
    s->RowCount = rows;
    auto col = std::make_shared<TStats::TColumnStats>();
    col->Domain = col->Distinct = ndv;
    col->DomainIsExact = exact;
    s->ColumnStats[column] = std::move(col);
    return s;
}

std::optional<TRuntimeFilterSpec> AttachTo(const TOperatorPtr& join) {
    uint32_t nextId = 1;
    AttachRuntimeFilters(join, nextId);
    return static_cast<TJoinOperator*>(join.Get())->RuntimeFilter();
}

TEST(AttachRuntimeFilters, EmitsFromTheSideWithFewerDistinctKeys) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());

    j->Left()->Stats_ = RowsWithKeyNdv(400000, "lk", 400000);
    j->Right()->Stats_ = RowsWithKeyNdv(40000, "rk", 10000);
    auto emitted = AttachTo(join);
    ASSERT_TRUE(emitted.has_value());
    EXPECT_EQ(emitted->Id, 1u);
    EXPECT_EQ(emitted->BuildSide, EJoinFilterSide::Right);
    EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Right);

    j->Left()->Stats_ = RowsWithKeyNdv(40000, "lk", 10000);
    j->Right()->Stats_ = RowsWithKeyNdv(400000, "rk", 400000);
    emitted = AttachTo(join);
    ASSERT_TRUE(emitted.has_value());
    EXPECT_EQ(emitted->BuildSide, EJoinFilterSide::Left);
    EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Left);
}

TEST(AttachRuntimeFilters, JudgesDistinctKeysNotRows) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());

    j->Left()->Stats_ = RowsWithKeyNdv(1000000, "lk", 1000000);
    j->Right()->Stats_ = RowsWithKeyNdv(50000000, "rk", 100);
    EXPECT_FALSE(AttachTo(join).has_value())
        << "a low-NDV side is too expensive to build when it has 50M rows";

    j->Left()->Stats_ = RowsWithKeyNdv(50000000, "lk", 1000);
    j->Right()->Stats_ = RowsWithKeyNdv(1000, "rk", 1000);
    EXPECT_FALSE(AttachTo(join).has_value());

    j->Left()->Stats_ = RowsWithKeyNdv(50000000, "lk", 50000000);
    j->Right()->Stats_ = RowsWithKeyNdv(1000000, "rk", 100);
    auto emitted = AttachTo(join);
    ASSERT_TRUE(emitted.has_value());
    EXPECT_EQ(emitted->BuildSide, EJoinFilterSide::Right);
}

TEST(AttachRuntimeFilters, AccountsForForcedBuildAndNdvUncertainty) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());

    j->Left()->Stats_ = RowsWithKeyNdv(50000, "lk", 50000);
    j->Right()->Stats_ = RowsWithKeyNdv(10000, "rk", 10000);
    EXPECT_FALSE(AttachTo(join).has_value())
        << "weak filter does not pay for blocking a 5:1 join";

    j->Left()->Stats_ = RowsWithKeyNdv(300000, "lk", 300000);
    j->Right()->Stats_ = RowsWithKeyNdv(100000, "rk", 100);
    auto emitted = AttachTo(join);
    ASSERT_TRUE(emitted.has_value())
        << "high selectivity can pay for a 3:1 build barrier";
    EXPECT_EQ(emitted->BuildSide, EJoinFilterSide::Right);

    j->Left()->Stats_ = RowsWithKeyNdv(50000, "lk", 50000, true);
    j->Right()->Stats_ = RowsWithKeyNdv(10000, "rk", 10000, true);
    EXPECT_TRUE(AttachTo(join).has_value())
        << "exact NDV removes the uncertainty margin";

    j->MutableKeys().push_back({"lv", "rv"});
    j->Left()->Stats_ = RowsWithKeyNdv(50000, "lk", 250, true);
    j->Right()->Stats_ = RowsWithKeyNdv(10000, "rk", 100, true);
    j->Left()->Stats_->ColumnStats["lv"] =
        RowsWithKeyNdv(50000, "lv", 200, true)->ColumnStats.at("lv");
    j->Right()->Stats_->ColumnStats["rv"] =
        RowsWithKeyNdv(10000, "rv", 100, true)->ColumnStats.at("rv");
    EXPECT_FALSE(AttachTo(join).has_value())
        << "products of exact column NDVs still need an uncertainty margin";
}

TEST(AttachRuntimeFilters, PricesTheActualProbeBoundary) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    auto source = j->Left();
    auto filtered = MakeFilter(TestTypes(), source, "(> lk 0)");
    ASSERT_TRUE(filtered.has_value());
    j->MutableLeft() = *filtered;
    source->Stats_ = RowsWithKeyNdv(10'000'000, "lk", 1'000'000);
    (*filtered)->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 1'000'000);
    j->Right()->Stats_ = RowsWithKeyNdv(100'000, "rk", 10'000);

    auto emitted = AttachTo(join);
    ASSERT_TRUE(emitted);
    EXPECT_EQ(emitted->BuildSide, EJoinFilterSide::Right);
    EXPECT_TRUE(source->RuntimeFilterUses.empty());
    ASSERT_EQ((*filtered)->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ((*filtered)->RuntimeFilterUses[0].ProbeKeys,
        (std::vector<std::string>{"lk"}));

    // Forced measurement mode still chooses the deepest safe boundary.
    uint32_t nextId = 1;
    AttachRuntimeFilters(join, nextId, /*force=*/true);
    ASSERT_EQ(source->RuntimeFilterUses.size(), 1u);
    EXPECT_TRUE((*filtered)->RuntimeFilterUses.empty());

    // With equal row estimates, normal planning also chooses the source.
    source->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 1'000'000);
    emitted = AttachTo(join);
    ASSERT_TRUE(emitted);
    ASSERT_EQ(source->RuntimeFilterUses.size(), 1u);
    EXPECT_TRUE((*filtered)->RuntimeFilterUses.empty());
}

TEST(AttachRuntimeFilters, UsesBoundaryNdvForWorkSavedBeforeJoin) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    auto source = j->Left();
    auto filtered = MakeFilter(TestTypes(), source, "(> lk 0)");
    ASSERT_TRUE(filtered.has_value());
    j->MutableLeft() = *filtered;
    (*filtered)->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 100'000);
    j->Right()->Stats_ = RowsWithKeyNdv(100'000, "rk", 10'000);

    // The SQL filter retains many of the same keys. A Bloom probe on every
    // source row costs more than the predicate work it would avoid.
    source->Stats_ = RowsWithKeyNdv(2'500'000, "lk", 100'000);
    ASSERT_TRUE(AttachTo(join));
    EXPECT_TRUE(source->RuntimeFilterUses.empty());
    ASSERT_EQ((*filtered)->RuntimeFilterUses.size(), 1u);

    // When the source has a wider key domain, the runtime filter rejects
    // more rows before the SQL predicate, so the source boundary wins.
    source->Stats_ = RowsWithKeyNdv(2'500'000, "lk", 1'000'000);
    ASSERT_TRUE(AttachTo(join));
    ASSERT_EQ(source->RuntimeFilterUses.size(), 1u);
    EXPECT_TRUE((*filtered)->RuntimeFilterUses.empty());
}

TEST(AttachRuntimeFilters, RowCountCapDoesNotMakeNdvExact) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    j->Left()->Stats_ = RowsWithKeyNdv(100'000, "lk", 1'000'000, true);
    j->Right()->Stats_ = RowsWithKeyNdv(40'000, "rk", 10'000, true);
    EXPECT_FALSE(AttachTo(join))
        << "capping an inherited exact NDV to row count is only an estimate";
}

TEST(AttachRuntimeFilters, StopsAtComputedProjectKey) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    auto source = j->Left();
    auto projected = MakeProject(TestTypes(), source,
        {{"alias_key", "(+ lk 0)"}, {"lv", "lv"}});
    ASSERT_TRUE(projected.has_value());
    j->MutableLeft() = *projected;
    j->MutableKeys()[0].Left = "alias_key";
    source->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 1'000'000);
    (*projected)->Stats_ = RowsWithKeyNdv(
        1'000'000, "alias_key", 1'000'000);
    j->Right()->Stats_ = RowsWithKeyNdv(100'000, "rk", 10'000);

    auto emitted = AttachTo(join);
    ASSERT_TRUE(emitted);
    EXPECT_TRUE(source->RuntimeFilterUses.empty());
    ASSERT_EQ((*projected)->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ((*projected)->RuntimeFilterUses[0].ProbeKeys,
        (std::vector<std::string>{"alias_key"}));
}

TEST(AttachRuntimeFilters, PricesUnionBranchesIndependently) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    auto first = j->Left();
    auto second = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"lk", I64Type()}, {"lv", I64Type()}});
    auto filtered = MakeFilter(TestTypes(), first, "(> lk 0)");
    ASSERT_TRUE(filtered.has_value());
    auto un = NQumir::MakeIntrusive<TUnionAllOperator>(TestTypes(),
        std::vector<TOperatorPtr>{*filtered, second});
    j->MutableLeft() = un;
    first->Stats_ = RowsWithKeyNdv(5'000'000, "lk", 1'000'000);
    (*filtered)->Stats_ = RowsWithKeyNdv(500'000, "lk", 500'000);
    second->Stats_ = RowsWithKeyNdv(500'000, "lk", 500'000);
    un->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 1'000'000);
    j->Right()->Stats_ = RowsWithKeyNdv(100'000, "rk", 10'000);

    auto emitted = AttachTo(join);
    ASSERT_TRUE(emitted);
    EXPECT_TRUE(un->RuntimeFilterUses.empty());
    EXPECT_TRUE(first->RuntimeFilterUses.empty());
    ASSERT_EQ((*filtered)->RuntimeFilterUses.size(), 1u);
    ASSERT_EQ(second->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ((*filtered)->RuntimeFilterUses[0].Id,
        second->RuntimeFilterUses[0].Id);
}

TEST(AttachRuntimeFilters, UnionChoosesEachBranchBySavedWork) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    auto first = j->Left();
    auto second = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"lk", I64Type()}, {"lv", I64Type()}});
    auto filtered = MakeFilter(TestTypes(), first, "(> lk 0)");
    ASSERT_TRUE(filtered.has_value());
    auto un = NQumir::MakeIntrusive<TUnionAllOperator>(TestTypes(),
        std::vector<TOperatorPtr>{*filtered, second});
    j->MutableLeft() = un;
    first->Stats_ = RowsWithKeyNdv(2'500'000, "lk", 1'000'000);
    (*filtered)->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 100'000);
    second->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 100'000);
    un->Stats_ = RowsWithKeyNdv(2'000'000, "lk", 200'000);
    j->Right()->Stats_ = RowsWithKeyNdv(100'000, "rk", 10'000);

    ASSERT_TRUE(AttachTo(join));
    EXPECT_TRUE(un->RuntimeFilterUses.empty());
    EXPECT_TRUE((*filtered)->RuntimeFilterUses.empty());
    ASSERT_EQ(first->RuntimeFilterUses.size(), 1u);
    ASSERT_EQ(second->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(first->RuntimeFilterUses[0].Id, second->RuntimeFilterUses[0].Id);
}

TEST(AttachRuntimeFilters, SharedStageAboveUnionIsCreditedOnce) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    auto first = j->Left();
    auto second = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"lk", I64Type()}, {"lv", I64Type()}});
    auto un = NQumir::MakeIntrusive<TUnionAllOperator>(TestTypes(),
        std::vector<TOperatorPtr>{first, second});
    auto filtered = MakeFilter(TestTypes(), un, "(> lk 0)");
    ASSERT_TRUE(filtered.has_value());
    j->MutableLeft() = *filtered;
    first->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 50'000);
    second->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 50'000);
    un->Stats_ = RowsWithKeyNdv(2'000'000, "lk", 100'000);
    (*filtered)->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 100'000);
    j->Right()->Stats_ = RowsWithKeyNdv(100'000, "rk", 20'000);

    ASSERT_TRUE(AttachTo(join));
    ASSERT_EQ((*filtered)->RuntimeFilterUses.size(), 1u);
    EXPECT_TRUE(un->RuntimeFilterUses.empty());
    EXPECT_TRUE(first->RuntimeFilterUses.empty());
    EXPECT_TRUE(second->RuntimeFilterUses.empty());
}

TEST(AttachRuntimeFilters, LeftOuterFiltersOnlyNullableRightInput) {
    auto join = JoinOfType(EJoinType::Left);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    j->Left()->Stats_ = RowsWithKeyNdv(100'000, "lk", 10'000);
    j->Right()->Stats_ = RowsWithKeyNdv(1'000'000, "rk", 1'000'000);

    auto emitted = AttachTo(join);
    ASSERT_TRUE(emitted);
    EXPECT_EQ(emitted->BuildSide, EJoinFilterSide::Left);
    EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Left);
    EXPECT_TRUE(j->Left()->RuntimeFilterUses.empty());
    ASSERT_EQ(j->Right()->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(j->Right()->RuntimeFilterUses[0].ProbeKeys,
        (std::vector<std::string>{"rk"}));

    // Even forced placement may not reject preserved left rows.
    uint32_t nextId = 1;
    AttachRuntimeFilters(join, nextId, /*force=*/true);
    ASSERT_TRUE(j->RuntimeFilter());
    EXPECT_EQ(j->RuntimeFilter()->BuildSide, EJoinFilterSide::Left);
    EXPECT_TRUE(j->Left()->RuntimeFilterUses.empty());
}

TEST(AttachRuntimeFilters, LeftOuterCrossesAggregateOnGroupKeys) {
    auto join = JoinOfType(EJoinType::Left);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    auto source = j->Right();
    auto grouped = MakeAggregate(TestTypes(), source, {"rk"}, {{"total", "sum", "rv"}});
    ASSERT_TRUE(grouped.has_value());
    j->MutableRight() = *grouped;
    j->Left()->Stats_ = RowsWithKeyNdv(100'000, "lk", 10'000);
    source->Stats_ = RowsWithKeyNdv(10'000'000, "rk", 10'000'000);
    (*grouped)->Stats_ = RowsWithKeyNdv(1'000'000, "rk", 1'000'000);

    ASSERT_TRUE(AttachTo(join));
    ASSERT_EQ(source->RuntimeFilterUses.size(), 1u);
    EXPECT_TRUE((*grouped)->RuntimeFilterUses.empty());

    auto aggregate = NQumir::StaticPointerCast<TAggregateOperator>(*grouped);
    aggregate->MutableGroupingSets() = {{0}};
    ASSERT_TRUE(AttachTo(join));
    EXPECT_TRUE(source->RuntimeFilterUses.empty());
    ASSERT_EQ((*grouped)->RuntimeFilterUses.size(), 1u);
}

struct TLeftJoinChain {
    TOperatorPtr Outer;
    NQumir::TIntrusivePtr<TJoinOperator> First;
    TOperatorPtr Third;
};

TLeftJoinChain MakeLeftJoinChain() {
    auto left = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"lk", I64Type()}, {"lv", I64Type()}});
    auto middle = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"rk", I64Type()}, {"rv", I64Type()}});
    auto third = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"ck", I64Type()}, {"cv", I64Type()}});
    auto first = MakeJoin(TestTypes(), left, middle, {{"lk", "rk"}}, EJoinType::Left);
    EXPECT_TRUE(first.has_value());
    auto outer = MakeJoin(TestTypes(), *first, third, {{"lk", "ck"}}, EJoinType::Left);
    EXPECT_TRUE(outer.has_value());
    left->Stats_ = RowsWithKeyNdv(100'000, "lk", 10'000);
    middle->Stats_ = RowsWithKeyNdv(1'000'000, "rk", 1'000'000);
    (*first)->Stats_ = RowsWithKeyNdv(10'000'000, "lk", 10'000);
    third->Stats_ = RowsWithKeyNdv(1'000'000, "ck", 1'000'000);
    return {.Outer = *outer,
        .First = NQumir::StaticPointerCast<TJoinOperator>(*first),
        .Third = third};
}

TEST(AttachRuntimeFilters, ReusesPreservedLeftKeyAcrossLeftJoins) {
    auto chain = MakeLeftJoinChain();
    uint32_t nextId = 1;
    AttachRuntimeFilters(chain.Outer, nextId);
    ASSERT_TRUE(chain.First->RuntimeFilter());
    EXPECT_FALSE(static_cast<TJoinOperator&>(*chain.Outer).RuntimeFilter());
    ASSERT_EQ(chain.First->Right()->RuntimeFilterUses.size(), 1u);
    ASSERT_EQ(chain.Third->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(chain.First->Right()->RuntimeFilterUses[0].Id,
        chain.Third->RuntimeFilterUses[0].Id);
    EXPECT_EQ(chain.Third->RuntimeFilterUses[0].ProbeKeys,
        (std::vector<std::string>{"ck"}));

    chain.Third->Stats_ = RowsWithKeyNdv(1'000'000, "ck", 100);
    nextId = 100;
    AttachRuntimeFilters(chain.Outer, nextId);
    EXPECT_TRUE(chain.Third->RuntimeFilterUses.empty());
    ASSERT_EQ(chain.First->Right()->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(chain.First->Right()->RuntimeFilterUses[0].Id, 100u);
}

TEST(AttachRuntimeFilters, ReuseFollowsOnlyDirectKeyAliases) {
    for (const auto& expression : {"lk", "(+ lk 0)"}) {
        auto chain = MakeLeftJoinChain();
        auto projected = MakeProject(TestTypes(), chain.First,
            {{"mapped", expression}, {"lv", "lv"}});
        ASSERT_TRUE(projected.has_value());
        (*projected)->Stats_ = RowsWithKeyNdv(10'000'000, "mapped", 10'000);
        static_cast<TJoinOperator&>(*chain.Outer).MutableLeft() = *projected;
        static_cast<TJoinOperator&>(*chain.Outer).MutableKeys()[0].Left =
            "mapped";
        uint32_t nextId = 10;
        AttachRuntimeFilters(chain.Outer, nextId);
        EXPECT_EQ(chain.Third->RuntimeFilterUses.size(),
            expression == std::string("lk") ? 1u : 0u);
    }
}

TEST(AttachRuntimeFilters, ReuseRequiresTheSameKeyAndNullSemantics) {
    for (int variant = 0; variant < 3; ++variant) {
        auto chain = MakeLeftJoinChain();
        auto& outer = static_cast<TJoinOperator&>(*chain.Outer);
        if (variant == 0) {
            outer.MutableKeys()[0].Left = "lv";
        } else if (variant == 1) {
            outer.MutableKeys()[0].NullsEqual = true;
        } else {
            outer.MutableKeys()[0].Left = "rk";
        }
        uint32_t nextId = 1;
        AttachRuntimeFilters(chain.Outer, nextId);
        ASSERT_TRUE(chain.First->RuntimeFilter());
        EXPECT_TRUE(chain.Third->RuntimeFilterUses.empty());
    }
}

TEST(AttachRuntimeFilters, PrefersExistingFilterToBuildingTheSameKeysAgain) {
    auto chain = MakeLeftJoinChain();
    chain.First->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 10'000);
    chain.Third->Stats_ = RowsWithKeyNdv(5'000'000, "ck", 5'000'000);
    uint32_t nextId = 1;
    AttachRuntimeFilters(chain.Outer, nextId);
    ASSERT_TRUE(chain.First->RuntimeFilter());
    EXPECT_FALSE(static_cast<TJoinOperator&>(*chain.Outer).RuntimeFilter());
    ASSERT_EQ(chain.Third->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(chain.Third->RuntimeFilterUses[0].Id,
        chain.First->RuntimeFilter()->Id);
}

TEST(AttachRuntimeFilters, ReuseMapsCompositeKeysInProducerOrder) {
    auto left = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"a", I64Type()}, {"b", I64Type()}});
    auto middle = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"x", I64Type()}, {"y", I64Type()}});
    auto third = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"u", I64Type()}, {"v", I64Type()}});
    auto first = MakeJoin(TestTypes(), left, middle,
        {{"a", "x"}, {"b", "y"}}, EJoinType::Left);
    ASSERT_TRUE(first.has_value());
    auto outer = MakeJoin(TestTypes(), *first, third,
        {{"b", "v"}, {"a", "u"}}, EJoinType::Left);
    ASSERT_TRUE(outer.has_value());
    auto stats = [](uint64_t rows, const std::string& one,
                     const std::string& two, uint64_t ndv) {
        auto result = RowsWithKeyNdv(rows, one, ndv);
        result->ColumnStats[two] =
            RowsWithKeyNdv(rows, two, ndv)->ColumnStats.at(two);
        return result;
    };
    left->Stats_ = stats(100'000, "a", "b", 100);
    middle->Stats_ = stats(1'000'000, "x", "y", 1'000);
    (*first)->Stats_ = stats(10'000'000, "a", "b", 100);
    third->Stats_ = stats(1'000'000, "u", "v", 1'000);
    uint32_t nextId = 1;
    AttachRuntimeFilters(*outer, nextId);
    ASSERT_TRUE(static_cast<TJoinOperator&>(**first).RuntimeFilter());
    ASSERT_EQ(third->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(third->RuntimeFilterUses[0].ProbeKeys,
        (std::vector<std::string>{"u", "v"}));
}

TEST(AttachRuntimeFilters, RejectsUnsafeManualOuterDirection) {
    auto join = JoinOfType(EJoinType::Left);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    j->MutableRuntimeFilter() = TRuntimeFilterSpec{
        .Id = 7, .BuildSide = EJoinFilterSide::Right};
    EXPECT_THROW(PlaceRuntimeFilterConsumers(join), std::logic_error);
}

TEST(AttachRuntimeFilters, RejectsResidualSemiManualFilter) {
    auto left = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"lk", I64Type()}, {"lv", I64Type()}});
    auto right = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"rk", I64Type()}, {"rv", I64Type()}});
    auto join = MakeJoin(TestTypes(), left, right, {{"lk", "rk"}},
        EJoinType::LeftSemi, "(> rv 0)");
    ASSERT_TRUE(join.has_value());
    static_cast<TJoinOperator&>(**join).MutableRuntimeFilter() =
        TRuntimeFilterSpec{.Id = 7, .BuildSide = EJoinFilterSide::Right};
    EXPECT_THROW(PlaceRuntimeFilterConsumers(*join), std::logic_error);
}

TEST(AttachRuntimeFilters, ClearsOrphanConsumerBindings) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto& j = static_cast<TJoinOperator&>(*join);
    j.Left()->Stats_ = RowsWithKeyNdv(1'000'000, "lk", 1'000'000);
    j.Right()->Stats_ = RowsWithKeyNdv(100'000, "rk", 10'000);
    j.Left()->RuntimeFilterUses.push_back(
        {.Id = 999, .ProbeKeys = {"lk"}});
    uint32_t nextId = 1;
    AttachRuntimeFilters(join, nextId);
    ASSERT_TRUE(j.RuntimeFilter());
    ASSERT_EQ(j.Left()->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(j.Left()->RuntimeFilterUses[0].Id, j.RuntimeFilter()->Id);

    j.Left()->RuntimeFilterUses.push_back(
        {.Id = 999, .ProbeKeys = {"lk"}});
    nextId = 1;
    AttachRuntimeFilters(join, nextId);
    ASSERT_EQ(j.Left()->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(j.Left()->RuntimeFilterUses[0].Id, j.RuntimeFilter()->Id);
}

TEST(AttachRuntimeFilters, SkipsUncappedUnknownAndUnsupportedJoins) {
    auto inner = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(inner);
    auto* j = static_cast<TJoinOperator*>(inner.Get());

    j->Left()->Stats_ = RowsWithKeyNdv(40000, "lk", 40000);
    j->Right()->Stats_ = RowsWithKeyNdv(40000, "rk", 40000);
    EXPECT_FALSE(AttachTo(inner).has_value()) << "balanced";

    j->Left()->Stats_ = RowsWithKeyNdv(100000000, "lk", 100000000);
    j->Right()->Stats_ = RowsWithKeyNdv(20000000, "rk", 20000000);
    EXPECT_FALSE(AttachTo(inner).has_value()) << "over the build row cap";

    j->Left()->Stats_ = Rows(40000);
    j->Right()->Stats_ = RowsWithKeyNdv(40000, "rk", 100);
    EXPECT_FALSE(AttachTo(inner).has_value()) << "no ndv";

    j->Left()->Stats_ = RowsWithKeyNdv(40000, "lk", 40000);
    j->Right()->Stats_ = nullptr;
    EXPECT_FALSE(AttachTo(inner).has_value()) << "no stats";

    for (auto type : {EJoinType::LeftAnti, EJoinType::Left, EJoinType::Full}) {
        auto join = JoinOfType(type);
        ASSERT_TRUE(join) << JoinTypeName(type);
        auto* other = static_cast<TJoinOperator*>(join.Get());
        other->Left()->Stats_ = RowsWithKeyNdv(40000, "lk", 40000);
        other->Right()->Stats_ = RowsWithKeyNdv(40000, "rk", 100);
        EXPECT_FALSE(AttachTo(join).has_value()) << JoinTypeName(type);
    }
}

TEST(AttachRuntimeFilters, AdmitsLargeFilteredBuilds) {
    auto join = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    j->Left()->Stats_ = RowsWithKeyNdv(80000000, "lk", 80000000);
    j->Right()->Stats_ = RowsWithKeyNdv(30000000, "rk", 30000000);
    EXPECT_FALSE(AttachTo(join).has_value());

    auto filtered = MakeFilter(TestTypes(), j->Right(), "(> rk 0)");
    ASSERT_TRUE(filtered.has_value());
    j->MutableRight() = *filtered;
    j->Right()->Stats_ = RowsWithKeyNdv(30000000, "rk", 30000000);
    auto emitted = AttachTo(join);
    ASSERT_TRUE(emitted.has_value());
    EXPECT_EQ(emitted->BuildSide, EJoinFilterSide::Right);

    j->Left()->Stats_ = Rows(40000000);
    EXPECT_FALSE(AttachTo(join).has_value())
        << "a nearly balanced join still pays the build barrier";

    j->Left()->Stats_ = Rows(500000);
    j->Right()->Stats_ = Rows(100000);
    EXPECT_FALSE(AttachTo(join).has_value())
        << "small probe inputs should use the NDV cost path";
}

TEST(AttachRuntimeFilters, RuntimeFilteredBuildChainsAnotherFilter) {
    auto inner = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(inner);
    auto* j = static_cast<TJoinOperator*>(inner.Get());
    j->Left()->Stats_ = RowsWithKeyNdv(80000000, "lk", 80000000);
    j->Right()->Stats_ = RowsWithKeyNdv(30000000, "rk", 30000000);
    inner->Stats_ = RowsWithKeyNdv(30000000, "rk", 30000000);

    // An enclosing join filters the inner build side through rk.
    auto dim = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"dk", I64Type()}});
    auto filteredDim = MakeFilter(TestTypes(), dim, "(> dk 0)");
    ASSERT_TRUE(filteredDim.has_value());
    auto outer = MakeJoin(TestTypes(), inner, *filteredDim, {{"rk", "dk"}}, EJoinType::LeftSemi);
    ASSERT_TRUE(outer.has_value());
    dim->Stats_ = RowsWithKeyNdv(1000, "dk", 1000, true);
    (*filteredDim)->Stats_ = RowsWithKeyNdv(10, "dk", 10, true);

    uint32_t nextId = 1;
    AttachRuntimeFilters(*outer, nextId);
    ASSERT_FALSE(j->Right()->RuntimeFilterUses.empty())
        << "the selective dimension filters the inner build";
    ASSERT_TRUE(j->RuntimeFilter().has_value());
    EXPECT_EQ(j->RuntimeFilter()->BuildSide, EJoinFilterSide::Right);
    EXPECT_FALSE(j->Left()->RuntimeFilterUses.empty());
}

// g tests the filter of the outer join, which its statistics ignore. The estimate
// of that filter decides whether g publishes one to the scans below the aggregates.
TEST(AttachRuntimeFilters, ChainedFilterReachesTheScansBelowAggregates) {
    enum class EShape { One, TwoInARow, UnionAll };
    for (const auto shape : {EShape::One, EShape::TwoInARow, EShape::UnionAll}) {
        for (const uint64_t dimRows : {1'000u, 50'000u}) {
            SCOPED_TRACE(std::to_string(static_cast<int>(shape)) + " " + std::to_string(dimRows));
            std::vector<NQumir::TIntrusivePtr<TFakeSource>> scans;
            auto grouped = [&]() -> TOperatorPtr {
                auto scan = NQumir::MakeIntrusive<TFakeSource>(
                    std::vector<std::pair<std::string, TTypePtr>>{
                        {"tk", I64Type()}, {"tv", I64Type()}});
                scan->Stats_ = RowsWithKeyNdv(100'000'000, "tk", 100'000, true);
                scans.push_back(scan);
                auto aggregate = MakeAggregate(TestTypes(), scan, {"tk"}, {{"tv", "sum", "tv"}});
                EXPECT_TRUE(aggregate.has_value());
                (*aggregate)->Stats_ = RowsWithKeyNdv(100'000, "tk", 100'000, true);
                return *aggregate;
            };
            TOperatorPtr probe = grouped();
            if (shape == EShape::TwoInARow) {
                auto second = MakeAggregate(TestTypes(), probe, {"tk"}, {{"tv", "sum", "tv"}});
                ASSERT_TRUE(second.has_value());
                probe = *second;
            } else if (shape == EShape::UnionAll) {
                probe = NQumir::MakeIntrusive<TUnionAllOperator>(TestTypes(),
                    std::vector<TOperatorPtr>{probe, grouped()});
            }
            probe->Stats_ = RowsWithKeyNdv(100'000, "tk", 100'000, true);

            auto g = NQumir::MakeIntrusive<TFakeSource>(
                std::vector<std::pair<std::string, TTypePtr>>{{"gk", I64Type()}});
            g->Stats_ = RowsWithKeyNdv(100'000, "gk", 100'000, true);
            auto inner = MakeJoin(TestTypes(), g, probe, {{"gk", "tk"}}, EJoinType::Inner);
            ASSERT_TRUE(inner.has_value());
            (*inner)->Stats_ = RowsWithKeyNdv(100'000, "gk", 100'000, true);

            auto dim = NQumir::MakeIntrusive<TFakeSource>(
                std::vector<std::pair<std::string, TTypePtr>>{{"dk", I64Type()}});
            dim->Stats_ = RowsWithKeyNdv(100'000, "dk", 100'000, true);
            auto filteredDim = MakeFilter(TestTypes(), dim, "(> dk 0)");
            ASSERT_TRUE(filteredDim.has_value());
            (*filteredDim)->Stats_ = RowsWithKeyNdv(dimRows, "dk", dimRows, true);
            auto outer = MakeJoin(TestTypes(), *inner, *filteredDim, {{"gk", "dk"}}, EJoinType::Inner);
            ASSERT_TRUE(outer.has_value());

            uint32_t nextId = 1;
            AttachRuntimeFilters(*outer, nextId);
            ASSERT_EQ(g->RuntimeFilterUses.size(), 1u);
            for (const auto& scan : scans) {
                EXPECT_EQ(scan->RuntimeFilterUses.size(), dimRows == 1'000 ? 1u : 0u);
            }
        }
    }
}

// The filter that g tests keeps 0.7 of its keys with the margin of an inexact
// estimate. Taking 0.7 of an exact NDV as inexact would add the margin again and
// make g a weaker build than it is without the filter.
TEST(AttachRuntimeFilters, FilterOnTheBuildNeverWeakensItsEstimate) {
    auto scan = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"tk", I64Type()}, {"tv", I64Type()}});
    scan->Stats_ = RowsWithKeyNdv(100'000'000, "tk", 1'000'000, true);
    auto grouped = MakeAggregate(TestTypes(), scan, {"tk"}, {{"tv", "sum", "tv"}});
    ASSERT_TRUE(grouped.has_value());
    (*grouped)->Stats_ = RowsWithKeyNdv(1'000'000, "tk", 1'000'000, true);
    auto g = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"gk", I64Type()}});
    g->Stats_ = RowsWithKeyNdv(200'000, "gk", 200'000, true);
    auto inner = MakeJoin(TestTypes(), g, *grouped, {{"gk", "tk"}}, EJoinType::Inner);
    ASSERT_TRUE(inner.has_value());
    (*inner)->Stats_ = RowsWithKeyNdv(200'000, "gk", 200'000, true);

    auto dim = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"dk", I64Type()}});
    dim->Stats_ = RowsWithKeyNdv(1'000'000, "dk", 1'000'000, true);
    auto filteredDim = MakeFilter(TestTypes(), dim, "(> dk 0)");
    ASSERT_TRUE(filteredDim.has_value());
    (*filteredDim)->Stats_ = RowsWithKeyNdv(70'000, "dk", 70'000);
    auto outer = MakeJoin(TestTypes(), *inner, *filteredDim, {{"gk", "dk"}}, EJoinType::Inner);
    ASSERT_TRUE(outer.has_value());

    uint32_t nextId = 1;
    AttachRuntimeFilters(*outer, nextId);
    ASSERT_EQ(g->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(scan->RuntimeFilterUses.size(), 1u);
}

// The scan of t tests the filter of the outer join. g keeps the same tenth of
// the rows that are left as of all rows, so its own filter still goes to the scan.
TEST(AttachRuntimeFilters, FilterOnTheProbeKeepsTheFilterOfItsJoin) {
    auto scan = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"tk", I64Type()}, {"tv", I64Type()}});
    scan->Stats_ = RowsWithKeyNdv(100'000'000, "tk", 1'000'000, true);
    auto g = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"gk", I64Type()}});
    g->Stats_ = RowsWithKeyNdv(100'000, "gk", 100'000, true);
    auto inner = MakeJoin(TestTypes(), g, scan, {{"gk", "tk"}}, EJoinType::Inner);
    ASSERT_TRUE(inner.has_value());
    (*inner)->Stats_ = RowsWithKeyNdv(10'000'000, "tk", 100'000, true);
    auto grouped = MakeAggregate(TestTypes(), *inner, {"tk"}, {{"tv", "sum", "tv"}});
    ASSERT_TRUE(grouped.has_value());
    (*grouped)->Stats_ = RowsWithKeyNdv(100'000, "tk", 100'000, true);

    auto dim = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"dk", I64Type()}});
    dim->Stats_ = RowsWithKeyNdv(1'000'000, "dk", 1'000'000, true);
    auto filteredDim = MakeFilter(TestTypes(), dim, "(> dk 0)");
    ASSERT_TRUE(filteredDim.has_value());
    (*filteredDim)->Stats_ = RowsWithKeyNdv(5'000, "dk", 5'000, true);
    auto outer = MakeJoin(TestTypes(), *grouped, *filteredDim, {{"tk", "dk"}}, EJoinType::Inner);
    ASSERT_TRUE(outer.has_value());

    uint32_t nextId = 1;
    AttachRuntimeFilters(*outer, nextId);
    EXPECT_EQ(scan->RuntimeFilterUses.size(), 2u);
}

// The statistics of the inner join already count its filter on g, so the LEFT
// JOINs above compare their own filters with a shared one as if g tested none.
TEST(AttachRuntimeFilters, LeftJoinsAboveAFilteredJoinShareOneFilter) {
    auto g = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"gk", I64Type()}});
    g->Stats_ = RowsWithKeyNdv(900'000, "gk", 900'000, true);
    auto dim = NQumir::MakeIntrusive<TFakeSource>(
        std::vector<std::pair<std::string, TTypePtr>>{{"dk", I64Type()}});
    dim->Stats_ = RowsWithKeyNdv(1'000'000, "dk", 1'000'000, true);
    auto filteredDim = MakeFilter(TestTypes(), dim, "(> dk 0)");
    ASSERT_TRUE(filteredDim.has_value());
    (*filteredDim)->Stats_ = RowsWithKeyNdv(50'000, "dk", 50'000, true);
    auto inner = MakeJoin(TestTypes(), g, *filteredDim, {{"gk", "dk"}}, EJoinType::Inner);
    ASSERT_TRUE(inner.has_value());
    (*inner)->Stats_ = RowsWithKeyNdv(45'000, "gk", 45'000, true);

    TOperatorPtr star = *inner;
    std::vector<NQumir::TIntrusivePtr<TFakeSource>> scans;
    for (const std::string key : {"ak", "bk", "ck"}) {
        auto scan = NQumir::MakeIntrusive<TFakeSource>(
            std::vector<std::pair<std::string, TTypePtr>>{{key, I64Type()}});
        scan->Stats_ = RowsWithKeyNdv(1'000'000, key, 1'000'000, true);
        auto join = MakeJoin(TestTypes(), star, scan, {{"gk", key}}, EJoinType::Left);
        ASSERT_TRUE(join.has_value());
        (*join)->Stats_ = RowsWithKeyNdv(45'000, "gk", 45'000, true);
        star = *join;
        scans.push_back(scan);
    }

    uint32_t nextId = 1;
    AttachRuntimeFilters(star, nextId);
    for (const auto& scan : scans) {
        ASSERT_EQ(scan->RuntimeFilterUses.size(), 1u);
        EXPECT_EQ(scan->RuntimeFilterUses[0].Id, scans[0]->RuntimeFilterUses[0].Id);
    }
}

TEST(AttachRuntimeFilters, FilterBelowABuildJoinCountsWhenItDropsRows) {
    struct TCase { EJoinType Type; bool Left; bool Right; };
    for (const auto& [type, left, right] : {
            TCase{EJoinType::Inner, true, true}, TCase{EJoinType::LeftSemi, true, true},
            TCase{EJoinType::Left, true, false}, TCase{EJoinType::LeftAnti, true, false},
            TCase{EJoinType::Right, false, true}, TCase{EJoinType::Full, false, false}}) {
        for (const bool filterLeft : {true, false}) {
            SCOPED_TRACE(std::string(JoinTypeName(type)) + (filterLeft ? " left" : " right"));
            auto build = JoinOfType(type);
            ASSERT_TRUE(build);
            auto* j = static_cast<TJoinOperator*>(build.Get());
            auto& input = filterLeft ? j->MutableLeft() : j->MutableRight();
            auto filtered = MakeFilter(TestTypes(), input, filterLeft ? "(> lk 0)" : "(> rk 0)");
            ASSERT_TRUE(filtered.has_value());
            input = *filtered;
            build->Stats_ = Rows(75000000);

            auto probe = NQumir::MakeIntrusive<TFakeSource>(
                std::vector<std::pair<std::string, TTypePtr>>{{"pk", I64Type()}});
            probe->Stats_ = Rows(150000000);
            auto join = MakeJoin(TestTypes(), probe, build, {{"pk", "lk"}}, EJoinType::Inner);
            ASSERT_TRUE(join.has_value());
            EXPECT_EQ(AttachTo(*join).has_value(), filterLeft ? left : right);
        }
    }
}

TEST(AttachRuntimeFilters, FilteredBuildCanCompensateForUnknownNdv) {
    auto join = JoinOfType(EJoinType::LeftSemi);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    j->Left()->Stats_ = Rows(150000000);
    auto filtered = MakeFilter(TestTypes(), j->Right(), "(> rk 0)");
    ASSERT_TRUE(filtered.has_value());
    j->MutableRight() = *filtered;
    j->Right()->Stats_ = Rows(75000000);
    auto emitted = AttachTo(join);
    ASSERT_TRUE(emitted.has_value());
    EXPECT_EQ(emitted->BuildSide, EJoinFilterSide::Right);
}

TEST(AttachRuntimeFilters, EquiSemiPublishesFromEitherSide) {
    auto join = JoinOfType(EJoinType::LeftSemi);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());

    j->Left()->Stats_ = RowsWithKeyNdv(400000, "lk", 400000);
    j->Right()->Stats_ = RowsWithKeyNdv(40000, "rk", 10000);
    auto emitted = AttachTo(join);
    ASSERT_TRUE(emitted.has_value());
    EXPECT_EQ(emitted->BuildSide, EJoinFilterSide::Right);

    j->Left()->Stats_ = RowsWithKeyNdv(40000, "lk", 10000);
    j->Right()->Stats_ = RowsWithKeyNdv(400000, "rk", 400000);
    emitted = AttachTo(join);
    ASSERT_TRUE(emitted.has_value());
    EXPECT_EQ(emitted->BuildSide, EJoinFilterSide::Left);
    EXPECT_TRUE(j->Left()->RuntimeFilterUses.empty());
    ASSERT_EQ(j->Right()->RuntimeFilterUses.size(), 1u);
    EXPECT_EQ(j->Right()->RuntimeFilterUses[0].ProbeKeys,
        (std::vector<std::string>{"rk"}));
}

TEST(AttachRuntimeFilters, ResidualSemiAndAntiPublishOnlyFromLeft) {
    for (auto type : {EJoinType::LeftSemi, EJoinType::LeftAnti}) {
        SCOPED_TRACE(JoinTypeName(type));
        auto join = JoinOfType(type);
        ASSERT_TRUE(join);
        auto* j = static_cast<TJoinOperator*>(join.Get());
        j->MutableFilter() = NQumir::MakeIntrusive<TBinaryExpr>(
            NQumir::TLocation{}, TOperator("!="),
            NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "lv"),
            NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "rv"));

        j->Left()->Stats_ = RowsWithKeyNdv(400000, "lk", 400000);
        j->Right()->Stats_ = RowsWithKeyNdv(40000, "rk", 10000);
        EXPECT_FALSE(AttachTo(join).has_value());

        j->Left()->Stats_ = RowsWithKeyNdv(40000, "lk", 10000);
        j->Right()->Stats_ = RowsWithKeyNdv(400000, "rk", 400000);
        const auto emitted = AttachTo(join);
        ASSERT_TRUE(emitted.has_value());
        EXPECT_EQ(emitted->BuildSide, EJoinFilterSide::Left);
        EXPECT_TRUE(j->Left()->RuntimeFilterUses.empty());
        ASSERT_EQ(j->Right()->RuntimeFilterUses.size(), 1u);
        EXPECT_EQ(j->Right()->RuntimeFilterUses[0].Id, emitted->Id);
    }
}

TEST(AttachRuntimeFilters, IdsComeFromTheCallersAllocator) {
    auto first = JoinOfType(EJoinType::Inner);
    auto second = JoinOfType(EJoinType::Inner);
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    for (auto* j : {static_cast<TJoinOperator*>(first.Get()),
                    static_cast<TJoinOperator*>(second.Get())}) {
        j->Left()->Stats_ = RowsWithKeyNdv(400000, "lk", 400000);
        j->Right()->Stats_ = RowsWithKeyNdv(40000, "rk", 10000);
    }

    uint32_t nextId = 1;
    AttachRuntimeFilters(first, nextId);
    AttachRuntimeFilters(second, nextId);
    EXPECT_EQ(static_cast<TJoinOperator*>(first.Get())->RuntimeFilter()->Id, 1u);
    EXPECT_EQ(static_cast<TJoinOperator*>(second.Get())->RuntimeFilter()->Id, 2u);
}

class SemiAntiOrientation : public testing::TestWithParam<EJoinType> {};

INSTANTIATE_TEST_SUITE_P(
    Types,
    SemiAntiOrientation,
    testing::Values(EJoinType::LeftSemi, EJoinType::LeftAnti),
    [](const testing::TestParamInfo<EJoinType>& info) {
        return info.param == EJoinType::LeftAnti ? "Anti" : "Semi";
    });

// Building the right keys, building the left rows and the symmetric path give
// the same rows on either table: a left key matched by two right rows comes
// out once, and each left duplicate of a matched key comes out.
TEST_P(SemiAntiOrientation, BuildRightMatchesBuildLeft) {
    for (const auto& plan : SemiAntiPlans) {
        SCOPED_TRACE(SemiAntiPlanName(plan));
        EXPECT_EQ(RunSemiAnti(GetParam(), plan), ExpectedSemiAnti(GetParam()));
    }
}

// A NULL key matches nothing: SEMI drops the left rows with one, ANTI keeps
// them, NOT EXISTS style, whichever side is built.
TEST_P(SemiAntiOrientation, NullKeysNeverMatchInEitherOrientation) {
    const std::vector<TOut2> expected = GetParam() == EJoinType::LeftAnti
        ? std::vector<TOut2>{{0, 20}, {0, 40}}
        : std::vector<TOut2>{{1, 10}, {1, 30}};
    for (const auto& plan : SemiAntiPlans) {
        SCOPED_TRACE(SemiAntiPlanName(plan));
        EXPECT_EQ(RunSemiAnti(GetParam(), plan, true), expected);
    }
}

TEST_P(SemiAntiOrientation, NullEqualKeysMatchInEitherOrientation) {
    const std::vector<TOut2> expected = GetParam() == EJoinType::LeftSemi
        ? std::vector<TOut2>{{0, 20}, {0, 40}, {1, 10}, {1, 30}}
        : std::vector<TOut2>{};
    for (const auto& plan : SemiAntiPlans) {
        SCOPED_TRACE(SemiAntiPlanName(plan));
        EXPECT_EQ(RunSemiAnti(GetParam(), plan, true, true), expected);
    }
}

// A residual decides each pair: a left build row is marked only by a right row
// the residual accepts, and a left probe row matches only such a right build
// row, so a left row whose key matches only rejected pairs is unmatched. The
// second right batch matches key 1 again, which a marked row must survive
// without a second output row.
TEST_P(SemiAntiOrientation, ResidualDecidesEachPair) {
    const auto type = GetParam();
    auto leftType = KeyValSchema("lk", "lv");
    auto rightType = KeyValSchema("rk", "rv");
    auto residual = NQumir::MakeIntrusive<TBinaryExpr>(
        NQumir::TLocation{}, "!="_op,
        NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "lv"),
        NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "rv"));
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
        static_cast<const TStructType&>(*leftType),
        static_cast<const TStructType&>(*rightType),
        {{"lk", "rk"}}, type, residual);
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    // (1, 10) is rejected by right row (1, 10) and accepted by (1, 30); (2, 30)
    // meets only (2, 30); (3, 40) has no key match.
    const std::vector<TOut2> expected = type == EJoinType::LeftSemi
        ? std::vector<TOut2>{{1, 10}, {1, 20}}
        : std::vector<TOut2>{{2, 30}, {3, 40}};

    const std::array<TSemiAntiPlan, 3> plans = {{
        {EJoinBuildSide::Left},
        {EJoinBuildSide::Left, true},
        {EJoinBuildSide::Right, true},
    }};
    for (const auto& plan : plans) {
        SCOPED_TRACE(SemiAntiPlanName(plan));
        std::vector<int64_t> lk = {1, 1, 2, 3}, lv = {10, 20, 30, 40};
        std::vector<int64_t> rk0 = {1, 2}, rv0 = {10, 30};
        std::vector<int64_t> rk1 = {1, 1, 4}, rv1 = {30, 30, 0};
        std::vector<TColumn> lcols, rcols0, rcols1;
        std::deque<TRowSet> leftBatches = {KeyValBatch(lk.data(), lv.data(), 4, lcols)};
        std::deque<TRowSet> rightBatches = {
            KeyValBatch(rk0.data(), rv0.data(), 2, rcols0),
            KeyValBatch(rk1.data(), rv1.data(), 3, rcols1),
        };
        auto fetch = [](std::deque<TRowSet>& batches) {
            return [&batches](TRowSet& rowSet) {
                if (batches.empty()) {
                    return EFetchResult::FINISHED;
                }
                rowSet = batches.front();
                batches.pop_front();
                return EFetchResult::OK;
            };
        };
        TFetch left = fetch(leftBatches);
        TFetch right = fetch(rightBatches);
        const auto stage = plan.RowTable ? RowJoinStage(compiler, spec, plan.BuildSide, /*probeHoldBytes=*/0)
                                         : JoinStage(compiler.CompileJoin(spec), type, plan.BuildSide);
        auto outputs = RunStage(stage.Slot, stage.Words, left, right);
        std::vector<TOut2> got;
        for (auto& out : outputs) {
            const auto* c0 = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
            const auto* c1 = reinterpret_cast<const int64_t*>(out.Columns[1].Data);
            for (int64_t i = 0; i < out.RowCount; ++i) {
                got.push_back({c0[i], c1[i]});
            }
            Release(&out);
        }
        std::sort(got.begin(), got.end());
        EXPECT_EQ(got, expected);
    }
}

// Every join type has the same three options: build the left input, build the
// right one, or run symmetric. On the row join table SEMI/ANTI builds its
// smaller input at any ratio, the right one on a tie, which it stores as keys
// alone; on the symmetric table it builds the side estimated
// JoinAsymmetryRatio times smaller, like an inner join.
TEST(ChooseJoinBuildSide, SemiAntiBuildsTheSmallerSide) {
    const uint64_t small = 1000;
    const uint64_t big = static_cast<uint64_t>(std::ceil(small * JoinAsymmetryRatio)) + 1;

    for (auto type : {EJoinType::LeftSemi, EJoinType::LeftAnti}) {
        SCOPED_TRACE(JoinTypeName(type));
        auto join = JoinOfType(type);
        ASSERT_TRUE(join);
        auto* j = static_cast<TJoinOperator*>(join.Get());

        for (auto table : {DefaultTable, SymmetricTable}) {
            j->Left()->Stats_ = Rows(big);
            j->Right()->Stats_ = Rows(small);
            EXPECT_EQ(ChooseJoinBuildSide(*j, table), EJoinBuildSide::Right);

            j->Left()->Stats_ = Rows(small);
            j->Right()->Stats_ = Rows(big);
            EXPECT_EQ(ChooseJoinBuildSide(*j, table), EJoinBuildSide::Left);
        }

        j->Left()->Stats_ = Rows(small);
        j->Right()->Stats_ = Rows(small * 2);
        EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Left);
        EXPECT_EQ(ChooseJoinBuildSide(*j, SymmetricTable), EJoinBuildSide::Auto);

        j->Left()->Stats_ = Rows(small * 2 - 1);
        j->Right()->Stats_ = Rows(small * 2);
        EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Left);
        j->Left()->Stats_ = Rows(small * 2);
        EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Right);

        j->Right()->Stats_ = nullptr;
        EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Auto);
    }
}

// The row join table runs a residual on either build side, so a residual
// SEMI/ANTI builds its smaller side there. The key-only right table of the
// symmetric one discards the right rows a residual reads, so there it builds
// its preserved left side whatever the estimates, as both tables do without
// estimates.
TEST(ChooseJoinBuildSide, SemiAntiWithResidual) {
    for (auto type : {EJoinType::LeftSemi, EJoinType::LeftAnti}) {
        SCOPED_TRACE(JoinTypeName(type));
        auto join = JoinOfType(type);
        ASSERT_TRUE(join);
        auto* j = static_cast<TJoinOperator*>(join.Get());
        j->Left()->Stats_ = Rows(1000000);
        j->Right()->Stats_ = Rows(1);
        j->MutableFilter() = NQumir::MakeIntrusive<TBinaryExpr>(
            NQumir::TLocation{}, "!="_op,
            NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "lv"),
            NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "rv"));
        EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Right);
        EXPECT_EQ(ChooseJoinBuildSide(*j, SymmetricTable), EJoinBuildSide::Left);
        j->Left()->Stats_ = nullptr;
        EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Left);
        EXPECT_EQ(ChooseJoinBuildSide(*j, SymmetricTable), EJoinBuildSide::Left);
    }
}

// Decision reads JoinAsymmetryRatio so it tracks the constant rather than a
// hardcoded ratio: size the larger side just past the threshold.
TEST(ChooseJoinBuildSide, PicksSmallerSideWhenRatioMet) {
    const uint64_t small = 1000;
    const uint64_t big = static_cast<uint64_t>(std::ceil(small * JoinAsymmetryRatio)) + 1;

    auto join = InnerJoin();
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());

    j->Left()->Stats_ = Rows(big);
    j->Right()->Stats_ = Rows(small);
    EXPECT_EQ(ChooseJoinBuildSide(*j, SymmetricTable), EJoinBuildSide::Right);

    j->Left()->Stats_ = Rows(small);
    j->Right()->Stats_ = Rows(big);
    EXPECT_EQ(ChooseJoinBuildSide(*j, SymmetricTable), EJoinBuildSide::Left);
}

// An outer join builds its smaller input: the preserved one with matched
// marks, or the null-supplying one that pads unmatched stream rows. The general
// path stores both inputs, so neither side needs a size margin.
TEST(ChooseJoinBuildSide, OuterBuildsTheSmallerSide) {
    for (auto type : {EJoinType::Left, EJoinType::Right}) {
        SCOPED_TRACE(JoinTypeName(type));
        auto join = JoinOfType(type);
        ASSERT_TRUE(join);
        auto* j = static_cast<TJoinOperator*>(join.Get());
        const bool isLeft = type == EJoinType::Left;
        const auto& preserved = isLeft ? j->Left() : j->Right();
        const auto& other = isLeft ? j->Right() : j->Left();
        const auto preservedSide =
            isLeft ? EJoinBuildSide::Left : EJoinBuildSide::Right;
        const auto otherSide =
            isLeft ? EJoinBuildSide::Right : EJoinBuildSide::Left;

        preserved->Stats_ = Rows(1000);
        other->Stats_ = Rows(1000);
        EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), preservedSide);

        other->Stats_ = Rows(999);
        EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), otherSide)
            << "the null-supplying side is smaller";

        other->Stats_ = nullptr;
        EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Auto);
    }

    auto full = JoinOfType(EJoinType::Full);
    ASSERT_TRUE(full);
    auto* f = static_cast<TJoinOperator*>(full.Get());
    f->Left()->Stats_ = Rows(1);
    f->Right()->Stats_ = Rows(1000);
    EXPECT_EQ(ChooseJoinBuildSide(*f, DefaultTable), EJoinBuildSide::Auto);
}

// The general path finds unmatched rows by key alone, so on the symmetric
// table a residual predicate needs the preserved build side whatever the sizes
// are. The row join table runs the residual for its null-supplying build side,
// so there the smaller side is built, and the preserved one without estimates.
TEST(ChooseJoinBuildSide, OuterWithResidual) {
    for (auto type : {EJoinType::Left, EJoinType::Right}) {
        SCOPED_TRACE(JoinTypeName(type));
        auto join = JoinOfType(type);
        ASSERT_TRUE(join);
        auto* j = static_cast<TJoinOperator*>(join.Get());
        const bool isLeft = type == EJoinType::Left;
        const auto preservedSide = isLeft ? EJoinBuildSide::Left : EJoinBuildSide::Right;
        const auto otherSide = isLeft ? EJoinBuildSide::Right : EJoinBuildSide::Left;
        (isLeft ? j->Left() : j->Right())->Stats_ = Rows(1000);
        (isLeft ? j->Right() : j->Left())->Stats_ = Rows(10);
        j->MutableFilter() = NQumir::MakeIntrusive<TBinaryExpr>(
            NQumir::TLocation{}, "<"_op,
            NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "lv"),
            NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "rv"));
        EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), otherSide);
        EXPECT_EQ(ChooseJoinBuildSide(*j, SymmetricTable), preservedSide);

        (isLeft ? j->Left() : j->Right())->Stats_ = nullptr;
        EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), preservedSide);
        EXPECT_EQ(ChooseJoinBuildSide(*j, SymmetricTable), preservedSide);
    }
}

// A runtime filter already makes the probe input wait for the preserved side,
// so streaming costs no extra wait whatever the sizes are.
TEST(ChooseJoinBuildSide, OuterWithRuntimeFilterBuildsItsProducerSide) {
    auto join = JoinOfType(EJoinType::Left);
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());
    j->Left()->Stats_ = Rows(1000);
    j->Right()->Stats_ = Rows(10);
    ASSERT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Right);

    j->MutableRuntimeFilter() = TRuntimeFilterSpec{
        .Id = 7, .BuildSide = EJoinFilterSide::Left};
    EXPECT_EQ(ChooseJoinBuildSide(*j, DefaultTable), EJoinBuildSide::Left);
}

TEST(ChooseJoinBuildSide, AutoWhenBalancedOrStatsMissing) {
    auto join = InnerJoin();
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());

    // Equal sizes: ratio (>1) is never met.
    j->Left()->Stats_ = Rows(1000);
    j->Right()->Stats_ = Rows(1000);
    EXPECT_EQ(ChooseJoinBuildSide(*j, SymmetricTable), EJoinBuildSide::Auto);

    // Missing stats fall back to the adaptive symmetric path.
    j->Right()->Stats_ = nullptr;
    EXPECT_EQ(ChooseJoinBuildSide(*j, SymmetricTable), EJoinBuildSide::Auto);
}

// The row join table needs a fixed build side, so an inner equi-join on it
// builds its smaller input at any ratio, with a residual too. Missing
// estimates keep the adaptive build-up.
TEST(ChooseJoinBuildSide, RowTableBuildsTheSmallerSideAtAnyRatio) {
    const auto row = NScheduler::EJoinTableKind::Row;
    auto join = InnerJoin();
    ASSERT_TRUE(join);
    auto* j = static_cast<TJoinOperator*>(join.Get());

    j->Left()->Stats_ = Rows(1200);
    j->Right()->Stats_ = Rows(1000);
    EXPECT_EQ(ChooseJoinBuildSide(*j, row), EJoinBuildSide::Right);
    EXPECT_EQ(ChooseJoinBuildSide(*j, SymmetricTable), EJoinBuildSide::Auto)
        << "the symmetric table keeps its ratio";

    j->Left()->Stats_ = Rows(999);
    EXPECT_EQ(ChooseJoinBuildSide(*j, row), EJoinBuildSide::Left);

    j->Left()->Stats_ = Rows(1000);
    EXPECT_EQ(ChooseJoinBuildSide(*j, row), EJoinBuildSide::Right);

    j->Right()->Stats_ = nullptr;
    EXPECT_EQ(ChooseJoinBuildSide(*j, row), EJoinBuildSide::Auto);

    j->Right()->Stats_ = Rows(1200);
    j->MutableFilter() = NQumir::MakeIntrusive<TBinaryExpr>(
        NQumir::TLocation{}, "<"_op,
        NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "lv"),
        NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "rv"));
    EXPECT_EQ(ChooseJoinBuildSide(*j, row), EJoinBuildSide::Left);
}

namespace {

// One input row of a join side: a nullable key and a payload.
struct TKeyVal {
    std::optional<int64_t> Key;
    int64_t Val = 0;
};

using TSideRows = std::vector<std::vector<TKeyVal>>;

// One output row of a LEFT/RIGHT join; a NULL column reads as nullopt.
struct TOuterRow {
    std::optional<int64_t> Lk, Lv, Rk, Rv;
    auto operator<=>(const TOuterRow&) const = default;
};

std::vector<TOuterRow> Sorted(std::vector<TOuterRow> rows) {
    std::sort(rows.begin(), rows.end());
    return rows;
}

// Serves the batches of one join input and counts how many of them the
// processor has taken and how many it has given back.
class TSideInput {
public:
    // `stalls` NO_DATA answers come before every batch and before EOF.
    explicit TSideInput(const TSideRows& batches, int stalls = 0)
        : Stalls_(stalls)
        , StallsLeft_(stalls)
    {
        for (const auto& rows : batches) {
            auto& batch = Batches_.emplace_back();
            batch.KeyMask.assign((rows.size() + 7) / 8, 0);
            for (size_t i = 0; i < rows.size(); ++i) {
                batch.Keys.push_back(rows[i].Key.value_or(0));
                batch.Vals.push_back(rows[i].Val);
                if (rows[i].Key) {
                    batch.KeyMask[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
                }
            }
            batch.Columns = {
                TColumn{.Data = reinterpret_cast<char*>(batch.Keys.data()),
                        .Mask = batch.KeyMask.data()},
                TColumn{.Data = reinterpret_cast<char*>(batch.Vals.data())}};
        }
    }
    TSideInput(const TSideInput&) = delete;
    TSideInput& operator=(const TSideInput&) = delete;

    EFetchResult Fetch(TRowSet& rowSet) {
        if (StallsLeft_ > 0) {
            --StallsLeft_;
            return EFetchResult::NO_DATA;
        }
        StallsLeft_ = Stalls_;
        if (Fetched_ == Batches_.size()) {
            return EFetchResult::FINISHED;
        }
        auto& batch = Batches_[Fetched_++];
        rowSet = TRowSet{
            .ColumnCount = 2,
            .RowCount = static_cast<int64_t>(batch.Keys.size()),
            .Columns = batch.Columns.data(),
            .Destroy = [](TRowSet* released) {
                ++static_cast<TSideInput*>(released->Private)->Released_;
            },
            .Private = this,
            .RefCount = 1};
        return EFetchResult::OK;
    }

    size_t Fetched() const { return Fetched_; }
    size_t Released() const { return Released_; }

private:
    struct TBatch {
        std::vector<int64_t> Keys;
        std::vector<int64_t> Vals;
        std::vector<uint8_t> KeyMask;
        std::array<TColumn, 2> Columns;
    };

    // A deque keeps the column arrays of earlier batches in place.
    std::deque<TBatch> Batches_;
    int Stalls_ = 0;
    int StallsLeft_ = 0;
    size_t Fetched_ = 0;
    size_t Released_ = 0;
};

// LEFT/RIGHT joins of (lk, lv) with (rk, rv) on nullable lk = rk, run directly
// on the join stage.
class OuterStreamJoin : public testing::Test {
protected:
    TJoinKernels Compile(EJoinType type, const TExprPtr& residual = nullptr) {
        auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
            static_cast<const TStructType&>(*LeftType_),
            static_cast<const TStructType&>(*RightType_),
            {{"lk", "rk", false}}, type, residual);
        return Compiler_.CompileJoin(spec);
    }

    static void AppendRows(const TRowSet& out, std::vector<TOuterRow>& rows) {
        auto cell = [&](int column, int64_t row) -> std::optional<int64_t> {
            const auto& col = out.Columns[column];
            if (col.Mask && !((col.Mask[row / 8] >> (row % 8)) & 1)) {
                return std::nullopt;
            }
            return reinterpret_cast<const int64_t*>(col.Data)[row];
        };
        ASSERT_EQ(out.ColumnCount, 4);
        for (int64_t i = 0; i < out.RowCount; ++i) {
            rows.push_back({cell(0, i), cell(1, i), cell(2, i), cell(3, i)});
        }
    }

    // Runs the join to completion and returns its rows in sorted order.
    std::vector<TOuterRow> Run(
        EJoinType type, EJoinBuildSide buildSide,
        TSideInput& left, TSideInput& right,
        const TExprPtr& residual = nullptr)
    {
        auto fetchLeft = [&](TRowSet& rowSet) { return left.Fetch(rowSet); };
        auto fetchRight = [&](TRowSet& rowSet) { return right.Fetch(rowSet); };
        std::vector<TOuterRow> rows;
        for (auto& out : RunJoinStage(Compile(type, residual), type, buildSide, fetchLeft, fetchRight)) {
            AppendRows(out, rows);
            Release(&out);
        }
        return Sorted(std::move(rows));
    }

    std::vector<TOuterRow> Run(
        EJoinType type, EJoinBuildSide buildSide,
        const TSideRows& leftRows, const TSideRows& rightRows)
    {
        TSideInput left(leftRows);
        TSideInput right(rightRows);
        return Run(type, buildSide, left, right);
    }

    // Runs the join on the row join table, which builds the null-supplying
    // side and streams the preserved one.
    std::vector<TOuterRow> RunRowTable(
        EJoinType type, const TSideRows& leftRows, const TSideRows& rightRows)
    {
        auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
            static_cast<const TStructType&>(*LeftType_),
            static_cast<const TStructType&>(*RightType_),
            {{"lk", "rk", false}}, type);
        const auto buildSide = type == EJoinType::Left
            ? EJoinBuildSide::Right
            : EJoinBuildSide::Left;
        TSideInput left(leftRows);
        TSideInput right(rightRows);
        auto& probe = buildSide == EJoinBuildSide::Left ? right : left;
        auto fetchLeft = [&](TRowSet& rowSet) { return left.Fetch(rowSet); };
        auto fetchRight = [&](TRowSet& rowSet) { return right.Fetch(rowSet); };
        const auto stage = RowJoinStage(Compiler_, spec, buildSide, /*probeHoldBytes=*/1 << 20);
        std::vector<TOuterRow> rows;
        for (auto& out : RunStage(stage.Slot, stage.Words, fetchLeft, fetchRight, nullptr, [&] {
                     EXPECT_EQ(probe.Released(), probe.Fetched())
                         << "a preserved batch outlived its probe call";
                 }))
        {
            AppendRows(out, rows);
            Release(&out);
        }
        return Sorted(std::move(rows));
    }

    // The streaming paths must agree with the general (keep both sides) path.
    void ExpectStreamingMatchesGeneral(
        const TSideRows& left, const TSideRows& right)
    {
        const auto leftJoin =
            Run(EJoinType::Left, EJoinBuildSide::Auto, left, right);
        const auto rightJoin =
            Run(EJoinType::Right, EJoinBuildSide::Auto, left, right);
        // An outer join returns at least one row per preserved row.
        EXPECT_GE(leftJoin.size(), RowCount(left));
        EXPECT_GE(rightJoin.size(), RowCount(right));
        EXPECT_EQ(Run(EJoinType::Left, EJoinBuildSide::Left, left, right),
                  leftJoin);
        EXPECT_EQ(Run(EJoinType::Right, EJoinBuildSide::Right, left, right),
                  rightJoin);
        EXPECT_EQ(RunRowTable(EJoinType::Left, left, right), leftJoin);
        EXPECT_EQ(RunRowTable(EJoinType::Right, left, right), rightJoin);
    }

    static size_t RowCount(const TSideRows& batches) {
        size_t rows = 0;
        for (const auto& batch : batches) {
            rows += batch.size();
        }
        return rows;
    }

    TKernelCompiler Compiler_{{.Types = SharedTestTypes(), .Annotation = TestAnnotation()}};
    TTypePtr LeftType_ = TestTypes().MakeStruct(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"lk", MakeNullableType(TestTypes(), I64Type())}, {"lv", I64Type()}});
    TTypePtr RightType_ = TestTypes().MakeStruct(
        std::vector<std::pair<std::string, TTypePtr>>{
            {"rk", MakeNullableType(TestTypes(), I64Type())}, {"rv", I64Type()}});
};

} // namespace

// The SQL-level results are fixed by the outer_join regression suite. This runs
// the same inputs through every implementation of the outer join.
TEST_F(OuterStreamJoin, MatchesGeneralPathOnTheSameInputs) {
    const TSideRows duplicates = {
        {{1, 10}, {1, 11}, {2, 20}}, {{3, 40}, {1, 12}}};
    const TSideRows moreDuplicates = {
        {{1, 100}, {1, 101}}, {{4, 400}, {3, 500}, {3, 501}}};
    const TSideRows nullKeys = {
        {{1, 10}, {std::nullopt, 20}}, {{std::nullopt, 30}}};
    const TSideRows moreNullKeys = {
        {{std::nullopt, 100}, {1, 200}}, {{std::nullopt, 300}}};
    const TSideRows disjoint = {{{7, 700}}, {{8, 800}, {9, 900}}};

    ExpectStreamingMatchesGeneral(duplicates, moreDuplicates);
    ExpectStreamingMatchesGeneral(nullKeys, moreNullKeys);
    ExpectStreamingMatchesGeneral(duplicates, duplicates);
    ExpectStreamingMatchesGeneral(duplicates, disjoint);
    ExpectStreamingMatchesGeneral({}, duplicates);
    ExpectStreamingMatchesGeneral(duplicates, {});
    ExpectStreamingMatchesGeneral({}, {});
}

// The probe input can be at EOF before the build has delivered anything, and
// either input can run dry in between; neither changes the result.
TEST_F(OuterStreamJoin, InputStallsAndEofOrderDoNotChangeTheResult) {
    const TSideRows build = {{{1, 10}, {2, 20}}, {{3, 30}}};
    const TSideRows probe = {{{2, 200}}, {{2, 201}, {9, 900}}};
    const auto expected = Run(
        EJoinType::Left, EJoinBuildSide::Left, build, probe);
    ASSERT_EQ(expected.size(), 4u);

    for (const auto& [buildStalls, probeStalls] :
            {std::pair{3, 0}, std::pair{0, 3}, std::pair{2, 2}}) {
        SCOPED_TRACE(buildStalls);
        SCOPED_TRACE(probeStalls);
        TSideInput left(build, buildStalls);
        TSideInput right(probe, probeStalls);
        EXPECT_EQ(Run(EJoinType::Left, EJoinBuildSide::Left, left, right),
                  expected);
    }

    TSideInput slowBuild(build, 3);
    TSideInput finishedProbe(TSideRows{});
    EXPECT_EQ(
        Run(EJoinType::Left, EJoinBuildSide::Left, slowBuild, finishedProbe),
        Sorted({
            {1, 10, std::nullopt, std::nullopt},
            {2, 20, std::nullopt, std::nullopt},
            {3, 30, std::nullopt, std::nullopt}}));
}

// Unmatched rows leave in output-sized batches, so the task can block on its
// output in between. The stream side is given back batch by batch, while the
// build batches behind the pending rows stay alive.
TEST_F(OuterStreamJoin, EmitsUnmatchedRowsInBatchesFromLiveBuildRows) {
    const int64_t buildRows = 3 * JoinOutputBatchRows;
    TSideRows build(3);
    for (int64_t key = 0; key < buildRows; ++key) {
        build[key % 3].push_back({key, key * 10});
    }
    const TSideRows probe = {{{0, 1}, {1, 2}}, {{1, 3}, {buildRows, 4}}};
    TSideInput left(build);
    TSideInput right(probe);

    int64_t matched = 0;
    std::vector<int64_t> unmatchedKeys;
    auto fetchLeft = [&](TRowSet& rowSet) { return left.Fetch(rowSet); };
    auto fetchRight = [&](TRowSet& rowSet) { return right.Fetch(rowSet); };
    std::vector<int> asked;
    std::vector<size_t> buildReleased;
    auto outputs = RunJoinStage(Compile(EJoinType::Left), EJoinType::Left, EJoinBuildSide::Left,
        fetchLeft, fetchRight, &asked, [&] {
            EXPECT_EQ(right.Released(), right.Fetched()) << "a probe batch outlived its stream call";
            buildReleased.push_back(left.Released());
        });
    ExpectBuildReadFirst(asked, EJoinBuildSide::Left);
    EXPECT_EQ(left.Fetched(), 3u);
    EXPECT_EQ(right.Fetched(), 2u);
    // The build batches stay until the call that emits the last unmatched row.
    ASSERT_FALSE(buildReleased.empty());
    EXPECT_EQ(buildReleased.back(), 3u);
    buildReleased.pop_back();
    EXPECT_EQ(std::ranges::count(buildReleased, 0u), std::ssize(buildReleased));
    EXPECT_GT(outputs.size(), 3u);
    for (auto& out : outputs) {
        EXPECT_LE(out.RowCount, JoinOutputBatchRows);
        std::vector<TOuterRow> rows;
        AppendRows(out, rows);
        Release(&out);
        for (const auto& row : rows) {
            ASSERT_TRUE(row.Lk.has_value());
            EXPECT_EQ(row.Lv, *row.Lk * 10);
            if (row.Rk) {
                ++matched;
            } else {
                unmatchedKeys.push_back(*row.Lk);
            }
        }
    }

    EXPECT_EQ(matched, 3);
    std::sort(unmatchedKeys.begin(), unmatchedKeys.end());
    std::vector<int64_t> expectedUnmatched;
    for (int64_t key = 2; key < buildRows; ++key) {
        expectedUnmatched.push_back(key);
    }
    EXPECT_EQ(unmatchedKeys, expectedUnmatched);
}

// The matches of one stream batch can fill several outputs: the batch stays
// until the call that fills the last one.
TEST_F(OuterStreamJoin, KeepsAStreamBatchUntilItsLastOutput) {
    TSideRows build(1);
    for (int64_t value = 0; value < 2 * JoinOutputBatchRows + 100; ++value) {
        build[0].push_back({1, value});
    }
    const TSideRows probe = {{{1, -2}}, {{1, -1}}};
    std::vector<TOuterRow> expected;
    for (const auto& row : build[0]) {
        for (const auto& batch : probe) {
            expected.push_back({1, row.Val, 1, batch[0].Val});
        }
    }

    for (const auto type : {EJoinType::Inner, EJoinType::Left}) {
        SCOPED_TRACE(static_cast<int>(type));
        TSideInput left(build);
        TSideInput right(probe);
        auto fetchLeft = [&](TRowSet& rowSet) { return left.Fetch(rowSet); };
        auto fetchRight = [&](TRowSet& rowSet) { return right.Fetch(rowSet); };
        std::vector<size_t> held;
        std::vector<TOuterRow> rows;
        for (auto& out : RunJoinStage(Compile(type), type, EJoinBuildSide::Left, fetchLeft, fetchRight,
                 nullptr, [&] { held.push_back(right.Fetched() - right.Released()); }))
        {
            EXPECT_LE(out.RowCount, JoinOutputBatchRows);
            AppendRows(out, rows);
            Release(&out);
        }
        EXPECT_EQ(Sorted(std::move(rows)), expected);
        // Each of the two batches is held after its first two outputs of three.
        EXPECT_EQ(std::ranges::count(held, 1u), 4);
        EXPECT_EQ(std::ranges::count(held, 0u), std::ssize(held) - 4);
        EXPECT_EQ(held.back(), 0u);
    }
}

// A nested-loop join reads its buffered input to the end first and keeps it to
// its last output; a streamed batch stays until the last output of its pairs,
// and not at all when they fit into one.
TEST_F(OuterStreamJoin, CrossJoinGivesBackEachBatchAfterItsLastOutput) {
    const auto kernel = Compiler_.CompileCrossJoin(NKernel::BuildCrossJoinKernelSpec(TestTypes(),
        static_cast<const TStructType&>(*LeftType_), static_cast<const TStructType&>(*RightType_)));
    const TSideRows buffered = {{{1, 10}, {2, 20}}, {{3, 30}}};
    const TSideRows streamed = {{{7, 70}}, {{8, 80}, {9, 90}}};
    for (const bool streamRight : {false, true}) {
        SCOPED_TRACE(streamRight);
        TSideInput left(streamRight ? buffered : streamed, /*stalls=*/2);
        TSideInput right(streamRight ? streamed : buffered, /*stalls=*/2);
        auto& bufferedInput = streamRight ? left : right;
        auto& streamedInput = streamRight ? right : left;
        auto fetchLeft = [&](TRowSet& rowSet) { return left.Fetch(rowSet); };
        auto fetchRight = [&](TRowSet& rowSet) { return right.Fetch(rowSet); };
        std::vector<int> asked;
        std::vector<size_t> held;
        std::vector<int64_t> outputRows;
        for (auto& out : RunStage(kernel.Slot, CrossJoinStageWords(EJoinType::Inner, streamRight, 3),
                 fetchLeft, fetchRight, &asked, [&] {
                     held.push_back(streamedInput.Fetched() - streamedInput.Released());
                     // The buffered input goes with the end of the streamed one.
                     EXPECT_EQ(bufferedInput.Released(), asked.size() == 6 ? 2u : 0u);
                 }))
        {
            outputRows.push_back(out.RowCount);
            Release(&out);
        }
        ExpectBuildReadFirst(asked, streamRight ? EJoinBuildSide::Left : EJoinBuildSide::Right);
        // 3 pairs of the first streamed batch, then 6 of the second in two outputs.
        EXPECT_EQ(outputRows, (std::vector<int64_t>{3, 3, 3}));
        EXPECT_EQ(std::ranges::count(held, 1u), 1);
        EXPECT_EQ(std::ranges::count(held, 0u), std::ssize(held) - 1);
    }
}

// Once one input of a symmetric inner join ends, the other one only probes:
// the batches it stored before and its table go in the same call.
TEST_F(OuterStreamJoin, InnerGivesBackTheStoredStreamSideAtTheSwitch) {
    TSideInput left(TSideRows{{{1, 10}}, {{2, 20}}});
    TSideInput right(TSideRows(6, {{1, 1}, {2, 2}, {3, 3}}));
    auto fetchLeft = [&](TRowSet& rowSet) { return left.Fetch(rowSet); };
    auto fetchRight = [&](TRowSet& rowSet) { return right.Fetch(rowSet); };
    std::vector<int> asked;
    size_t stored = 0;
    size_t bothTables = 0;
    int64_t rows = 0;
    for (auto& out : RunJoinStage(Compile(EJoinType::Inner), EJoinType::Inner, EJoinBuildSide::Auto,
             fetchLeft, fetchRight, &asked, [&] {
                 const auto heapBytes = ExecutionContext().Heap->Bytes();
                 // Two batches and the end.
                 if (std::ranges::count(asked, 0) == 3) {
                     EXPECT_EQ(right.Released(), right.Fetched());
                     EXPECT_LT(heapBytes, bothTables * 3 / 4);
                 } else {
                     EXPECT_EQ(right.Released(), 0u);
                     stored = right.Fetched();
                     bothTables = heapBytes;
                 }
             }))
    {
        rows += out.RowCount;
        Release(&out);
    }
    EXPECT_GT(stored, 0u);
    EXPECT_LT(stored, right.Fetched());
    EXPECT_EQ(rows, 12);
    EXPECT_EQ(left.Released(), 2u);
}

// Once both inputs of a symmetric outer join end, its unmatched left rows go
// out, then the right ones. A side no output to come reads is given back at once.
TEST_F(OuterStreamJoin, SymmetricOuterGivesBackTheSideNoOutputReads) {
    // No key matches. A side fills two and a half outputs, so the third output of
    // a FULL join holds rows of both.
    TSideRows leftRows(3);
    TSideRows rightRows(3);
    std::vector<TOuterRow> unmatchedLeft;
    std::vector<TOuterRow> unmatchedRight;
    for (int64_t key = 0; key < 5 * JoinOutputBatchRows / 2; ++key) {
        leftRows[key % 3].push_back({key, key * 10});
        rightRows[key % 3].push_back({-1 - key, key});
        unmatchedLeft.push_back({key, key * 10, std::nullopt, std::nullopt});
        unmatchedRight.push_back({std::nullopt, std::nullopt, -1 - key, key});
    }
    const auto residual = NQumir::MakeIntrusive<TBinaryExpr>(
        NQumir::TLocation{}, "<"_op,
        NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "lv"),
        NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "rv"));

    // The batches of the left and the right side released after each output.
    using TReleased = std::vector<std::pair<size_t, size_t>>;
    const TReleased fullReleased = {{0, 0}, {0, 0}, {3, 0}, {3, 0}, {3, 3}};
    struct TCase {
        EJoinType Type;
        TExprPtr Residual;
        TReleased Released;
    };
    for (const auto& [type, filter, expectedReleased] : {
             TCase{EJoinType::Left, nullptr, {{0, 3}, {0, 3}, {3, 3}}},
             TCase{EJoinType::Right, nullptr, {{3, 0}, {3, 0}, {3, 3}}},
             TCase{EJoinType::Full, nullptr, fullReleased},
             TCase{EJoinType::Full, residual, fullReleased}})
    {
        SCOPED_TRACE(testing::Message() << JoinTypeName(type) << (filter ? " with a residual" : ""));
        TSideInput left(leftRows);
        TSideInput right(rightRows);
        const auto expectAllKept = [&] { EXPECT_EQ(left.Released() + right.Released(), 0u); };
        auto fetchLeft = [&](TRowSet& rowSet) {
            expectAllKept();
            return left.Fetch(rowSet);
        };
        auto fetchRight = [&](TRowSet& rowSet) {
            expectAllKept();
            return right.Fetch(rowSet);
        };
        // The first output comes after both inputs end.
        TReleased released;
        std::vector<TOuterRow> rows;
        for (auto& out : RunJoinStage(Compile(type, filter), type, EJoinBuildSide::Auto, fetchLeft, fetchRight,
                 nullptr, [&] { released.emplace_back(left.Released(), right.Released()); }))
        {
            AppendRows(out, rows);
            Release(&out);
        }
        EXPECT_EQ(released, expectedReleased);
        std::vector<TOuterRow> expected;
        if (type != EJoinType::Right) {
            expected = unmatchedLeft;
        }
        if (type != EJoinType::Left) {
            expected.insert(expected.end(), unmatchedRight.begin(), unmatchedRight.end());
        }
        EXPECT_EQ(Sorted(std::move(rows)), Sorted(std::move(expected)));
    }
}

// A finished join leaves only its state on the query's heap: the tables and the
// pair buffer are free again.
TEST_F(OuterStreamJoin, FinishedJoinFreesItsTables) {
    const TSideRows leftRows = {{{1, 10}, {1, 11}, {2, 20}}, {{std::nullopt, 30}}};
    const TSideRows rightRows = {{{1, 1}}, {{3, 3}, {1, 2}}};
    for (const auto type : {
             EJoinType::Inner, EJoinType::Left, EJoinType::Right, EJoinType::Full,
             EJoinType::LeftSemi, EJoinType::LeftAnti})
    {
        const auto kernels = Compile(type);
        for (const auto build : {EJoinBuildSide::Auto, EJoinBuildSide::Left, EJoinBuildSide::Right}) {
            SCOPED_TRACE(testing::Message() << "type " << static_cast<int>(type) << " build " << static_cast<int>(build));
            TSideInput left(leftRows);
            TSideInput right(rightRows);
            std::vector<size_t> heapBytes;
            const auto sampleHeap = [&] { heapBytes.push_back(ExecutionContext().Heap->Bytes()); };
            auto fetchLeft = [&](TRowSet& rowSet) {
                sampleHeap();
                return left.Fetch(rowSet);
            };
            auto fetchRight = [&](TRowSet& rowSet) { return right.Fetch(rowSet); };
            for (auto& out : RunJoinStage(kernels, type, build, fetchLeft, fetchRight, nullptr, sampleHeap)) {
                Release(&out);
            }
            // Both tables of 256 slots exist before the stage reads its left input.
            EXPECT_GT(heapBytes.front(), 2u * 256u * 8u);
            EXPECT_LT(heapBytes.back(), heapBytes.front() / 8);
        }
    }
}

// Without a build side the join only prefers an input: while that one is open
// and has no batch, it takes the batches of the other. The partitions of a join
// would otherwise block each other's shuffles.
TEST_F(OuterStreamJoin, SymmetricTakesTheOtherInputWhileThePreferredIsEmpty) {
    const TSideRows fastRows = {{{1, 10}}, {{2, 20}}, {{3, 30}}};
    const TSideRows slowRows = {{{2, 200}}};
    for (const auto type : {EJoinType::Inner, EJoinType::Left, EJoinType::Right, EJoinType::Full}) {
        const auto kernels = Compile(type);
        for (const int fast : {0, 1}) {
            SCOPED_TRACE(testing::Message() << "type " << static_cast<int>(type) << " fast input " << fast);
            TKernelHeap heap;
            TKernelHeapScope scope(heap);
            TSideInput fastInput(fastRows);
            TSideInput slowInput(slowRows);
            std::array<TOneToOneConnection, 2> inputs;
            TOneToOneConnection output(8);
            TKernelTask task(
                std::make_shared<TKernelCode>(TKernelCode{
                    .Slot = kernels.Slot, .Words = JoinStageWords(kernels, type, EJoinBuildSide::Auto)}),
                {TInputPort{.Connection = &inputs[0]}, TInputPort{.Connection = &inputs[1]}},
                TOutputPort{.Connection = &output});

            TRowSet batch;
            while (fastInput.Fetch(batch) == EFetchResult::OK) {
                // Its queue has one slot, so this needs the last batch taken.
                ASSERT_TRUE(inputs[fast].Push(0, std::move(batch)));
                EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
            }
            ASSERT_EQ(slowInput.Fetch(batch), EFetchResult::OK);
            ASSERT_TRUE(inputs[1 - fast].Push(0, std::move(batch)));
            inputs[0].Finish(0);
            inputs[1].Finish(0);
            // Each call gives an output, and no case has more than two.
            auto result = ETaskResult::OK;
            for (int call = 0; call < 4 && result == ETaskResult::OK; ++call) {
                result = task.Execute();
            }
            ASSERT_EQ(result, ETaskResult::FINISHED);

            std::vector<TOuterRow> rows;
            while (output.Fetch(0, batch) == EFetchResult::OK) {
                AppendRows(batch, rows);
                Release(&batch);
            }
            std::vector<TOuterRow> expected = {fast == 0 ? TOuterRow{2, 20, 2, 200} : TOuterRow{2, 200, 2, 20}};
            if (fast == 0 && (type == EJoinType::Left || type == EJoinType::Full)) {
                expected.push_back({1, 10, std::nullopt, std::nullopt});
                expected.push_back({3, 30, std::nullopt, std::nullopt});
            }
            if (fast == 1 && (type == EJoinType::Right || type == EJoinType::Full)) {
                expected.push_back({std::nullopt, std::nullopt, 1, 10});
                expected.push_back({std::nullopt, std::nullopt, 3, 30});
            }
            EXPECT_EQ(Sorted(std::move(rows)), Sorted(std::move(expected)));
        }
    }
}

// The stage streams an outer join only against its preserved side; any other
// build side runs the general path and still returns the right rows.
TEST_F(OuterStreamJoin, NonPreservedBuildSideFallsBackToGeneralPath) {
    const TSideRows left = {{{1, 10}, {2, 20}}};
    const TSideRows right = {{{2, 200}, {3, 300}}};

    EXPECT_EQ(Run(EJoinType::Left, EJoinBuildSide::Right, left, right),
        Sorted({{1, 10, std::nullopt, std::nullopt}, {2, 20, 2, 200}}));
    EXPECT_EQ(Run(EJoinType::Right, EJoinBuildSide::Left, left, right),
        Sorted({{2, 20, 2, 200}, {std::nullopt, std::nullopt, 3, 300}}));
    EXPECT_EQ(Run(EJoinType::Full, EJoinBuildSide::Left, left, right),
        Sorted({
            {1, 10, std::nullopt, std::nullopt},
            {2, 20, 2, 200},
            {std::nullopt, std::nullopt, 3, 300}}));
}

// A FULL join stores both inputs, and the later row of a pair finds the
// earlier one. Both are marked when the residual accepts the pair, so the
// arrival order cannot change which rows come out NULL-extended.
TEST_F(OuterStreamJoin, FullResidualMarksBothSidesInAnyArrivalOrder) {
    const TSideRows leftRows = {
        {{1, 10}, {1, 30}, {2, 20}}, {{3, 40}, {std::nullopt, 50}, {1, 5}}};
    const TSideRows rightRows = {
        {{1, 15}, {1, 5}}, {{2, 25}, {std::nullopt, 60}, {4, 1}, {1, 3}}};
    const auto residual = NQumir::MakeIntrusive<TBinaryExpr>(
        NQumir::TLocation{}, "<"_op,
        NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "lv"),
        NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, "rv"));

    std::vector<TOuterRow> expected;
    std::vector<bool> rightMatched;
    for (const auto& batch : rightRows) {
        rightMatched.resize(rightMatched.size() + batch.size());
    }
    for (const auto& lb : leftRows) {
        for (const auto& l : lb) {
            bool matched = false;
            size_t r = 0;
            for (const auto& rb : rightRows) {
                for (const auto& row : rb) {
                    if (l.Key && l.Key == row.Key && l.Val < row.Val) {
                        expected.push_back({l.Key, l.Val, row.Key, row.Val});
                        matched = true;
                        rightMatched[r] = true;
                    }
                    ++r;
                }
            }
            if (!matched) {
                expected.push_back({l.Key, l.Val, std::nullopt, std::nullopt});
            }
        }
    }
    size_t r = 0;
    for (const auto& rb : rightRows) {
        for (const auto& row : rb) {
            if (!rightMatched[r++]) {
                expected.push_back({std::nullopt, std::nullopt, row.Key, row.Val});
            }
        }
    }
    expected = Sorted(std::move(expected));
    ASSERT_EQ(expected.size(), 10u);

    for (const auto& [leftStalls, rightStalls] :
            {std::pair{0, 0}, std::pair{3, 0}, std::pair{0, 3}, std::pair{1, 2}}) {
        SCOPED_TRACE(leftStalls);
        SCOPED_TRACE(rightStalls);
        TSideInput left(leftRows, leftStalls);
        TSideInput right(rightRows, rightStalls);
        EXPECT_EQ(
            Run(EJoinType::Full, EJoinBuildSide::Auto, left, right, residual),
            expected);
    }
}

// Each join partition builds its own slice of the preserved side and marks the
// rows its probe matches. Together the partitions must return every unmatched
// row exactly once, as the general path does.
TEST(OuterStreamJoinPlan, MatchesGeneralPathAcrossPartitions) {
    // Keys repeat on both sides; keys below 40 exist only on the left and keys
    // above 96 only on the right.
    std::vector<int64_t> lk, lv, rk, rv;
    for (int64_t i = 0; i < 400; ++i) {
        lk.push_back(i % 97);
        lv.push_back(i);
    }
    for (int64_t i = 0; i < 600; ++i) {
        rk.push_back((i * 7) % 150 + 40);
        rv.push_back(1000 + i);
    }

    using TRow = std::tuple<std::optional<int64_t>, std::optional<int64_t>,
        std::optional<int64_t>, std::optional<int64_t>>;
    auto expected = [&](EJoinType type) {
        std::vector<TRow> rows;
        std::vector<bool> rightMatched(rk.size());
        for (size_t l = 0; l < lk.size(); ++l) {
            bool matched = false;
            for (size_t r = 0; r < rk.size(); ++r) {
                if (lk[l] == rk[r]) {
                    rows.emplace_back(lk[l], lv[l], rk[r], rv[r]);
                    matched = true;
                    rightMatched[r] = true;
                }
            }
            if (!matched && type == EJoinType::Left) {
                rows.emplace_back(lk[l], lv[l], std::nullopt, std::nullopt);
            }
        }
        for (size_t r = 0; type == EJoinType::Right && r < rk.size(); ++r) {
            if (!rightMatched[r]) {
                rows.emplace_back(std::nullopt, std::nullopt, rk[r], rv[r]);
            }
        }
        std::sort(rows.begin(), rows.end());
        return rows;
    };

    auto run = [&](EJoinType type, bool streaming,
                   NScheduler::EExecutionMode mode) {
        std::vector<TColumn> lc0, lc1, rc0, rc1, rc2;
        TMockSource left({"lk", "lv"}, {
            KeyValBatch(lk.data(), lv.data(), 200, lc0),
            KeyValBatch(lk.data() + 200, lv.data() + 200, 200, lc1)});
        TMockSource right({"rk", "rv"}, {
            KeyValBatch(rk.data(), rv.data(), 200, rc0),
            KeyValBatch(rk.data() + 200, rv.data() + 200, 200, rc1),
            KeyValBatch(rk.data() + 400, rv.data() + 400, 200, rc2)});
        auto join = NQumir::MakeIntrusive<TJoinOperator>(TestTypes(),
            NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(left), "L"),
            NQumir::MakeIntrusive<TSourceOperator>(TestTypes(), Borrow(right), "R"),
            std::vector<TJoinKey>{{"lk", "rk"}}, type, nullptr);
        TOperatorPtr root = join;
        AnnotateTypes(TestTypes(), root, TestAnnotation());

        const bool isLeft = type == EJoinType::Left;
        if (streaming) {
            // Only the estimates steer the plan: make the preserved side the
            // smaller one.
            (isLeft ? join->Left() : join->Right())->Stats_ = Rows(1);
            (isLeft ? join->Right() : join->Left())->Stats_ = Rows(2);
        }
        const auto preserved =
            isLeft ? EJoinBuildSide::Left : EJoinBuildSide::Right;
        EXPECT_EQ(ChooseJoinBuildSide(*join, DefaultTable),
            streaming ? preserved : EJoinBuildSide::Auto);

        NScheduler::TSettings settings;
        settings.Scheduler.Mode = mode;
        settings.Scheduler.WorkerCount = mode
                == NScheduler::EExecutionMode::SingleThreadedScheduler
            ? 1 : 4;
        settings.HashShuffle.PartitionCount = 4;
        settings.HashShuffle.MaxPartitionCount = 4;
        auto plan = RunPlan(root, settings);

        std::vector<TRow> got;
        TRowSet out{};
        while (plan->Next(out)) {
            auto cell = [&](int column, int64_t row) -> std::optional<int64_t> {
                const auto& col = out.Columns[column];
                if (col.Mask && !((col.Mask[row / 8] >> (row % 8)) & 1)) {
                    return std::nullopt;
                }
                return reinterpret_cast<const int64_t*>(col.Data)[row];
            };
            for (int64_t i = 0; i < out.RowCount; ++i) {
                if (!out.Selection || out.Selection[i]) {
                    got.emplace_back(
                        cell(0, i), cell(1, i), cell(2, i), cell(3, i));
                }
            }
            Release(&out);
        }
        std::sort(got.begin(), got.end());
        return got;
    };

    for (auto type : {EJoinType::Left, EJoinType::Right}) {
        for (auto mode : {NScheduler::EExecutionMode::SingleThreadedScheduler,
                          NScheduler::EExecutionMode::ThreadedScheduler}) {
            SCOPED_TRACE(JoinTypeName(type));
            SCOPED_TRACE(static_cast<int>(mode));
            const auto want = expected(type);
            EXPECT_EQ(run(type, /*streaming=*/true, mode), want);
            EXPECT_EQ(run(type, /*streaming=*/false, mode), want);
        }
    }
}

TEST(ChooseKeylessInnerJoin, BroadcastsTheSmallInputAndStreamsTheWideLargeOne) {
    const TKeylessJoinSide small{100, 1, 2};
    const TKeylessJoinSide large{14e6, 3, 128};
    EXPECT_EQ(ChooseKeylessInnerJoin(small, large), EKeylessJoinStrategy::BroadcastLeft);
    EXPECT_EQ(ChooseKeylessInnerJoin(large, small), EKeylessJoinStrategy::BroadcastRight);
}

TEST(ChooseKeylessInnerJoin, KeepsTheDefaultWhenTheSwapGainsNothing) {
    // One lane on both sides: the swap only moves the broadcast cells.
    EXPECT_EQ(
        ChooseKeylessInnerJoin({100, 1, 1}, {1e6, 2, 1}), EKeylessJoinStrategy::BroadcastRight);
    // The larger input has fewer lanes than the smaller one.
    EXPECT_EQ(
        ChooseKeylessInnerJoin({1e6, 1, 16}, {2e6, 1, 1}), EKeylessJoinStrategy::BroadcastRight);
}

TEST(ChooseKeylessInnerJoin, KeepsTheDefaultWithoutEstimates) {
    EXPECT_EQ(
        ChooseKeylessInnerJoin({0, 1, 2}, {14e6, 3, 128}), EKeylessJoinStrategy::BroadcastRight);
    EXPECT_EQ(
        ChooseKeylessInnerJoin({100, 1, 2}, {0, 3, 128}), EKeylessJoinStrategy::BroadcastRight);
}

TEST(ChooseKeylessInnerJoin, CountsRowsAndLanesWithoutColumns) {
    // count(*) over a product: no columns, but the pairs still cost work.
    EXPECT_EQ(
        ChooseKeylessInnerJoin({32768, 0, 16}, {20000, 0, 1}),
        EKeylessJoinStrategy::BroadcastRight);
    EXPECT_EQ(
        ChooseKeylessInnerJoin({20000, 0, 1}, {32768, 0, 16}),
        EKeylessJoinStrategy::BroadcastLeft);
}

TEST(ChooseKeylessInnerJoin, KeepsTheDefaultOnATie) {
    EXPECT_EQ(
        ChooseKeylessInnerJoin({1000, 2, 8}, {1000, 2, 8}), EKeylessJoinStrategy::BroadcastRight);
    EXPECT_EQ(
        ChooseKeylessInnerJoin({1000, 0, 8}, {1000, 0, 8}), EKeylessJoinStrategy::BroadcastRight);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
