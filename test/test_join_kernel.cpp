#include "kernel_heap_fixture.h"

#include <gtest/gtest.h>

#include <qdb/exec/instrumentation/operator.h>
#include <qdb/exec/runtime_filter.h>
#include <qdb/io/rowset.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/lib.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/modules/qumirdb_runtime.h>
#include <qdb/plan/types/decimal.h>

#include "stage_kernel_test_util.h"
#include "test_types.h"
#include "test_batch.h"
#include "test_util.h"

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/parser/core/lexer.h>
#include <qumir/parser/core/parser.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace NQdb;

using CompileJoin = NQdb::NTest::TKernelHeapTest;
using CompileJoinHash = NQdb::NTest::TKernelHeapTest;
using JoinKernel = NQdb::NTest::TKernelHeapTest;
using JoinMaterialize = NQdb::NTest::TKernelHeapTest;
using JoinStringKey = NQdb::NTest::TKernelHeapTest;

namespace {

NQumir::NAst::TExprPtr ParseExpr(const std::string& src) {
    std::istringstream in(src);
    NQumir::NAst::NCore::TTokenStream tokens(in);
    NQumir::NAst::NCore::TParser parser(TestTypes());
    auto parsed = parser.Parse(tokens);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    return *parsed;
}

// Every build side a plan gives the join stage: Auto runs it symmetric, Left
// and Right build that input and stream the other where the join type allows.
constexpr std::array AllBuildSides = {EJoinBuildSide::Auto, EJoinBuildSide::Left, EJoinBuildSide::Right};

// Runs the join stage over whole inputs as the scheduler does.
std::vector<TRowSet> RunJoinStage(
    const TJoinKernels& kernels,
    EJoinType type,
    EJoinBuildSide build,
    std::vector<TRowSet> left,
    std::vector<TRowSet> right)
{
    auto outputs = NTest::RunKernelTaskPorts(
        kernels.Slot, JoinStageWords(kernels, type, build), {std::move(left), std::move(right)});
    for (const auto& output : outputs) {
        EXPECT_EQ(output.Selection, nullptr);
    }
    return outputs;
}

const float QuietNaN = std::numeric_limits<float>::quiet_NaN();
const float SignalingNaN = std::bit_cast<float>(UINT32_C(0x7f800001));

using TOptionalPair = std::tuple<std::optional<int64_t>, std::optional<int64_t>>;

// Watermarks a join passed on, each with the count of output batches before it.
using TWatermarks = std::vector<std::pair<size_t, uint64_t>>;

// Runs `run`, which must fail the join with `error`: qdb_kernel_fail throws a logic_error
// natively, a TError from the VM.
template <class TRun>
void ExpectKernelFailure(TRun&& run, const std::string& error) {
    try {
        run();
        ADD_FAILURE() << "no failure: " << error;
    } catch (const std::exception& e) {
        EXPECT_NE(std::string(e.what()).find(error), std::string::npos) << e.what();
    }
}

} // namespace

TEST_F(CompileJoin, ProducesWorkingInnerJoinKernels) {
    TBatch left(I64({10, 20, 30}), I64({1, 2, 1}));
    TBatch right(I64({100, 200, 300}), I64({1, 1, 3}));

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lv", "lk"}), right.Type({"rv", "rk"}),
        {{"lk", "rk"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoin(spec);
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = SortedRows<int64_t, int64_t>(
            RunJoinStage(kernels, EJoinType::Inner, build, {left}, {right}), {0, 2});
        EXPECT_EQ(rows, (std::vector<TOptionalPair>{{10, 100}, {10, 200}, {30, 100}, {30, 200}}));
    }
}

TEST_F(CompileJoin, NormalizesNullableResidualIfBranch) {
    const auto& leftType = TBatch(I64({}), F64({})).Type({"lk", "lv"});
    const auto& rightType = TBatch(I64({}), F64({}).Null({})).Type({"rk", "rv"});

    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
        leftType,
        rightType,
        {{"lk", "rk"}},
        EJoinType::Inner,
        ParseExpr("(> (if (< lv (: 10.0 f64)) lv rv) (: 0.0 f64))"));

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto kernels = compiler.CompileJoin(spec);
    EXPECT_TRUE(static_cast<bool>(kernels.Slot));
}

// A residual decides each pair, while the general outer finalization decides
// by key: the stage fails it, and a plan builds the preserved side instead.
TEST_F(CompileJoin, RejectsGeneralOuterFinalizationWithResidual) {
    TBatch left(I64({1, 2}), I64({5, 5}));
    TBatch right(I64({1, 2}), I64({9, 1}));
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});

    for (auto type : {EJoinType::Left, EJoinType::Right}) {
        SCOPED_TRACE(static_cast<int>(type));
        auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lk", "lv"}), right.Type({"rk", "rv"}),
            {{"lk", "rk"}}, type, ParseExpr("(< lv rv)"));
        auto kernels = compiler.CompileJoin(spec);
        EXPECT_THROW(RunJoinStage(kernels, type, EJoinBuildSide::Auto, {left}, {right}), std::logic_error);

        const auto preserved = type == EJoinType::Left ? EJoinBuildSide::Left : EJoinBuildSide::Right;
        const auto rows = SortedRows<int64_t, int64_t>(RunJoinStage(kernels, type, preserved, {left}, {right}), {0, 2});
        EXPECT_EQ(rows, type == EJoinType::Left
            ? (std::vector<TOptionalPair>{{1, 1}, {2, std::nullopt}})
            : (std::vector<TOptionalPair>{{std::nullopt, 2}, {1, 1}}));
    }
}

TEST_F(CompileJoinHash, ProducesMatchingSideHashes) {
    TBatch left(I64({1, 2, 1, 4}), I64({10, 20, 30, 40}));
    TBatch right(I64({100, 200, 300, 400}), I64({1, 3, 2, 1}));

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lk", "lv"}), right.Type({"rv", "rk"}),
        {{"lk", "rk"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoinHash(spec);
    const auto leftHashes = Hashes(kernels.Left, left);
    const auto rightHashes = Hashes(kernels.Right, right);

    EXPECT_EQ(leftHashes[0], rightHashes[0]);
    EXPECT_EQ(leftHashes[1], rightHashes[2]);
    EXPECT_EQ(leftHashes[2], rightHashes[3]);
    EXPECT_EQ(leftHashes[0], leftHashes[2]);
    EXPECT_NE(leftHashes[0], leftHashes[1]);
}

// The key-range entry widens one (min, max) pair per key by the selected rows.
// A NULL counts only for a NULL-safe key, which it leaves unbounded, like a key
// that is not an integer.
TEST_F(CompileJoinHash, KeyRangesCoverSelectedIntegerKeys) {
    const auto& leftType = TBatch(I32({}).Null({}), F64({}), I64({}), Dec({15, 2}, {})).Type({"li", "lf", "ll", "ld"});
    // Statistics hold a DECIMAL unscaled. Row 1 of `ri` is NULL; row 2 is not selected.
    auto right = TBatch(I64({10, 20, 30, 40}), F64({1, 2, 3, 4}), I32({5, -7, 100, 3}).Null({1}),
        Dec({15, 2}, {150, -250, 999, 7})).Select({1, 1, 0, 1});
    TRowSet batch = right;

    for (const bool nullsEqual : {false, true}) {
        SCOPED_TRACE(nullsEqual);
        auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, right.Type({"rl", "rf", "ri", "rd"}),
            {{"li", "ri"}, {"lf", "rf"}, {"ll", "rl"}, {"ld", "rd"}}, EJoinType::Inner);
        spec.JoinKeys[0].NullsEqual = nullsEqual;
        TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
        auto kernels = compiler.CompileJoinHash(spec, /*keyRanges=*/true);
        const auto widen = BindJoinKeyRange(kernels.Slot, kernels.RightKeyColumns);
        std::vector<TRuntimeFilterKeyRange> ranges(4);
        ranges[2] = {.Min = 0, .Max = 0};
        ASSERT_TRUE(widen(&batch, reinterpret_cast<int64_t*>(ranges.data())));
        constexpr auto lowest = std::numeric_limits<int64_t>::min();
        constexpr auto highest = std::numeric_limits<int64_t>::max();
        EXPECT_EQ(ranges[0].Min, nullsEqual ? lowest : 3);
        EXPECT_EQ(ranges[0].Max, nullsEqual ? highest : 5);
        EXPECT_EQ(ranges[1].Min, lowest);
        EXPECT_EQ(ranges[1].Max, highest);
        EXPECT_EQ(ranges[2].Min, 0);
        EXPECT_EQ(ranges[2].Max, 40);
        EXPECT_EQ(ranges[3].Min, -250);
        EXPECT_EQ(ranges[3].Max, 150);
    }
}

// An f32 key hashes its 4 canonical bytes: signed zeroes and NaN payloads
// meet, next to i32 and i64 key parts of a composite key.
TEST_F(CompileJoinHash, F32KeyCanonicalizesZeroAndNaN) {
    TBatch left(F32({0.0f, 1.5f, QuietNaN, 1.5f}), I32({7, 7, 7, 7}), I64({9, 9, 9, 9}));
    TBatch right(F32({-0.0f, 1.5f, SignalingNaN, -1.5f}), I32({7, 7, 7, 7}), I64({9, 9, 9, 9}));

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lf", "li", "ll"}), right.Type({"rf", "ri", "rl"}),
        {{"lf", "rf"}, {"li", "ri"}, {"ll", "rl"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoinHash(spec);
    const auto leftHashes = Hashes(kernels.Left, left);
    const auto rightHashes = Hashes(kernels.Right, right);

    EXPECT_EQ(leftHashes[0], rightHashes[0]); // +0.0 and -0.0
    EXPECT_EQ(leftHashes[1], rightHashes[1]);
    EXPECT_EQ(leftHashes[2], rightHashes[2]); // two NaN payloads
    EXPECT_NE(leftHashes[3], rightHashes[3]); // 1.5 and -1.5
    EXPECT_NE(leftHashes[0], leftHashes[1]);
}

// Hash equality alone is not enough: the key compare must also treat signed
// zeroes and NaN payloads as equal.
TEST_F(CompileJoin, F32KeyMatchesSignedZeroAndNaN) {
    TBatch left(I64({10, 20, 30, 40}), F32({0.0f, 1.5f, QuietNaN, 2.5f}));
    TBatch right(I64({100, 200, 300, 400}), F32({-0.0f, SignalingNaN, 1.5f, -1.5f}));

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lv", "lk"}), right.Type({"rv", "rk"}),
        {{"lk", "rk"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoin(spec);
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = SortedRows<int64_t, int64_t>(
            RunJoinStage(kernels, EJoinType::Inner, build, {left}, {right}), {0, 2});
        // +0.0 = -0.0, 1.5 = 1.5, the two NaNs are equal.
        EXPECT_EQ(rows, (std::vector<TOptionalPair>{{10, 100}, {20, 300}, {30, 200}}));
    }
}

namespace {

// Join kernels for lk = rk over one i64 key column a side. A row outside the
// selection has no hash, so every hash buffer starts as NoHash_ everywhere.
class JoinKeyHash : public testing::Test {
protected:
    std::vector<uint64_t> LeftHashes(std::vector<uint8_t> selection) {
        return Hashes(Hash_.Left, TBatch(I64({1, 2, 3, 4, 5, 6})).Select(std::move(selection)));
    }

    NKernel::TOperatorKernelSpec Spec_ = NKernel::BuildJoinKernelSpec(TestTypes(),
        TBatch(I64({})).Type({"lk"}), TBatch(I64({})).Type({"rk"}), {{"lk", "rk"}}, EJoinType::Inner);
    TJoinHashKernels Hash_ =
        TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}).CompileJoinHash(Spec_);
};

} // namespace

TEST_F(JoinKeyHash, SparseSelectionHashesOnlySelectedRows) {
    const auto all = LeftHashes({});
    const std::vector<uint8_t> selection = {0xff, 0, 1, 0, 0, 2};
    const auto sparse = LeftHashes(selection);
    for (size_t row = 0; row < selection.size(); ++row) {
        EXPECT_EQ(sparse[row], selection[row] ? all[row] : NoHash) << row;
    }
}

TEST_F(JoinKeyHash, EmptySelectionWritesNoHash) {
    EXPECT_EQ(LeftHashes({0, 0, 0, 0, 0, 0}), std::vector<uint64_t>(6, NoHash));
}

TEST_F(JoinKeyHash, FullSelectionMatchesNoSelection) {
    const auto all = LeftHashes({});
    EXPECT_EQ(std::ranges::count(all, NoHash), 0);
    EXPECT_EQ(LeftHashes({1, 0xff, 2, 1, 0xff, 3}), all);
}

// The join reads the hash of a selected row only, so the rows that the hash
// kernel skipped do not show up in the result.
TEST_F(JoinKeyHash, JoinWithPrecomputedHashesSkipsUnselectedRows) {
    auto leftBatch = TBatch(I64({1, 2, 1, 3})).Select({1, 0, 0xff, 1});
    auto rightBatch = TBatch(I64({1, 2, 3, 1})).Select({0, 1, 1, 0xff});
    auto leftHashes = Hashes(Hash_.Left, leftBatch);
    auto rightHashes = Hashes(Hash_.Right, rightBatch);
    TRowSet left = leftBatch;
    TRowSet right = rightBatch;
    left.Hash = leftHashes.data();
    right.Hash = rightHashes.data();

    Spec_.HasPrecomputedHash = {true, true};
    auto kernels = TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}).CompileJoin(Spec_);
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = SortedRows<int64_t, int64_t>(RunJoinStage(kernels, EJoinType::Inner, build, {left}, {right}));
        EXPECT_EQ(rows, (std::vector<TOptionalPair>{{1, 1}, {1, 1}, {3, 3}}));
    }
}

TEST_F(CompileJoin, AcceptsStringKeyAndRejectsUnsupportedSpecs) {
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});

    const auto& strLeft = TBatch(Str({})).Type({"lk"});
    const auto& strRight = TBatch(Str({})).Type({"rk"});
    auto stringSpec =
        NKernel::BuildJoinKernelSpec(TestTypes(), strLeft, strRight, {{"lk", "rk"}}, EJoinType::Inner);
    EXPECT_NO_THROW(compiler.CompileJoin(stringSpec));

    const auto& leftType = TBatch(I64({})).Type({"lk"});
    const auto& rightType = TBatch(I64({})).Type({"rk"});
    // FULL OUTER is supported (left- + right-unmatched finalize).
    auto fullSpec =
        NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Full);
    EXPECT_NO_THROW(compiler.CompileJoin(fullSpec));
    // Unsupported join type (RightSemi is not implemented yet).
    auto rightSemiSpec =
        NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::RightSemi);
    EXPECT_THROW(compiler.CompileJoin(rightSemiSpec), NQumir::TError);
    // Missing column.
    EXPECT_THROW(
        NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"missing", "rk"}}, EJoinType::Inner),
        std::logic_error);
    // Incompatible key types (i64 vs string).
    auto incompatibleSpec =
        NKernel::BuildJoinKernelSpec(TestTypes(), leftType, strRight, {{"lk", "rk"}}, EJoinType::Inner);
    EXPECT_THROW(compiler.CompileJoin(incompatibleSpec), NQumir::TError);
}

namespace {

// The join stages on every backend.
class JoinKernelTask : public testing::TestWithParam<EKernelBackend> {};

} // namespace

// Growth and rehash of both tables, long buckets and several outputs: every
// join type and build side matches a nested loop, and NULL keys never match.
TEST_P(JoinKernelTask, ManyRowsMatchNestedLoop) {
    // Batches of keys in [0, domain), about every 7th NULL, and values that
    // name their rows.
    struct TSide {
        std::vector<TBatch> Batches;
        std::vector<std::optional<int32_t>> Keys;
        std::vector<int64_t> Values;
    };
    uint32_t seed = 12345;
    auto rnd = [&] {
        seed = (seed * 1103515245u + 12345u) & 0x7fffffffu;
        return seed;
    };
    auto makeSide = [&](size_t batches, int64_t rows, uint32_t domain, int64_t firstValue) {
        TSide side;
        for (size_t batch = 0; batch < batches; ++batch) {
            std::vector<int32_t> keys;
            std::vector<int64_t> nulls, values;
            for (int64_t row = 0; row < rows; ++row) {
                const bool null = rnd() % 7 == 0;
                keys.push_back(static_cast<int32_t>(rnd() % domain));
                if (null) {
                    nulls.push_back(row);
                }
                values.push_back(firstValue + std::ssize(side.Values));
                side.Keys.push_back(null ? std::nullopt : std::optional(keys.back()));
                side.Values.push_back(values.back());
            }
            side.Batches.emplace_back(I32(keys).Null(nulls), I64(values));
        }
        return side;
    };
    auto left = makeSide(3, 100, 40, 0);
    auto right = makeSide(2, 150, 50, 1000);

    auto expected = [&](EJoinType type) {
        std::vector<TOptionalPair> rows;
        std::vector<bool> rightMatched(right.Keys.size());
        for (size_t l = 0; l < left.Keys.size(); ++l) {
            bool matched = false;
            for (size_t r = 0; r < right.Keys.size(); ++r) {
                if (!left.Keys[l] || left.Keys[l] != right.Keys[r]) {
                    continue;
                }
                matched = true;
                rightMatched[r] = true;
                if (type != EJoinType::LeftSemi && type != EJoinType::LeftAnti) {
                    rows.emplace_back(left.Values[l], right.Values[r]);
                }
            }
            const bool padded = !matched && (type == EJoinType::Left || type == EJoinType::Full);
            const bool kept = type == (matched ? EJoinType::LeftSemi : EJoinType::LeftAnti);
            if (padded || kept) {
                rows.emplace_back(left.Values[l], std::nullopt);
            }
        }
        for (size_t r = 0; r < right.Keys.size(); ++r) {
            if (!rightMatched[r] && (type == EJoinType::Right || type == EJoinType::Full)) {
                rows.emplace_back(std::nullopt, right.Values[r]);
            }
        }
        std::ranges::sort(rows);
        return rows;
    };

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
    for (const auto type : {
             EJoinType::Inner, EJoinType::Left, EJoinType::Right, EJoinType::Full,
             EJoinType::LeftSemi, EJoinType::LeftAnti})
    {
        auto kernels = compiler.CompileJoin(NKernel::BuildJoinKernelSpec(TestTypes(),
            left.Batches[0].Type({"lk", "lv"}), right.Batches[0].Type({"rk", "rv"}), {{"lk", "rk"}}, type));
        const auto want = expected(type);
        for (const auto build : AllBuildSides) {
            SCOPED_TRACE(testing::Message() << "type " << static_cast<int>(type) << " build " << static_cast<int>(build));
            const auto rows = SortedRows<int64_t, int64_t>(
                RunJoinStage(kernels, type, build, Lend(left.Batches), Lend(right.Batches)), {1, 3});
            EXPECT_EQ(rows, want);
        }
    }
}

namespace {

// An inner join of (lk, lv) and (rk, rv) on lk = rk, and a batch of keys 1 and 2 for either
// side: each probe batch makes one output.
struct TWatermarkJoin {
    explicit TWatermarkJoin(EKernelBackend backend)
    {
        const auto& leftType = Batch.Type({"lk", "lv"});
        const auto& rightType = Batch.Type({"rk", "rv"});
        TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = backend});
        Hash = compiler.CompileJoin(
            NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner));
        Cross = compiler.CompileCrossJoin(NKernel::BuildCrossJoinKernelSpec(TestTypes(), leftType, rightType));
    }

    NTest::TStageKernelRun HashRun(EJoinBuildSide build) const
    {
        return NTest::TStageKernelRun(Hash.Slot, JoinStageWords(Hash, EJoinType::Inner, build), nullptr, 2);
    }

    TJoinKernels Hash;
    TGeneratedKernel Cross;
    TBatch Batch{I64({1, 2}), I64({10, 20})};
};

// The outputs of a finished run; releases them.
size_t OutputCount(NTest::TStageKernelRun& run) {
    auto outputs = run.TakeOutputs();
    for (auto& output : outputs) {
        Release(&output);
    }
    return outputs.size();
}

} // namespace

// A join passes a watermark of its probe input once the build input ended: every pair to come
// reads a later probe row. While it stores both sides it holds one; once one side ends and the
// other streams, the held watermark of the streamed side goes out after the next input it asks
// for, and that of the ended side goes: its stored rows still pair with any row to come.
TEST_P(JoinKernelTask, PassesAProbeWatermarkOnceTheBuildEnded) {
    TWatermarkJoin join(GetParam());
    {
        SCOPED_TRACE("build left");
        auto run = join.HashRun(EJoinBuildSide::Left);
        run.Add(join.Batch, 0);
        run.End(0);
        run.Run();
        run.Add(join.Batch, 1);
        run.PushWatermark(10, 1);
        run.Run();
        run.Add(join.Batch, 1);
        run.End(1);
        run.Run();
        EXPECT_EQ(run.Watermarks(), (TWatermarks{{1, 10}}));
        EXPECT_EQ(OutputCount(run), 2u);
    }
    {
        SCOPED_TRACE("symmetric");
        auto run = join.HashRun(EJoinBuildSide::Auto);
        run.Add(join.Batch, 1);
        run.PushWatermark(10, 1);
        run.Run();
        run.PushWatermark(5, 0);
        run.Run();
        run.Add(join.Batch, 0);
        EXPECT_EQ(run.Watermarks(), (TWatermarks{}));
        run.End(0);
        run.Run();
        EXPECT_EQ(run.Watermarks(), (TWatermarks{{1, 10}}));
        run.Add(join.Batch, 1);
        run.End(1);
        run.Run();
        EXPECT_EQ(run.Watermarks(), (TWatermarks{{1, 10}}));
        EXPECT_EQ(OutputCount(run), 2u);
    }
    {
        SCOPED_TRACE("cross join");
        NTest::TStageKernelRun run(
            join.Cross.Slot, CrossJoinStageWords(EJoinType::Inner, /*streamRight=*/true, 100), nullptr, 2);
        run.Add(join.Batch, 0);
        run.End(0);
        run.Run();
        run.Add(join.Batch, 1);
        run.PushWatermark(10, 1);
        run.Run();
        run.Add(join.Batch, 1);
        run.End(1);
        run.Run();
        EXPECT_EQ(run.Watermarks(), (TWatermarks{{1, 10}}));
        EXPECT_EQ(OutputCount(run), 2u);
    }
}

// A build input is a table, which has no watermark: one there is a plan bug.
TEST_P(JoinKernelTask, FailsOnAWatermarkOfTheBuildInput) {
    TWatermarkJoin join(GetParam());
    {
        auto run = join.HashRun(EJoinBuildSide::Left);
        run.PushWatermark(10, 0);
        ExpectKernelFailure([&] { run.Run(); }, "join: a watermark on the build input");
    }
    {
        NTest::TStageKernelRun run(
            join.Cross.Slot, CrossJoinStageWords(EJoinType::Inner, /*streamRight=*/true, 100), nullptr, 2);
        run.PushWatermark(10, 0);
        ExpectKernelFailure([&] { run.Run(); }, "cross join: a watermark on the buffered input");
    }
}

QDB_INSTANTIATE_BACKEND_TESTS(JoinKernelTask);

TEST_F(JoinMaterialize, GathersFixedAndStringColumnsWithNullPadding) {
    TBatch left(I64({1, 2, 3}), Str({"a", "bb", ""}));
    TBatch right(I64({1, 2}), I32({10, 20}));
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lk", "lname"}), right.Type({"rk", "rv"}),
        {{"lk", "rk"}}, EJoinType::Left);
    auto kernels = compiler.CompileJoin(spec);
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = SortedRows<int64_t, std::string, int64_t, int32_t>(
            RunJoinStage(kernels, EJoinType::Left, build, {left}, {right}));
        EXPECT_EQ(rows, (TRowsOf<int64_t, std::string, int64_t, int32_t>{
            {1, "a", 1, 10},
            {2, "bb", 2, 20},
            {3, "", std::nullopt, std::nullopt},
        }));
    }
}

// Every input batch keeps its own NULLs, also a streamed one.
TEST_F(JoinMaterialize, PropagatesSourceNullsFromEveryBatch) {
    TBatch left(I64({1, 2}), I64({100, 200}).Null({1}));
    // Two batches, the second match in the second one.
    TBatch first(I64({1}));
    TBatch second(I64({42, 2}));
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lk", "lv"}), first.Type({"rk"}),
        {{"lk", "rk"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoin(spec);
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = SortedRows<int64_t, int64_t, int64_t>(
            RunJoinStage(kernels, EJoinType::Inner, build, {left}, {first, second}));
        EXPECT_EQ(rows, (TRowsOf<int64_t, int64_t, int64_t>{{1, 100, 1}, {2, std::nullopt, 2}}));
    }
}

TEST_F(JoinMaterialize, FullOuterPadsBothSides) {
    TBatch left(I64({1, 2}));
    TBatch right(I64({1, 3}));
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lk"}), right.Type({"rk"}),
        {{"lk", "rk"}}, EJoinType::Full);
    auto kernels = compiler.CompileJoin(spec);
    const auto rows = SortedRows<int64_t, int64_t>(
        RunJoinStage(kernels, EJoinType::Full, EJoinBuildSide::Auto, {left}, {right}));
    EXPECT_EQ(rows, (std::vector<TOptionalPair>{{std::nullopt, 3}, {1, 1}, {2, std::nullopt}}));
}

TEST_F(JoinMaterialize, SemiAntiOutputsLeftColumnsOnly) {
    TBatch left(I64({1, 2}), I64({10, 20}));
    TBatch right(I64({2}));
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    for (const auto type : {EJoinType::LeftSemi, EJoinType::LeftAnti}) {
        auto kernels = compiler.CompileJoin(NKernel::BuildJoinKernelSpec(TestTypes(),
            left.Type({"lk", "lv"}), right.Type({"rk"}), {{"lk", "rk"}}, type));
        for (const auto build : AllBuildSides) {
            SCOPED_TRACE(testing::Message() << "type " << static_cast<int>(type) << " build " << static_cast<int>(build));
            const auto rows = SortedRows<int64_t, int64_t>(RunJoinStage(kernels, type, build, {left}, {right}));
            EXPECT_EQ(rows, type == EJoinType::LeftSemi
                ? (std::vector<TOptionalPair>{{2, 20}})
                : (std::vector<TOptionalPair>{{1, 10}}));
        }
    }
}

TEST_F(JoinMaterialize, GathersBoolAndDecimalWorkers) {
    TBatch left(I64({1, 2}), Bits({true, false}, /*offset*/ 2));
    // DECIMAL(20,2) is stored in i128; one of p <= 18 would be a plain i64.
    TBatch right(I64({1}), Dec({20, 2}, {1234}));
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lk", "flag"}), right.Type({"rk", "amount"}),
        {{"lk", "rk"}}, EJoinType::Left);
    auto kernels = compiler.CompileJoin(spec);
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = SortedRows<int64_t, bool, int64_t, __int128>(
            RunJoinStage(kernels, EJoinType::Left, build, {left}, {right}));
        EXPECT_EQ(rows, (TRowsOf<int64_t, bool, int64_t, __int128>{
            {1, true, 1, 1234}, {2, false, std::nullopt, std::nullopt}}));
    }
}

// An inner join may stream either input; the pairs follow the streamed rows.
TEST_P(JoinKernelTask, CrossJoinPairsSelectedRowsInStreamOrder) {
    auto left = TBatch(I64({1, 2, 3}), Str({"a", "bb", "ccc"})).Select({1, 0, 1});
    auto right = TBatch(I64({10, 20, 30})).Select({0, 1, 1});
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
    const auto kernel = compiler.CompileCrossJoin(
        NKernel::BuildCrossJoinKernelSpec(TestTypes(), left.Type({"lk", "lname"}), right.Type({"rv"})));
    using TRows = TRowsOf<int64_t, std::string, int64_t>;
    auto run = [&](bool streamRight) {
        return BatchRows<int64_t, std::string, int64_t>(NTest::RunKernelTaskPorts(
            kernel.Slot, CrossJoinStageWords(EJoinType::Inner, streamRight, 100), {{left}, {right}}));
    };
    EXPECT_EQ(run(/*streamRight*/ false),
        (std::vector<TRows>{{{1, "a", 20}, {1, "a", 30}, {3, "ccc", 20}, {3, "ccc", 30}}}));
    EXPECT_EQ(run(/*streamRight*/ true),
        (std::vector<TRows>{{{1, "a", 20}, {3, "ccc", 20}, {1, "a", 30}, {3, "ccc", 30}}}));
}

// Every join type over several batches and empty inputs gives the rows of the
// nested loop, in its order and cut into the same output batches.
TEST_P(JoinKernelTask, CrossJoinMatchesNestedLoop) {
    // Batches of (value, selected).
    using TSide = std::vector<std::vector<std::pair<int64_t, bool>>>;
    auto batchesOf = [](const TSide& side) {
        std::vector<TBatch> batches;
        for (const auto& rows : side) {
            std::vector<int64_t> values;
            std::vector<uint8_t> selection;
            for (const auto& [value, selected] : rows) {
                values.push_back(value);
                selection.push_back(selected);
            }
            batches.push_back(TBatch(I64(values)).Select(std::move(selection)));
        }
        return batches;
    };
    const TSide left = {{{1, true}, {5, true}, {0, false}}, {}, {{9, true}, {0, true}, {3, true}}};
    const TSide right = {{{2, true}, {4, true}}, {{-1, true}, {100, false}}, {{6, true}, {-2, true}}};
    constexpr int64_t batchRows = 3;

    using TRows = std::vector<TOptionalPair>;
    auto expected = [&](EJoinType type, const TSide& lefts, const TSide& rights) {
        std::vector<TRows> batches;
        auto emit = [&](const TRows& rows) {
            for (size_t i = 0; i < rows.size(); i += batchRows) {
                batches.emplace_back(rows.begin() + i, rows.begin() + std::min<size_t>(rows.size(), i + batchRows));
            }
        };
        std::set<int64_t> rightMatched;
        for (const auto& batch : lefts) {
            TRows rows;
            for (const auto& [lk, leftSelected] : batch) {
                bool matched = false;
                for (const auto& rightBatch : rights) {
                    for (const auto& [rv, rightSelected] : rightBatch) {
                        if (!leftSelected || !rightSelected || (type != EJoinType::Inner && lk >= rv)) {
                            continue;
                        }
                        matched = true;
                        rightMatched.insert(rv);
                        if (type != EJoinType::LeftSemi && type != EJoinType::LeftAnti) {
                            rows.emplace_back(lk, rv);
                        }
                    }
                }
                const bool padded = !matched && (type == EJoinType::Left || type == EJoinType::Full);
                if (leftSelected && (padded || type == (matched ? EJoinType::LeftSemi : EJoinType::LeftAnti))) {
                    rows.emplace_back(lk, std::nullopt);
                }
            }
            emit(rows);
        }
        if (type == EJoinType::Right || type == EJoinType::Full) {
            TRows rows;
            for (const auto& batch : rights) {
                for (const auto& [rv, selected] : batch) {
                    if (selected && !rightMatched.contains(rv)) {
                        rows.emplace_back(std::nullopt, rv);
                    }
                }
            }
            emit(rows);
        }
        return batches;
    };

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
    for (const auto type : {
             EJoinType::Inner, EJoinType::Left, EJoinType::Right, EJoinType::Full,
             EJoinType::LeftSemi, EJoinType::LeftAnti})
    {
        SCOPED_TRACE(JoinTypeName(type));
        // The residual of an inner join is a filter above it.
        const auto kernel = compiler.CompileCrossJoin(NKernel::BuildCrossJoinKernelSpec(TestTypes(),
            TBatch(I64({})).Type({"lk"}), TBatch(I64({})).Type({"rv"}), type,
            type == EJoinType::Inner ? nullptr : ParseExpr("(< lk rv)")));
        const bool leftOnly = type == EJoinType::LeftSemi || type == EJoinType::LeftAnti;
        for (const auto& [lefts, rights] : {std::pair{left, right}, {left, {}}, {{}, right}, {{}, {}}}) {
            SCOPED_TRACE(testing::Message() << lefts.size() << " left and " << rights.size() << " right batches");
            auto leftInput = batchesOf(lefts);
            auto rightInput = batchesOf(rights);
            auto outputs = NTest::RunKernelTaskPorts(kernel.Slot,
                CrossJoinStageWords(type, /*streamRight*/ false, batchRows), {Lend(leftInput), Lend(rightInput)});
            for (const auto& output : outputs) {
                EXPECT_EQ(output.ColumnCount, leftOnly ? 1 : 2);
            }
            EXPECT_EQ((BatchRows<int64_t, int64_t>(std::move(outputs), {0, 1})), expected(type, lefts, rights));
        }
    }
}

TEST_F(JoinStringKey, InnerJoinMatchesAndMaterializes) {
    TBatch left(Str({"apple", "banana", "apple"}), I64({10, 20, 30}));
    TBatch right(Str({"banana", "apple", "cherry"}), I64({100, 200, 300}));
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lk", "lv"}), right.Type({"rk", "rv"}),
        {{"lk", "rk"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoin(spec);
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = SortedRows<std::string, int64_t, std::string, int64_t>(
            RunJoinStage(kernels, EJoinType::Inner, build, {left}, {right}));
        EXPECT_EQ(rows, (TRowsOf<std::string, int64_t, std::string, int64_t>{
            {"apple", 10, "apple", 200}, {"apple", 30, "apple", 200}, {"banana", 20, "banana", 100}}));
    }
}

TEST_F(JoinStringKey, SemiAntiClonesRightKeysAndSurvivesRehash) {
    // Enough distinct string keys to rehash with 8-slot or 16-slot groups,
    // exercising owned-key cloning and carry across rehash.
    std::vector<std::string> leftKeys, rightKeys;
    std::vector<int64_t> lv;
    uint32_t seed = 4242;
    auto rnd = [&]() {
        seed = (seed * 1103515245u + 12345u) & 0x7fffffffu;
        return seed;
    };
    for (int i = 0; i < 30; ++i) {
        leftKeys.push_back("key_" + std::to_string(rnd() % 30));
        lv.push_back(i);
    }
    for (int i = 0; i < 40; ++i) {
        rightKeys.push_back("key_" + std::to_string(rnd() % 20));
    }
    TBatch left(Str(leftKeys), I64(lv));

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lk", "lv"}), TBatch(Str({})).Type({"rk"}),
        {{"lk", "rk"}}, EJoinType::LeftAnti);
    auto kernels = compiler.CompileJoin(spec);

    std::unordered_set<std::string> rset(rightKeys.begin(), rightKeys.end());
    TRowsOf<std::string, int64_t> expected;
    for (size_t i = 0; i < leftKeys.size(); ++i) {
        if (!rset.count(leftKeys[i])) {
            expected.emplace_back(leftKeys[i], lv[i]);
        }
    }
    std::ranges::sort(expected);

    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        // A right batch the join does not keep is released after its call:
        // its overwritten payload then proves the kernel cloned its keys.
        TBatch right(Str(rightKeys));
        int released = 0;
        const auto rows = SortedRows<std::string, int64_t>(
            RunJoinStage(kernels, EJoinType::LeftAnti, build, {left}, {right.Once(released)}));
        EXPECT_EQ(rows, expected);
    }
}

TEST_F(JoinStringKey, CompositeStringIntKey) {
    TBatch left(Str({"a", "a", "b"}), I64({1, 2, 1}), I64({10, 20, 30}));
    TBatch right(Str({"a", "b", "a"}), I64({1, 1, 3}), I64({100, 200, 300}));
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lk", "ln", "lv"}), right.Type({"rk", "rn", "rv"}),
        {{"lk", "rk"}, {"ln", "rn"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoin(spec);
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = SortedRows<std::string, int64_t, int64_t, int64_t>(
            RunJoinStage(kernels, EJoinType::Inner, build, {left}, {right}), {0, 1, 2, 5});
        EXPECT_EQ(rows, (TRowsOf<std::string, int64_t, int64_t, int64_t>{{"a", 1, 10, 100}, {"b", 1, 30, 200}}));
    }
}

// Probe bytes a row join may hold in the tests that do not exercise the budget;
// ample for their tiny batches.
constexpr size_t TestProbeHoldBytes = 1 << 20;

// The row join on the kernel ABI (#298), built for each backend and driven by
// TKernelTask.
class RowJoinStage : public NTest::TKernelHeapTest, public testing::WithParamInterface<EKernelBackend> {};

QDB_INSTANTIATE_BACKEND_TESTS(RowJoinStage);

namespace {

// Runs the row join stage over the batches of each side as the scheduler does;
// they are all ready, so it reads the build side to its end first. The caller
// releases the outputs.
std::vector<TRowSet> RunRowJoin(
    EKernelBackend backend,
    const NKernel::TOperatorKernelSpec& spec,
    EJoinBuildSide buildSide,
    std::vector<TRowSet> leftBatches,
    std::vector<TRowSet> rightBatches)
{
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = backend});
    const auto kernels = compiler.CompileRowJoin(spec, buildSide == EJoinBuildSide::Left);
    return NTest::RunKernelTaskPorts(kernels.Slot, RowJoinStageWords(kernels, buildSide, TestProbeHoldBytes),
        {std::move(leftBatches), std::move(rightBatches)});
}

} // namespace

// The row join table (kernel/join/join_rows.oz): rows with an equal key chain
// behind one entry, NULL keys never match, and a string payload of the probe
// side is gathered from its batch.
TEST_P(RowJoinStage, ChainsNullKeysAndStringPayload) {
    // Build: key 1 twice (a chain).
    TBatch probe(I64({1, 2, 0, 1, 7}).Null({2}), Str({"a", "bb", "", "c", "dddd"}));
    TBatch build(I64({1, 1, 0, 2, 9}).Null({2}), I64({100, 200, 300, 400, 500}));
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), probe.Type({"lk", "lname"}), build.Type({"rk", "rv"}),
        {{"lk", "rk"}}, EJoinType::Inner);
    const auto rows = SortedRows<int64_t, std::string, int64_t, int64_t>(
        RunRowJoin(GetParam(), spec, EJoinBuildSide::Right, {probe}, {build}));
    EXPECT_EQ(rows, (TRowsOf<int64_t, std::string, int64_t, int64_t>{
        {1, "a", 1, 100}, {1, "a", 1, 200}, {1, "c", 1, 100}, {1, "c", 1, 200}, {2, "bb", 2, 400}}));
}

// Build on the left with a string payload: the build side's strings are
// gathered from the rows' owned copies, and the rows of one key come out in
// build order.
TEST_P(RowJoinStage, BuildLeftStringPayloadInBuildOrder) {
    TBatch build(I64({5, 5, 6, 5}), Str({"x", "yy", "w", "zzz"}));
    TBatch probe(I64({5, 6, 8}), I64({50, 60, 80}));
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), build.Type({"lk", "lname"}), probe.Type({"rk", "rv"}),
        {{"lk", "rk"}}, EJoinType::Inner);
    const auto rows = AllRows<int64_t, std::string, int64_t, int64_t>(
        RunRowJoin(GetParam(), spec, EJoinBuildSide::Left, {build}, {probe}));
    EXPECT_EQ(rows, (TRowsOf<int64_t, std::string, int64_t, int64_t>{
        {5, "x", 5, 50}, {5, "yy", 5, 50}, {5, "zzz", 5, 50}, {6, "w", 6, 60}}));
}

namespace {

// An inner row join of (lk, lv) and (rk, rv), or of (lk, lname) with a string
// probe, whose inputs the test feeds batch by batch. A probe batch holds keys 1
// and 2 of the left input (2 and 3 of the right one) and 32 payload bytes; the
// build batch is the other input's.
class TRowJoinRun {
public:
    TRowJoinRun(EKernelBackend backend, EJoinBuildSide buildSide, size_t probeHoldBytes, bool stringProbe = false)
        : Build_(buildSide == EJoinBuildSide::Left ? 0 : 1)
    {
        if (stringProbe) {
            Batches_[0] = TBatch(I64({1, 2}), Str<int32_t>({"aaaaaaaa", "bbbbbbbb"}));
        }
        TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = backend});
        auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
            Batches_[0].Type({"lk", "lv"}), Batches_[1].Type({"rk", "rv"}), {{"lk", "rk"}}, EJoinType::Inner);
        const auto kernels = compiler.CompileRowJoin(spec, buildSide == EJoinBuildSide::Left);
        Run_.emplace(kernels.Slot, RowJoinStageWords(kernels, buildSide, probeHoldBytes), nullptr, 2);
    }

    // Feeds a probe batch, with the matching row or with a selection that drops it;
    // whether the join took it.
    bool AddProbe(bool matches = true)
    {
        auto batch = Batch(1 - Build_);
        if (!matches) {
            batch.Selection = Unmatched_[1 - Build_].data();
        }
        Run_->Add(batch, 1 - Build_);
        return Run_->Taken(1 - Build_);
    }

    // Feeds the build batch and the end of the build input.
    void FinishBuild()
    {
        Run_->Add(Batch(Build_), Build_);
        EXPECT_TRUE(Run_->Taken(Build_));
        EXPECT_TRUE(Run_->TakeOutputs().empty());
        Run_->End(Build_);
        Run_->Run();
    }

    // The output rows of the finished join as (lk, rk, rv).
    TRowsOf<int64_t, int64_t, int64_t> Rows()
    {
        EXPECT_EQ(Run_->Step(), NScheduler::ETaskResult::FINISHED);
        return SortedRows<int64_t, int64_t, int64_t>(Run_->TakeOutputs(), {0, 2, 3});
    }

    void EndProbe()
    {
        Run_->End(1 - Build_);
        Run_->Run();
    }

    // Feeds a watermark of the probe input, or of the build input.
    void Watermark(uint64_t time, bool probe = true)
    {
        const auto input = probe ? 1 - Build_ : Build_;
        Run_->PushWatermark(time, input);
        Run_->Run();
    }

    const std::vector<std::pair<size_t, uint64_t>>& Watermarks() const
    {
        return Run_->Watermarks();
    }

    void DestroyTask()
    {
        Run_.reset();
    }

    int Released() const
    {
        return Released_;
    }

private:
    TRowSet Batch(size_t input)
    {
        TRowSet batch = Batches_[input];
        batch.Destroy = CountRelease;
        batch.Private = &Released_;
        return batch;
    }

    size_t Build_;
    std::array<TBatch, 2> Batches_ = {TBatch(I64({1, 2}), I64({10, 20})), TBatch(I64({2, 3}), I64({200, 300}))};
    std::array<std::array<uint8_t, 2>, 2> Unmatched_ = {{{1, 0}, {0, 1}}}; // drops key 2
    int Released_ = 0;
    std::optional<NTest::TStageKernelRun> Run_;
};

using TRowJoinRows = TRowsOf<int64_t, int64_t, int64_t>;

} // namespace

// While the build side has no batch ready, probe batches are taken and held, so
// the probe pipeline does not wait for the build. They are probed once the table
// exists, also when the probe side ended first.
TEST_P(RowJoinStage, HoldsProbeBatchesUntilTheTableIsBuilt) {
    for (const auto build : {EJoinBuildSide::Left, EJoinBuildSide::Right}) {
        for (const bool probeEndsFirst : {false, true}) {
            SCOPED_TRACE(testing::Message() << "build " << static_cast<int>(build) << " ends " << probeEndsFirst);
            TRowJoinRun run(GetParam(), build, TestProbeHoldBytes);
            EXPECT_TRUE(run.AddProbe());
            EXPECT_TRUE(run.AddProbe(/*matches=*/false));
            EXPECT_TRUE(run.AddProbe());
            EXPECT_EQ(run.Released(), 0);
            if (probeEndsFirst) {
                run.EndProbe();
            }
            run.FinishBuild();
            EXPECT_EQ(run.Released(), 4) << "the held batches go back once they are probed";
            if (!probeEndsFirst) {
                EXPECT_TRUE(run.AddProbe());
                run.EndProbe();
            }
            EXPECT_EQ(run.Rows(), TRowJoinRows(probeEndsFirst ? 2 : 3, {2, 2, 200}));
        }
    }
}

// A watermark of the probe input waits while the join holds a probe batch taken before it for
// the table, and goes out after that batch's rows; with no batch held it goes out at once.
TEST_P(RowJoinStage, HoldsAProbeWatermarkWhileItHoldsProbeBatches) {
    for (const auto build : {EJoinBuildSide::Left, EJoinBuildSide::Right}) {
        SCOPED_TRACE(testing::Message() << "build " << static_cast<int>(build));
        TRowJoinRun run(GetParam(), build, TestProbeHoldBytes);
        run.Watermark(5);
        EXPECT_EQ(run.Watermarks(), (TWatermarks{{0, 5}}));
        EXPECT_TRUE(run.AddProbe());
        run.Watermark(10);
        EXPECT_EQ(run.Watermarks(), (TWatermarks{{0, 5}}));
        run.FinishBuild();
        EXPECT_EQ(run.Watermarks(), (TWatermarks{{0, 5}, {1, 10}}));
        EXPECT_TRUE(run.AddProbe());
        run.EndProbe();
        EXPECT_EQ(run.Rows(), TRowJoinRows(2, {2, 2, 200}));
    }
}

// The build input is a table, which has no watermark: one there is a plan bug.
TEST_P(RowJoinStage, FailsOnAWatermarkOfTheBuildInput) {
    TRowJoinRun run(GetParam(), EJoinBuildSide::Right, TestProbeHoldBytes);
    ExpectKernelFailure([&] { run.Watermark(10, /*probe=*/false); }, "row join: a watermark on the build input");
}

// The hold is bounded: at the budget the join leaves the probe side alone and
// waits for the build side only, then reads on after the build. The batch that
// crosses the budget is still taken, so also one larger than it; a zero budget
// holds nothing. A string column counts its payload, not its offsets: with them
// the fourth batch of 32 bytes would not go below 100.
TEST_P(RowJoinStage, StopsHoldingProbeBatchesAtTheBudget) {
    struct TCase {
        EJoinBuildSide Build;
        size_t HoldBytes;
        bool StringProbe;
        int Held;
    };
    for (const auto& c : {
        TCase{EJoinBuildSide::Right, 64, false, 2},
        TCase{EJoinBuildSide::Left, 64, false, 2},
        TCase{EJoinBuildSide::Right, 100, true, 4},
        TCase{EJoinBuildSide::Right, 8, false, 1},
        TCase{EJoinBuildSide::Right, 0, false, 0},
    }) {
        SCOPED_TRACE(testing::Message() << "build " << static_cast<int>(c.Build) << " hold " << c.HoldBytes);
        TRowJoinRun run(GetParam(), c.Build, c.HoldBytes, c.StringProbe);
        for (int i = 0; i < c.Held; ++i) {
            EXPECT_TRUE(run.AddProbe()) << "probe batch " << i;
        }
        EXPECT_FALSE(run.AddProbe());
        run.FinishBuild();
        EXPECT_TRUE(run.AddProbe());
        run.EndProbe();
        EXPECT_EQ(run.Rows(), TRowJoinRows(c.Held + 2, {2, 2, 200}));
    }
}

// A query can be torn down while the build is still running, for example after
// an error elsewhere or a satisfied LIMIT. The probe batches the join holds for
// the table must then be released with it.
TEST_P(RowJoinStage, ReleasesHeldProbeBatchesWhenDestroyedBeforeTheBuild) {
    TRowJoinRun run(GetParam(), EJoinBuildSide::Right, TestProbeHoldBytes);
    EXPECT_TRUE(run.AddProbe());
    EXPECT_TRUE(run.AddProbe());
    EXPECT_EQ(run.Released(), 0);
    run.DestroyTask();
    EXPECT_EQ(run.Released(), 2);
}

// A build side of 500,000 rows spans 31 arena blocks of 16,384 rows and fills
// its 2^20-entry table to 0.48. Two million probe keys, three quarters of them
// absent, meet about thirty entries whose salt matches a different key; the
// key comparison must reject those and keep probing.
TEST_P(RowJoinStage, ManyArenaBlocksAndSaltCollisions) {
    constexpr int64_t buildRows = 500000;
    constexpr int64_t probeRows = 2000000;
    constexpr int64_t probeBatchRows = 65536;
    TBatch build(I64(Range(0, buildRows, 2)), I64(Range(0, buildRows, 6)));
    std::vector<TBatch> probes;
    for (int64_t start = 0; start < probeRows; start += probeBatchRows) {
        probes.emplace_back(I64(Range(start, std::min(probeBatchRows, probeRows - start))));
    }

    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), probes[0].Type({"lk"}), build.Type({"rk", "rv"}),
        {{"lk", "rk"}}, EJoinType::Inner);
    int64_t matches = 0;
    int64_t keySum = 0;
    int64_t wrong = 0;
    for (auto& out : RunRowJoin(GetParam(), spec, EJoinBuildSide::Right, Lend(probes), {build})) {
        ASSERT_EQ(out.ColumnCount, 3);
        const auto* c0 = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
        const auto* c1 = reinterpret_cast<const int64_t*>(out.Columns[1].Data);
        const auto* c2 = reinterpret_cast<const int64_t*>(out.Columns[2].Data);
        for (int64_t i = 0; i < out.RowCount; ++i) {
            wrong += c0[i] != c1[i] || c2[i] != 3 * c1[i];
            keySum += c0[i];
        }
        matches += out.RowCount;
        Release(&out);
    }

    EXPECT_EQ(wrong, 0);
    EXPECT_EQ(matches, buildRows);
    EXPECT_EQ(keySum, buildRows * (buildRows - 1)); // the sum of 2i for i < buildRows
}

// A LEFT join that builds its null-supplying right side: every selected
// preserved row comes out with its matches, or once with NULLs for the right
// columns. NULL keys on both sides match nothing, a build key with two rows
// yields two pairs, and the build side's string and nullable payloads read as
// NULL on a padded row. The unselected probe row is not part of the input.
TEST_P(RowJoinStage, LeftOuterPadsUnmatchedProbeRows) {
    auto probe1 = TBatch(I64({1, 0, 2, 7, 1}).Null({1}), Str({"a", "n", "bb", "seven", "z"})).Select({1, 1, 1, 1, 0});
    TBatch probe2(I64({1, 0}).Null({1}), Str({"c", "m"}));
    TBatch build(I64({1, 1, 0, 2, 9}).Null({2}), I64({100, 0, 300, 400, 500}).Null({1}),
        Str({"x", "yy", "null", "", "nine"}).Null({3}));
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), probe1.Type({"lk", "lname"}), build.Type({"rk", "rv", "rs"}),
        {{"lk", "rk"}}, EJoinType::Left);
    const auto rows = SortedRows<int64_t, std::string, int64_t, int64_t, std::string>(
        RunRowJoin(GetParam(), spec, EJoinBuildSide::Right, {probe1, probe2}, {build}));

    const auto null = std::nullopt;
    EXPECT_EQ(rows, (TRowsOf<int64_t, std::string, int64_t, int64_t, std::string>{
        {null, "m", null, null, null},
        {null, "n", null, null, null},
        {1, "a", 1, null, "yy"},
        {1, "a", 1, 100, "x"},
        {1, "c", 1, null, "yy"},
        {1, "c", 1, 100, "x"},
        {2, "bb", 2, 400, null},
        {7, "seven", null, null, null},
    }));
}

// A RIGHT join builds its null-supplying left side. With a two-column key a
// row matches only on both components: a probe row that agrees on one of them
// is padded, and so is one whose nullable component is NULL.
TEST_P(RowJoinStage, RightOuterMultiColumnKeyBuildsLeft) {
    TBatch build(I64({1, 1, 2, 1, 3}), I64({10, 20, 10, 10, 0}).Null({4}), I64({100, 200, 300, 400, 500}));
    TBatch probe(I64({1, 1, 2, 3, 2}), I64({10, 30, 20, 0, 10}).Null({3}), I64({1, 2, 3, 4, 5}));
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), build.Type({"la", "lb", "lv"}), probe.Type({"ra", "rb", "rv"}),
        {{"la", "ra"}, {"lb", "rb"}}, EJoinType::Right);
    const auto rows = SortedRows<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t>(
        RunRowJoin(GetParam(), spec, EJoinBuildSide::Left, {build}, {probe}));

    const auto null = std::nullopt;
    EXPECT_EQ(rows, (TRowsOf<int64_t, int64_t, int64_t, int64_t, int64_t, int64_t>{
        {null, null, null, 1, 30, 2},
        {null, null, null, 2, 20, 3},
        {null, null, null, 3, null, 4},
        {1, 10, 100, 1, 10, 1},
        {1, 10, 400, 1, 10, 1},
        {2, 10, 300, 2, 10, 5},
    }));
}

// An empty build side pads every preserved row; an empty preserved side
// produces nothing.
TEST_P(RowJoinStage, LeftOuterEmptySides) {
    TBatch probe(I64({4, 5, 4}));
    TBatch build(I64({4}), Str({"four"}));
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), probe.Type({"lk"}), build.Type({"rk", "rs"}),
        {{"lk", "rk"}}, EJoinType::Left);
    const auto rows = SortedRows<int64_t, int64_t, std::string>(
        RunRowJoin(GetParam(), spec, EJoinBuildSide::Right, {probe}, {}));
    const auto null = std::nullopt;
    EXPECT_EQ(rows, (TRowsOf<int64_t, int64_t, std::string>{{4, null, null}, {4, null, null}, {5, null, null}}));
    EXPECT_TRUE(RunRowJoin(GetParam(), spec, EJoinBuildSide::Right, {}, {build}).empty());
}

// A SEMI/ANTI join emits each selected left row at most once, whichever side
// it builds. A left build side marks the rows the right stream matches and
// emits them once the stream ends: SEMI the marked rows, ANTI the others. A
// right build side keeps the set of right keys and emits each left row as it
// streams. Key 1 has two left rows and four right rows in two batches, and
// each left row comes out once. A NULL key matches nothing, on either side:
// ANTI emits its left rows, NOT EXISTS style, with their string and nullable
// payloads. Unselected rows of both sides take no part.
TEST_P(RowJoinStage, SemiAntiEmitsEachLeftRowOnceFromEitherBuildSide) {
    TBatch left1(I64({1, 2, 0, 1}).Null({2}), Str({"a", "bb", "n", "c"}), I64({10, 0, 30, 40}).Null({1}));
    auto left2 = TBatch(I64({5, 7, 0, 2}).Null({2}), Str({"e", "z", "m", "d"}), I64({50, 70, 0, 80}).Null({2}))
        .Select({1, 0, 1, 1});
    TBatch right1(I64({1, 1, 0, 9}).Null({2}));
    auto right2 = TBatch(I64({1, 2, 5, 1, 0}).Null({4})).Select({1, 1, 0, 1, 1});

    const auto null = std::nullopt;
    for (auto buildSide : {EJoinBuildSide::Left, EJoinBuildSide::Right}) {
        SCOPED_TRACE(buildSide == EJoinBuildSide::Left ? "build left" : "build right");
        for (auto type : {EJoinType::LeftSemi, EJoinType::LeftAnti}) {
            SCOPED_TRACE(JoinTypeName(type));
            auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
                left1.Type({"lk", "lname", "lv"}), right1.Type({"rk"}), {{"lk", "rk"}}, type);
            const auto rows = SortedRows<int64_t, std::string, int64_t>(
                RunRowJoin(GetParam(), spec, buildSide, {left1, left2}, {right1, right2}));
            using TRows = TRowsOf<int64_t, std::string, int64_t>;
            EXPECT_EQ(rows, type == EJoinType::LeftSemi
                ? (TRows{{1, "a", 10}, {1, "c", 40}, {2, "bb", null}, {2, "d", 80}})
                : (TRows{{null, "m", null}, {null, "n", 30}, {5, "e", 50}}));
        }
    }
}

// Without right rows SEMI emits nothing and ANTI every selected left row,
// NULL keys included; without left rows neither emits anything. Either side
// may be the build side.
TEST_P(RowJoinStage, SemiAntiEmptySides) {
    TBatch left(I64({4, 0, 4}).Null({1}), Str({"x", "y", "z"}), I64({1, 2, 0}).Null({2}));
    TBatch right(I64({4}).Null({}));

    const auto null = std::nullopt;
    for (auto buildSide : {EJoinBuildSide::Left, EJoinBuildSide::Right}) {
        SCOPED_TRACE(buildSide == EJoinBuildSide::Left ? "build left" : "build right");
        for (auto type : {EJoinType::LeftSemi, EJoinType::LeftAnti}) {
            SCOPED_TRACE(JoinTypeName(type));
            auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
                left.Type({"lk", "lname", "lv"}), right.Type({"rk"}), {{"lk", "rk"}}, type);
            const auto rows = SortedRows<int64_t, std::string, int64_t>(
                RunRowJoin(GetParam(), spec, buildSide, {left}, {}));
            using TRows = TRowsOf<int64_t, std::string, int64_t>;
            EXPECT_EQ(rows, type == EJoinType::LeftSemi ? TRows{} : (TRows{{null, "y", 2}, {4, "x", 1}, {4, "z", null}}));
            EXPECT_TRUE(RunRowJoin(GetParam(), spec, buildSide, {}, {right}).empty());
        }
    }
}

// 40,000 unique dense left keys; every third key comes three times on the
// right, in batches that each match it once. Built on the left, the keys fill
// three arena blocks, and the emit scan must read the full ones and the partly
// filled last one; built on the right, the 40,002 duplicated keys do. A SEMI
// row is emitted once however often its key is matched.
TEST_P(RowJoinStage, SemiAntiManyBlocks) {
    constexpr int64_t leftRows = 40000;
    TBatch left(I64(Range(0, leftRows)), I64(Range(0, leftRows, 10)));
    TBatch right(I64(Range(0, (leftRows + 2) / 3, 3)));

    for (auto buildSide : {EJoinBuildSide::Left, EJoinBuildSide::Right}) {
        SCOPED_TRACE(buildSide == EJoinBuildSide::Left ? "build left" : "build right");
        for (auto type : {EJoinType::LeftSemi, EJoinType::LeftAnti}) {
            SCOPED_TRACE(JoinTypeName(type));
            auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
                left.Type({"lk", "lv"}), right.Type({"rk"}), {{"lk", "rk"}}, type);
            TRowsOf<int64_t, int64_t> expected;
            for (int64_t i = 0; i < leftRows; ++i) {
                if ((i % 3 == 0) == (type == EJoinType::LeftSemi)) {
                    expected.emplace_back(i, i * 10);
                }
            }
            // EmitByMark scans the arena in build order; the probe keeps the
            // stream order.
            const auto rows = AllRows<int64_t, int64_t>(
                RunRowJoin(GetParam(), spec, buildSide, {left}, {right, right, right}));
            EXPECT_EQ(rows, expected);
        }
    }
}

// A probe batch is looked up in chunks: NULL keys, unselected rows and a residual on both
// sides of the chunk borders. Build row b matches only probe row 8 * b, and the residual
// accepts it for each third b. The left join pads probe rows, the semi join marks build rows.
TEST_P(RowJoinStage, ProbeBatchOfSeveralChunks) {
    constexpr int64_t probeRows = 5000;
    constexpr int64_t buildRows = 600;
    std::vector<int64_t> nulls, bv;
    std::vector<uint8_t> selection;
    for (int64_t j = 0; j < probeRows; ++j) {
        if (j % 11 == 5) {
            nulls.push_back(j);
        }
        selection.push_back(j % 7 != 3);
    }
    for (int64_t b = 0; b < buildRows; ++b) {
        bv.push_back(8 * b + 1 - b % 3); // below pv = 8 * b when b % 3 == 2
    }
    std::vector<TOptionalPair> padded;
    TRowsOf<int64_t> marked;
    for (int64_t j = 0; j < probeRows; ++j) {
        const int64_t b = j / 8;
        const bool matches = j % 11 != 5 && j % 8 == 0 && b < buildRows && b % 3 == 2;
        if (selection[j]) {
            padded.emplace_back(j, matches ? std::optional(bv[b]) : std::nullopt);
        }
        if (selection[j] && matches) {
            marked.emplace_back(bv[b]);
        }
    }

    auto probe = TBatch(I64(Range(0, probeRows)).Null(nulls), I64(Range(0, probeRows))).Select(selection);
    TBatch build(I64(Range(0, buildRows, 8)), I64(bv));
    const auto& probeType = probe.Type({"pk", "pv"});
    const auto& buildType = build.Type({"bk", "bv"});
    auto left = NKernel::BuildJoinKernelSpec(TestTypes(), probeType, buildType, {{"pk", "bk"}}, EJoinType::Left, ParseExpr("(< bv pv)"));
    const auto leftRows = SortedRows<int64_t, int64_t>(
        RunRowJoin(GetParam(), left, EJoinBuildSide::Right, {probe}, {build}), {1, 3});
    EXPECT_EQ(leftRows, padded);
    auto semi = NKernel::BuildJoinKernelSpec(TestTypes(), buildType, probeType, {{"bk", "pk"}}, EJoinType::LeftSemi, ParseExpr("(< bv pv)"));
    EXPECT_EQ(SortedRows<int64_t>(RunRowJoin(GetParam(), semi, EJoinBuildSide::Left, {build}, {probe}), {1}), marked);
}

// Build rows own their strings (#1065): the build batch is given back once its
// rows are appended, before any probe, and its destroy callback overwrites the
// strings. Its selection drops two rows that would match, as a filter does. The
// key has a string and an integer column; the inner join keeps the string key
// column and a nullable string column as payload, SEMI and ANTI the keys alone.
TEST_P(RowJoinStage, BuildRowsOwnTheirStrings) {
    TBatch left(Str({"a", "a", "b", "c", "b"}), I64({1, 2, 1, 3, 2}), I64({10, 20, 30, 40, 50}));
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
    for (auto type : {EJoinType::Inner, EJoinType::LeftSemi, EJoinType::LeftAnti}) {
        SCOPED_TRACE(JoinTypeName(type));
        auto right = TBatch(Str({"a", "a", "a", "b", "a", "c"}), I64({1, 2, 1, 2, 2, 3}),
            Str({"x", "drop", "yy", "zzz", "", "gone"}).Null({4})).Select({1, 0, 1, 1, 1, 0});
        auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lname", "lk", "lv"}),
            right.Type({"rname", "rk", "rnote"}), {{"lname", "rname"}, {"lk", "rk"}}, type);
        const auto kernels = compiler.CompileRowJoin(spec, /*buildIsLeft=*/false);
        NTest::TStageKernelRun run(
            kernels.Slot, RowJoinStageWords(kernels, EJoinBuildSide::Right, TestProbeHoldBytes), nullptr, 2);
        int released = 0;
        run.Add(right.Once(released), 1);
        run.End(1);
        run.Run();
        EXPECT_EQ(released, 1) << "the build batch is given back before the probe";
        run.Add(left, 0);
        run.End(0);
        run.Run();
        if (type == EJoinType::Inner) {
            const auto rows = SortedRows<int64_t, std::string, std::string>(run.TakeOutputs(), {2, 3, 5});
            EXPECT_EQ(rows, (TRowsOf<int64_t, std::string, std::string>{
                {10, "a", "x"}, {10, "a", "yy"}, {20, "a", std::nullopt}, {50, "b", "zzz"}}));
        } else {
            const auto rows = SortedRows<std::string, int64_t, int64_t>(run.TakeOutputs());
            using TRows = TRowsOf<std::string, int64_t, int64_t>;
            EXPECT_EQ(rows, type == EJoinType::LeftSemi
                ? (TRows{{"a", 1, 10}, {"a", 2, 20}, {"b", 2, 50}})
                : (TRows{{"b", 1, 30}, {"c", 3, 40}}));
        }
    }
}

// The same on the left build side: a RIGHT join gathers the build strings of its
// pairs, an ANTI join emits by mark after the probe, also the row with a NULL key
// part from its NULL-key arena. SEMI emits by mark like ANTI.
TEST_P(RowJoinStage, BuildLeftRowsOwnTheirStrings) {
    TBatch right(Str({"a", "a", "c", "d"}), I64({1, 2, 3, 4}).Null({}), I64({10, 20, 30, 40}).Null({}));
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
    for (auto type : {EJoinType::Right, EJoinType::LeftAnti}) {
        SCOPED_TRACE(JoinTypeName(type));
        auto left = TBatch(Str({"a", "a", "b", "a", "c", "a"}), I64({1, 2, 1, 0, 3, 1}).Null({3}),
            Str({"x", "drop", "yy", "zzz", "", "gone"}).Null({4})).Select({1, 0, 1, 1, 1, 0});
        auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), left.Type({"lname", "lk", "lnote"}),
            right.Type({"rname", "rk", "rv"}), {{"lname", "rname"}, {"lk", "rk"}}, type);
        const auto kernels = compiler.CompileRowJoin(spec, /*buildIsLeft=*/true);
        NTest::TStageKernelRun run(
            kernels.Slot, RowJoinStageWords(kernels, EJoinBuildSide::Left, TestProbeHoldBytes), nullptr, 2);
        int released = 0;
        run.Add(left.Once(released), 0);
        run.End(0);
        run.Run();
        EXPECT_EQ(released, 1) << "the build batch is given back before the probe";
        run.Add(right, 1);
        run.End(1);
        run.Run();
        const auto null = std::nullopt;
        if (type == EJoinType::Right) {
            const auto rows = SortedRows<int64_t, std::string, std::string>(run.TakeOutputs(), {5, 0, 2});
            EXPECT_EQ(rows, (TRowsOf<int64_t, std::string, std::string>{
                {10, "a", "x"}, {20, null, null}, {30, "c", null}, {40, null, null}}));
        } else {
            const auto rows = SortedRows<std::string, int64_t, std::string>(run.TakeOutputs());
            EXPECT_EQ(rows, (TRowsOf<std::string, int64_t, std::string>{{"a", null, "zzz"}, {"b", 1, "yy"}}));
        }
    }
}

namespace {

struct THeldChunksRun {
    std::vector<int64_t> Chunks;
    // The output columns of each row; the third is empty for SEMI and ANTI.
    std::vector<std::array<std::optional<int64_t>, 3>> Rows;
    uint64_t RetainedAtFirstOutput = 0;
    uint64_t RetainedAtEnd = 0;
    int DestroyedProbes = 0;
};

// The probe side is two batches of keys 0..79,999, held while the build side is
// not ready. The build side has the even keys 0..119,998 with values 3 * key.
// Inner and LEFT joins build on the right, SEMI and ANTI on the left. With
// stopAfterFirst, the task is destroyed after its first output batch.
THeldChunksRun RunHeldChunks(EKernelBackend backend, EJoinType type, bool stopAfterFirst = false) {
    const bool buildLeft = type == EJoinType::LeftSemi || type == EJoinType::LeftAnti;
    TBatch buildRows(I64(Range(0, 60000, 2)), I64(Range(0, 60000, 6)));
    std::array probes = {TBatch(I64(Range(0, 40000))), TBatch(I64(Range(40000, 40000)))};
    const auto& keyOnly = probes[0].Type({buildLeft ? "rk" : "lk"});
    const auto& keyValue = buildRows.Type({buildLeft ? "lk" : "rk", buildLeft ? "lv" : "rv"});

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = backend});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
        buildLeft ? keyValue : keyOnly, buildLeft ? keyOnly : keyValue, {{"lk", "rk"}}, type);
    const auto kernels = compiler.CompileRowJoin(spec, buildLeft);
    auto measure = compiler.CompileInstrumentation();
    TOperatorInstrumentation counters;
    counters.Kernel = measure;
    for (bool keyValueSide : {buildLeft, !buildLeft}) {
        counters.Inputs.push_back(TRowSetInstrumentation{
            .Kernel = measure, .Widths = keyValueSide ? std::vector<int64_t>{8, 8} : std::vector<int64_t>{8}});
    }

    THeldChunksRun run;
    {
        const size_t build = buildLeft ? 0 : 1;
        NTest::TStageKernelRun task(
            kernels.Slot,
            RowJoinStageWords(kernels, buildLeft ? EJoinBuildSide::Left : EJoinBuildSide::Right, TestProbeHoldBytes),
            &counters, 2);
        for (auto& probe : probes) {
            task.Add(probe.Once(run.DestroyedProbes), 1 - build);
            EXPECT_TRUE(task.Taken(1 - build));
        }
        task.End(1 - build);
        task.Push(buildRows, build);
        task.End(build);
        auto result = NScheduler::ETaskResult::OK;
        while (result != NScheduler::ETaskResult::FINISHED && !(stopAfterFirst && !run.Chunks.empty())) {
            result = task.Step();
            for (auto& out : task.TakeOutputs()) {
                if (run.Chunks.empty()) {
                    run.RetainedAtFirstOutput = counters.RetainedInputBytes;
                }
                for (int64_t i = 0; i < out.RowCount; ++i) {
                    run.Rows.push_back({ValueAt<int64_t>(out.Columns[0], i), ValueAt<int64_t>(out.Columns[1], i),
                        out.ColumnCount > 2 ? ValueAt<int64_t>(out.Columns[2], i) : std::nullopt});
                }
                run.Chunks.push_back(out.RowCount);
                Release(&out);
            }
        }
        run.RetainedAtEnd = counters.RetainedInputBytes;
    }
    return run;
}

} // namespace

// Held probe batches whose matches span several output batches: each comes out
// one output batch per call, in order. A held probe batch counts as retained
// input until its last match is out; SEMI and ANTI emit by mark at the end.
TEST_P(RowJoinStage, HeldProbeBatchesEmitTheirMatchesBatchByBatch) {
    using TRow = std::array<std::optional<int64_t>, 3>;
    // Both probe batches of 40,000 keys, 8 bytes each, are held at the first output.
    constexpr uint64_t heldBytes = 2 * 40000 * 8;
    struct TCase {
        EJoinType Type;
        std::vector<int64_t> Chunks;
        uint64_t RetainedAtFirstOutput;
    };
    for (const auto& c : {
        TCase{EJoinType::Inner, {16384, 3616, 16384, 3616}, heldBytes},
        TCase{EJoinType::Left, {16384, 16384, 7232, 16384, 16384, 7232}, heldBytes},
        TCase{EJoinType::LeftSemi, {16384, 16384, 7232}, 0},
        TCase{EJoinType::LeftAnti, {16384, 3616}, 0},
    }) {
        SCOPED_TRACE(JoinTypeName(c.Type));
        std::vector<TRow> expected;
        for (int64_t key = 0; key < 120000; ++key) {
            const bool even = key % 2 == 0;
            if (c.Type == EJoinType::Inner && even && key < 80000) {
                expected.push_back({key, key, 3 * key});
            } else if (c.Type == EJoinType::Left && key < 80000) {
                expected.push_back(even ? TRow{key, key, 3 * key} : TRow{key, std::nullopt, std::nullopt});
            } else if (c.Type == EJoinType::LeftSemi && even && key < 80000) {
                expected.push_back({key, 3 * key, std::nullopt});
            } else if (c.Type == EJoinType::LeftAnti && even && key >= 80000) {
                expected.push_back({key, 3 * key, std::nullopt});
            }
        }
        const auto run = RunHeldChunks(GetParam(), c.Type);
        EXPECT_EQ(run.Chunks, c.Chunks);
        ASSERT_EQ(run.Rows.size(), expected.size());
        // The first probe batch's rows (keys below 40,000) come out before the
        // second's; within a batch the order is the kernel's.
        auto rows = run.Rows;
        const auto firstBatch = std::count_if(expected.begin(), expected.end(),
            [](const TRow& row) { return *row[0] < 40000; });
        EXPECT_TRUE(std::all_of(rows.begin(), rows.begin() + firstBatch,
            [](const TRow& row) { return *row[0] < 40000; }));
        std::sort(rows.begin(), rows.end());
        const auto mismatch = std::mismatch(rows.begin(), rows.end(), expected.begin());
        EXPECT_TRUE(mismatch.first == rows.end()) << "first different row: key "
            << (*mismatch.first)[0].value_or(-1) << ", expected key " << (*mismatch.second)[0].value_or(-1);
        EXPECT_EQ(run.RetainedAtFirstOutput, c.RetainedAtFirstOutput);
        EXPECT_EQ(run.RetainedAtEnd, 0u);
        EXPECT_EQ(run.DestroyedProbes, 2);
    }
}

// A consumer that stops early (LIMIT, cancel) destroys the task while it holds a probed batch with matches left and another probe batch: both are
// released once.
TEST_P(RowJoinStage, ReleasesHeldProbeBatchesWhenDestroyedMidway) {
    for (auto type : {EJoinType::Inner, EJoinType::Left}) {
        SCOPED_TRACE(JoinTypeName(type));
        const auto run = RunHeldChunks(GetParam(), type, /*stopAfterFirst=*/true);
        EXPECT_EQ(run.Chunks, std::vector<int64_t>{16384});
        EXPECT_EQ(run.RetainedAtEnd, 2u * 40000u * 8u);
        EXPECT_EQ(run.DestroyedProbes, 2);
    }
}

// The row join table marks only the build rows of a SEMI/ANTI join, so it
// cannot build the preserved side of an outer join.
TEST_P(RowJoinStage, RejectsJoinsItCannotStream) {
    const auto& leftType = TBatch(I64({}), I64({})).Type({"lk", "lv"});
    const auto& rightType = TBatch(I64({}), I64({})).Type({"rk", "rv"});
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = [&](EJoinType type) {
        return NKernel::BuildJoinKernelSpec(TestTypes(),
            leftType, rightType, {{"lk", "rk"}}, type, nullptr);
    };
    EXPECT_THROW(compiler.CompileRowJoin(spec(EJoinType::Left), /*buildIsLeft=*/true),
        NQumir::TError);
    EXPECT_THROW(compiler.CompileRowJoin(spec(EJoinType::Right), /*buildIsLeft=*/false),
        NQumir::TError);
    EXPECT_THROW(compiler.CompileRowJoin(spec(EJoinType::Full), /*buildIsLeft=*/false),
        NQumir::TError);
}

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
