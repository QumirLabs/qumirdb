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
#include <qdb/plan/types/nullable.h>

#include "stage_kernel_test_util.h"
#include "test_types.h"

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

bool MaskBit(const TColumn& col, int64_t row) {
    return ((col.Mask[row / 8] >> (row % 8)) & 1) != 0;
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
    return NTest::RunKernelTaskPorts(
        kernels.Slot, JoinStageWords(kernels, type, build), {std::move(left), std::move(right)});
}

// A fixed-width value of an output row, NULL as nullopt.
template <class T>
std::optional<T> ValueAt(const TColumn& column, int64_t row) {
    if (column.Mask && !MaskBit(column, row)) {
        return std::nullopt;
    }
    return reinterpret_cast<const T*>(column.Data)[row];
}

// The rows of every output as read(output, row); releases the outputs.
template <class TRead>
auto OutputBatches(std::vector<TRowSet> outputs, TRead read) {
    std::vector<std::vector<std::invoke_result_t<TRead, const TRowSet&, int64_t>>> batches;
    for (auto& output : outputs) {
        EXPECT_EQ(output.Selection, nullptr);
        auto& rows = batches.emplace_back();
        for (int64_t row = 0; row < output.RowCount; ++row) {
            rows.push_back(read(output, row));
        }
        Release(&output);
    }
    return batches;
}

// The same rows of all outputs, sorted.
template <class TRead>
auto OutputRows(std::vector<TRowSet> outputs, TRead read) {
    std::vector<std::invoke_result_t<TRead, const TRowSet&, int64_t>> rows;
    for (auto& batch : OutputBatches(std::move(outputs), read)) {
        rows.insert(rows.end(), batch.begin(), batch.end());
    }
    std::ranges::sort(rows);
    return rows;
}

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

TEST_F(JoinKernel, PairBufferLayout) {
    const NQumir::NAst::TStructType* pairBuffer = nullptr;
    const NQumir::NAst::TStructType* joinTable = nullptr;
    for (const auto& type : NQumir::NRegistry::QumirDbExternalTypes(NQdb::TestTypes())) {
        if (type.Name == "PairBuffer") {
            pairBuffer = NQumir::NAst::TMaybeType<NQumir::NAst::TStructType>(type.Type).Cast();
        } else if (type.Name == "RowTable") {
            joinTable = NQumir::NAst::TMaybeType<NQumir::NAst::TStructType>(type.Type).Cast();
        }
    }
    ASSERT_NE(pairBuffer, nullptr);
    ASSERT_EQ(pairBuffer->Fields.size(), 3u);
    EXPECT_EQ(pairBuffer->Fields[2].first, "Data");
    // The symmetric join reuses HashTable; the row join table (join_rows.oz)
    // has its own entry table type.
    ASSERT_NE(joinTable, nullptr);
    ASSERT_EQ(joinTable->Fields.size(), 6u);
    EXPECT_EQ(joinTable->Fields[0].first, "Entries");
}

TEST_F(JoinKernel, MaterializeLibraryMarksPhysicalWorkersCacheable) {
    NKernel::TQueryModules modules(TestTypes(), TestModuleBase());
    auto library = NKernel::BuildJoinKernelLibrary(modules);
    ASSERT_TRUE(library) << library.error().ToString();

    std::unordered_map<std::string, NQumir::TIntrusivePtr<NQumir::NAst::TFunDecl>> functions;
    for (const auto& stmt : *library) {
        auto fun = NQumir::NAst::TMaybeNode<NQumir::NAst::TFunDecl>(stmt);
        if (fun) {
            functions.emplace(fun.Cast()->Name, fun.Cast());
        }
    }

    for (
        const auto* name :
        {
            "jt_materialize_bool_column",
            "jt_materialize_binint_column",
            "jt_materialize_string_column",
        })
    {
        ASSERT_TRUE(functions.contains(name)) << name;
        EXPECT_TRUE(functions.at(name)->Cacheable) << name;
    }
    ASSERT_TRUE(functions.contains("jt_materialize_fixed_column"));
    EXPECT_FALSE(functions.at("jt_materialize_fixed_column")->GenericParams.empty());
}

TEST_F(JoinKernel, LibrariesKeepGrowthWithoutRowTableTeardown) {
    NKernel::TQueryModules modules(TestTypes(), TestModuleBase());
    for (const auto build : {
            NKernel::BuildJoinKernelLibrary,
            NKernel::BuildCrossJoinKernelLibrary,
            NKernel::BuildRowJoinKernelLibrary}) {
        auto library = build(modules);
        ASSERT_TRUE(library) << library.error().ToString();
        std::unordered_set<std::string> functions;
        for (const auto& stmt : *library) {
            auto fun = NQumir::NAst::TMaybeNode<NQumir::NAst::TFunDecl>(stmt);
            if (fun) {
                functions.insert(fun.Cast()->Name);
            }
        }
        for (const auto* name : {"ra_destroy", "rt_destroy"}) {
            EXPECT_FALSE(functions.contains(name)) << name;
        }
        EXPECT_TRUE(functions.contains("aht_rehash"));
        EXPECT_TRUE(functions.contains("jb_append"));
        EXPECT_TRUE(functions.contains("pb_push"));
        if (build == NKernel::BuildRowJoinKernelLibrary) {
            // Scratch growth still releases its previous allocation in-kernel.
            EXPECT_TRUE(functions.contains("rt_scratch_destroy"));
        }
    }
}

TEST_F(CompileJoin, ProducesWorkingInnerJoinKernels) {
    using namespace NQumir::NAst;
    auto i64 = [] {
        return TestTypes().MakeInteger(TIntegerType::I64);
    };
    const auto& leftType = *TestTypes().MakeStruct({{"lv", i64()}, {"lk", i64()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rv", i64()}, {"rk", i64()}});

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoin(spec);

    std::vector<int64_t> lkeys = {1, 2, 1};
    std::vector<int64_t> rkeys = {1, 1, 3};
    std::vector<int64_t> lvalues = {10, 20, 30};
    std::vector<int64_t> rvalues = {100, 200, 300};
    auto makeBatch =
        [](std::vector<int64_t>& keys, std::vector<int64_t>& values, std::vector<TColumn>& cols) {
            cols = {
                TColumn{.Data = reinterpret_cast<char*>(values.data())},
                TColumn{.Data = reinterpret_cast<char*>(keys.data())},
            };
            return TRowSet{
                .ColumnCount = 2,
                .RowCount = static_cast<int64_t>(keys.size()),
                .Columns = cols.data(),
                .RefCount = 1,
            };
        };
    std::vector<TColumn> lcols, rcols;
    TRowSet lbatch = makeBatch(lkeys, lvalues, lcols);
    TRowSet rbatch = makeBatch(rkeys, rvalues, rcols);

    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = OutputRows(RunJoinStage(kernels, EJoinType::Inner, build, {lbatch}, {rbatch}),
            [](const TRowSet& out, int64_t row) {
                return TOptionalPair{ValueAt<int64_t>(out.Columns[0], row), ValueAt<int64_t>(out.Columns[2], row)};
            });
        EXPECT_EQ(rows, (std::vector<TOptionalPair>{{10, 100}, {10, 200}, {30, 100}, {30, 200}}));
    }
}

TEST_F(CompileJoin, NormalizesNullableResidualIfBranch) {
    using namespace NQumir::NAst;
    auto i64 = [] {
        return TestTypes().MakeInteger(TIntegerType::I64);
    };
    auto f64 = [] {
        return TestTypes().MakeFloat();
    };
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64()}, {"lv", f64()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64()}, {"rv", MakeNullableType(TestTypes(), f64())}});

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
    using namespace NQumir::NAst;
    auto i64 = [] {
        return TestTypes().MakeInteger(TIntegerType::I64);
    };
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64()}, {"lv", i64()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64()}, {"rv", i64()}});
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});

    std::vector<int64_t> lk = {1, 2};
    std::vector<int64_t> lv = {5, 5};
    std::vector<int64_t> rk = {1, 2};
    std::vector<int64_t> rv = {9, 1};
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(lk.data())},
        TColumn{.Data = reinterpret_cast<char*>(lv.data())},
    };
    std::vector<TColumn> rcols = {
        TColumn{.Data = reinterpret_cast<char*>(rk.data())},
        TColumn{.Data = reinterpret_cast<char*>(rv.data())},
    };
    const TRowSet lbatch{.ColumnCount = 2, .RowCount = 2, .Columns = lcols.data(), .RefCount = 1};
    const TRowSet rbatch{.ColumnCount = 2, .RowCount = 2, .Columns = rcols.data(), .RefCount = 1};

    for (auto type : {EJoinType::Left, EJoinType::Right}) {
        SCOPED_TRACE(static_cast<int>(type));
        auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
            leftType,
            rightType,
            {{"lk", "rk"}},
            type,
            ParseExpr("(< lv rv)"));
        auto kernels = compiler.CompileJoin(spec);
        EXPECT_THROW(RunJoinStage(kernels, type, EJoinBuildSide::Auto, {lbatch}, {rbatch}), std::logic_error);

        const auto preserved = type == EJoinType::Left ? EJoinBuildSide::Left : EJoinBuildSide::Right;
        const auto rows = OutputRows(RunJoinStage(kernels, type, preserved, {lbatch}, {rbatch}),
            [](const TRowSet& out, int64_t row) {
                return TOptionalPair{ValueAt<int64_t>(out.Columns[0], row), ValueAt<int64_t>(out.Columns[2], row)};
            });
        EXPECT_EQ(rows, type == EJoinType::Left
            ? (std::vector<TOptionalPair>{{1, 1}, {2, std::nullopt}})
            : (std::vector<TOptionalPair>{{std::nullopt, 2}, {1, 1}}));
    }
}

TEST_F(CompileJoinHash, ProducesMatchingSideHashes) {
    using namespace NQumir::NAst;
    auto i64 = [] {
        return TestTypes().MakeInteger(TIntegerType::I64);
    };
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64()}, {"lv", i64()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rv", i64()}, {"rk", i64()}});

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoinHash(spec);

    std::vector<int64_t> lkeys = {1, 2, 1, 4};
    std::vector<int64_t> lvalues = {10, 20, 30, 40};
    std::vector<int64_t> rvalues = {100, 200, 300, 400};
    std::vector<int64_t> rkeys = {1, 3, 2, 1};
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(lkeys.data())},
        TColumn{.Data = reinterpret_cast<char*>(lvalues.data())},
    };
    std::vector<TColumn> rcols = {
        TColumn{.Data = reinterpret_cast<char*>(rvalues.data())},
        TColumn{.Data = reinterpret_cast<char*>(rkeys.data())},
    };
    TRowSet lbatch{
        .ColumnCount = 2,
        .RowCount = static_cast<int64_t>(lkeys.size()),
        .Columns = lcols.data(),
        .RefCount = 1,
    };
    TRowSet rbatch{
        .ColumnCount = 2,
        .RowCount = static_cast<int64_t>(rkeys.size()),
        .Columns = rcols.data(),
        .RefCount = 1,
    };

    std::vector<uint64_t> leftHashes(lkeys.size(), 0);
    std::vector<uint64_t> rightHashes(rkeys.size(), 0);
    ASSERT_TRUE(kernels.Left(&lbatch, leftHashes.data()));
    ASSERT_TRUE(kernels.Right(&rbatch, rightHashes.data()));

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
    using namespace NQumir::NAst;
    auto i32 = [] { return MakeNullableType(TestTypes(), TestTypes().MakeInteger(TIntegerType::I32)); };
    auto f64 = [] { return TestTypes().MakeFloat(TFloatType::F64); };
    auto i64 = [] { return TestTypes().MakeInteger(TIntegerType::I64); };
    auto d15 = [] { return MakeDecimalType(TestTypes(), {15, 2}); };
    const auto& leftType = *TestTypes().MakeStruct({{"li", i32()}, {"lf", f64()}, {"ll", i64()}, {"ld", d15()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rl", i64()}, {"rf", f64()}, {"ri", i32()}, {"rd", d15()}});
    std::vector<int32_t> ri = {5, -7, 100, 3};
    std::vector<double> rf = {1.0, 2.0, 3.0, 4.0};
    std::vector<int64_t> rl = {10, 20, 30, 40};
    // Unscaled, as Parquet statistics hold a DECIMAL.
    std::vector<int64_t> rd = {150, -250, 999, 7};
    // Row 1 is NULL; row 2 is not selected.
    uint8_t valid = 0b1101;
    std::vector<uint8_t> selection = {1, 1, 0, 1};
    std::vector<TColumn> cols = {
        TColumn{.Data = reinterpret_cast<char*>(rl.data())},
        TColumn{.Data = reinterpret_cast<char*>(rf.data())},
        TColumn{.Data = reinterpret_cast<char*>(ri.data()), .Mask = &valid},
        TColumn{.Data = reinterpret_cast<char*>(rd.data())},
    };
    TRowSet batch{.ColumnCount = 4, .RowCount = 4, .Columns = cols.data(), .Selection = selection.data(), .RefCount = 1};

    for (const bool nullsEqual : {false, true}) {
        SCOPED_TRACE(nullsEqual);
        auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
            leftType, rightType, {{"li", "ri"}, {"lf", "rf"}, {"ll", "rl"}, {"ld", "rd"}}, EJoinType::Inner);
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
    using namespace NQumir::NAst;
    auto f32 = [] { return TestTypes().MakeFloat(TFloatType::F32); };
    auto i32 = [] { return TestTypes().MakeInteger(TIntegerType::I32); };
    auto i64 = [] { return TestTypes().MakeInteger(TIntegerType::I64); };
    const auto& leftType = *TestTypes().MakeStruct({{"lf", f32()}, {"li", i32()}, {"ll", i64()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rf", f32()}, {"ri", i32()}, {"rl", i64()}});

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
        leftType, rightType, {{"lf", "rf"}, {"li", "ri"}, {"ll", "rl"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoinHash(spec);

    const float nan1 = std::numeric_limits<float>::quiet_NaN();
    const float nan2 = std::bit_cast<float>(UINT32_C(0x7f800001));
    std::vector<float> lf = {0.0f, 1.5f, nan1, 1.5f};
    std::vector<float> rf = {-0.0f, 1.5f, nan2, -1.5f};
    std::vector<int32_t> li = {7, 7, 7, 7};
    std::vector<int64_t> ll = {9, 9, 9, 9};
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(lf.data())},
        TColumn{.Data = reinterpret_cast<char*>(li.data())},
        TColumn{.Data = reinterpret_cast<char*>(ll.data())},
    };
    std::vector<TColumn> rcols = {
        TColumn{.Data = reinterpret_cast<char*>(rf.data())},
        TColumn{.Data = reinterpret_cast<char*>(li.data())},
        TColumn{.Data = reinterpret_cast<char*>(ll.data())},
    };
    TRowSet lbatch{.ColumnCount = 3, .RowCount = 4, .Columns = lcols.data(), .RefCount = 1};
    TRowSet rbatch{.ColumnCount = 3, .RowCount = 4, .Columns = rcols.data(), .RefCount = 1};
    std::vector<uint64_t> leftHashes(4, 0);
    std::vector<uint64_t> rightHashes(4, 0);
    ASSERT_TRUE(kernels.Left(&lbatch, leftHashes.data()));
    ASSERT_TRUE(kernels.Right(&rbatch, rightHashes.data()));

    EXPECT_EQ(leftHashes[0], rightHashes[0]); // +0.0 and -0.0
    EXPECT_EQ(leftHashes[1], rightHashes[1]);
    EXPECT_EQ(leftHashes[2], rightHashes[2]); // two NaN payloads
    EXPECT_NE(leftHashes[3], rightHashes[3]); // 1.5 and -1.5
    EXPECT_NE(leftHashes[0], leftHashes[1]);
}

// Hash equality alone is not enough: the key compare must also treat signed
// zeroes and NaN payloads as equal.
TEST_F(CompileJoin, F32KeyMatchesSignedZeroAndNaN) {
    using namespace NQumir::NAst;
    auto f32 = [] { return TestTypes().MakeFloat(TFloatType::F32); };
    auto i64 = [] { return TestTypes().MakeInteger(TIntegerType::I64); };
    const auto& leftType = *TestTypes().MakeStruct({{"lv", i64()}, {"lk", f32()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rv", i64()}, {"rk", f32()}});

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoin(spec);

    const float nan1 = std::numeric_limits<float>::quiet_NaN();
    const float nan2 = std::bit_cast<float>(UINT32_C(0x7f800001));
    std::vector<float> lkeys = {0.0f, 1.5f, nan1, 2.5f};
    std::vector<float> rkeys = {-0.0f, nan2, 1.5f, -1.5f};
    std::vector<int64_t> lvalues = {10, 20, 30, 40};
    std::vector<int64_t> rvalues = {100, 200, 300, 400};
    auto makeBatch = [](std::vector<float>& keys, std::vector<int64_t>& values,
                        std::vector<TColumn>& cols) {
        cols = {
            TColumn{.Data = reinterpret_cast<char*>(values.data())},
            TColumn{.Data = reinterpret_cast<char*>(keys.data())},
        };
        return TRowSet{
            .ColumnCount = 2,
            .RowCount = static_cast<int64_t>(keys.size()),
            .Columns = cols.data(),
            .RefCount = 1,
        };
    };
    std::vector<TColumn> lcols, rcols;
    TRowSet lbatch = makeBatch(lkeys, lvalues, lcols);
    TRowSet rbatch = makeBatch(rkeys, rvalues, rcols);

    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = OutputRows(RunJoinStage(kernels, EJoinType::Inner, build, {lbatch}, {rbatch}),
            [](const TRowSet& out, int64_t row) {
                return TOptionalPair{ValueAt<int64_t>(out.Columns[0], row), ValueAt<int64_t>(out.Columns[2], row)};
            });
        // +0.0 = -0.0, 1.5 = 1.5, nan1 = nan2.
        EXPECT_EQ(rows, (std::vector<TOptionalPair>{{10, 100}, {20, 300}, {30, 200}}));
    }
}

namespace {

// Join kernels for lk = rk over one i64 key column a side. A row outside the
// selection has no hash, so every hash buffer starts as NoHash_ everywhere.
class JoinKeyHash : public testing::Test {
protected:
    struct TSide {
        std::vector<int64_t> Keys;
        std::vector<uint8_t> Selection; // empty = no selection
        TColumn Column{};
        std::vector<uint64_t> Hashes;
        TRowSet Batch{};
    };

    void SetUp() override {
        using namespace NQumir::NAst;
        auto i64 = [] {
            return TestTypes().MakeInteger(TIntegerType::I64);
        };
        const auto& leftType = *TestTypes().MakeStruct({{"lk", i64()}});
        const auto& rightType = *TestTypes().MakeStruct({{"rk", i64()}});
        Spec_ = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner);
        Hash_ = TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}).CompileJoinHash(Spec_);
    }

    // Hashes the side with its own kernel and attaches the result to the batch.
    void Prepare(TSide& side, const TJoinHashKernels::TDispatch& hash) {
        side.Column = TColumn{.Data = reinterpret_cast<char*>(side.Keys.data())};
        side.Hashes.assign(side.Keys.size(), NoHash_);
        side.Batch = TRowSet{
            .ColumnCount = 1,
            .RowCount = static_cast<int64_t>(side.Keys.size()),
            .Columns = &side.Column,
            .Selection = side.Selection.empty() ? nullptr : side.Selection.data(),
            .RefCount = 1,
        };
        ASSERT_TRUE(hash(&side.Batch, side.Hashes.data()));
        side.Batch.Hash = side.Hashes.data();
    }

    std::vector<uint64_t> LeftHashes(std::vector<uint8_t> selection) {
        TSide side{.Keys = {1, 2, 3, 4, 5, 6}, .Selection = std::move(selection)};
        Prepare(side, Hash_.Left);
        return side.Hashes;
    }

    const uint64_t NoHash_ = 0x5a5a5a5a5a5a5a5aULL;
    NKernel::TOperatorKernelSpec Spec_;
    TJoinHashKernels Hash_;
};

} // namespace

TEST_F(JoinKeyHash, SparseSelectionHashesOnlySelectedRows) {
    const auto all = LeftHashes({});
    const std::vector<uint8_t> selection = {0xff, 0, 1, 0, 0, 2};
    const auto sparse = LeftHashes(selection);
    for (size_t row = 0; row < selection.size(); ++row) {
        EXPECT_EQ(sparse[row], selection[row] ? all[row] : NoHash_) << row;
    }
}

TEST_F(JoinKeyHash, EmptySelectionWritesNoHash) {
    EXPECT_EQ(LeftHashes({0, 0, 0, 0, 0, 0}), std::vector<uint64_t>(6, NoHash_));
}

TEST_F(JoinKeyHash, FullSelectionMatchesNoSelection) {
    const auto all = LeftHashes({});
    EXPECT_EQ(std::ranges::count(all, NoHash_), 0);
    EXPECT_EQ(LeftHashes({1, 0xff, 2, 1, 0xff, 3}), all);
}

// The join reads the hash of a selected row only, so the rows that the hash
// kernel skipped do not show up in the result.
TEST_F(JoinKeyHash, JoinWithPrecomputedHashesSkipsUnselectedRows) {
    TSide left{.Keys = {1, 2, 1, 3}, .Selection = {1, 0, 0xff, 1}};
    TSide right{.Keys = {1, 2, 3, 1}, .Selection = {0, 1, 1, 0xff}};
    Prepare(left, Hash_.Left);
    Prepare(right, Hash_.Right);

    Spec_.HasPrecomputedHash = {true, true};
    auto kernels = TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}).CompileJoin(Spec_);
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = OutputRows(RunJoinStage(kernels, EJoinType::Inner, build, {left.Batch}, {right.Batch}),
            [](const TRowSet& out, int64_t row) {
                return TOptionalPair{ValueAt<int64_t>(out.Columns[0], row), ValueAt<int64_t>(out.Columns[1], row)};
            });
        EXPECT_EQ(rows, (std::vector<TOptionalPair>{{1, 1}, {1, 1}, {3, 3}}));
    }
}

TEST_F(CompileJoin, AcceptsStringKeyAndRejectsUnsupportedSpecs) {
    using namespace NQumir::NAst;
    auto i64 = [] {
        return TestTypes().MakeInteger(TIntegerType::I64);
    };
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});

    const auto& strLeft = *TestTypes().MakeStruct({{"lk", TestTypes().Make<TStringType>()}});
    const auto& strRight = *TestTypes().MakeStruct({{"rk", TestTypes().Make<TStringType>()}});
    auto stringSpec =
        NKernel::BuildJoinKernelSpec(TestTypes(), strLeft, strRight, {{"lk", "rk"}}, EJoinType::Inner);
    EXPECT_NO_THROW(compiler.CompileJoin(stringSpec));

    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64()}});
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
    using namespace NQumir::NAst;
    auto key = MakeNullableType(TestTypes(), TestTypes().MakeInteger(TIntegerType::I32));
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", key}, {"lv", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", key}, {"rv", i64}});

    // Batches of keys in [0, domain), about every 7th NULL, and values that
    // name their rows.
    struct TSide {
        std::vector<std::vector<int32_t>> Keys;
        std::vector<std::vector<uint8_t>> Masks;
        std::vector<std::vector<int64_t>> Values;
        std::vector<std::array<TColumn, 2>> Columns;
        std::vector<std::optional<int32_t>> AllKeys;
        std::vector<int64_t> AllValues;

        std::vector<TRowSet> Batches() {
            std::vector<TRowSet> batches;
            Columns.resize(Keys.size());
            for (size_t batch = 0; batch < Keys.size(); ++batch) {
                Columns[batch] = {
                    TColumn{.Data = reinterpret_cast<char*>(Keys[batch].data()), .Mask = Masks[batch].data()},
                    TColumn{.Data = reinterpret_cast<char*>(Values[batch].data())},
                };
                batches.push_back(TRowSet{
                    .ColumnCount = 2,
                    .RowCount = static_cast<int64_t>(Keys[batch].size()),
                    .Columns = Columns[batch].data(),
                    .RefCount = 1,
                });
            }
            return batches;
        }
    };
    uint32_t seed = 12345;
    auto rnd = [&] {
        seed = (seed * 1103515245u + 12345u) & 0x7fffffffu;
        return seed;
    };
    auto makeSide = [&](size_t batches, size_t rows, uint32_t domain, int64_t firstValue) {
        TSide side;
        for (size_t batch = 0; batch < batches; ++batch) {
            auto& keys = side.Keys.emplace_back();
            auto& mask = side.Masks.emplace_back((rows + 7) / 8, 0);
            auto& values = side.Values.emplace_back();
            for (size_t row = 0; row < rows; ++row) {
                const bool null = rnd() % 7 == 0;
                keys.push_back(static_cast<int32_t>(rnd() % domain));
                if (!null) {
                    mask[row / 8] |= static_cast<uint8_t>(1u << (row % 8));
                }
                values.push_back(firstValue + static_cast<int64_t>(side.AllValues.size()));
                side.AllKeys.push_back(null ? std::nullopt : std::optional(keys.back()));
                side.AllValues.push_back(values.back());
            }
        }
        return side;
    };
    auto left = makeSide(3, 100, 40, 0);
    auto right = makeSide(2, 150, 50, 1000);

    auto expected = [&](EJoinType type) {
        std::vector<TOptionalPair> rows;
        std::vector<bool> rightMatched(right.AllKeys.size());
        for (size_t l = 0; l < left.AllKeys.size(); ++l) {
            bool matched = false;
            for (size_t r = 0; r < right.AllKeys.size(); ++r) {
                if (!left.AllKeys[l] || left.AllKeys[l] != right.AllKeys[r]) {
                    continue;
                }
                matched = true;
                rightMatched[r] = true;
                if (type != EJoinType::LeftSemi && type != EJoinType::LeftAnti) {
                    rows.emplace_back(left.AllValues[l], right.AllValues[r]);
                }
            }
            const bool padded = !matched && (type == EJoinType::Left || type == EJoinType::Full);
            const bool kept = type == (matched ? EJoinType::LeftSemi : EJoinType::LeftAnti);
            if (padded || kept) {
                rows.emplace_back(left.AllValues[l], std::nullopt);
            }
        }
        for (size_t r = 0; r < right.AllKeys.size(); ++r) {
            if (!rightMatched[r] && (type == EJoinType::Right || type == EJoinType::Full)) {
                rows.emplace_back(std::nullopt, right.AllValues[r]);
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
        auto kernels = compiler.CompileJoin(
            NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, type));
        const bool leftOnly = type == EJoinType::LeftSemi || type == EJoinType::LeftAnti;
        const auto want = expected(type);
        for (const auto build : AllBuildSides) {
            SCOPED_TRACE(testing::Message() << "type " << static_cast<int>(type) << " build " << static_cast<int>(build));
            const auto rows = OutputRows(RunJoinStage(kernels, type, build, left.Batches(), right.Batches()),
                [leftOnly](const TRowSet& out, int64_t row) {
                    return TOptionalPair{
                        ValueAt<int64_t>(out.Columns[1], row),
                        leftOnly ? std::nullopt : ValueAt<int64_t>(out.Columns[3], row)};
                });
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
        using namespace NQumir::NAst;
        auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
        const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}, {"lv", i64}});
        const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}, {"rv", i64}});
        TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = backend});
        Hash = compiler.CompileJoin(
            NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner));
        Cross = compiler.CompileCrossJoin(NKernel::BuildCrossJoinKernelSpec(TestTypes(), leftType, rightType));
    }

    TRowSet Batch()
    {
        return TRowSet{.ColumnCount = 2, .RowCount = 2, .Columns = Columns.data(), .RefCount = 1};
    }

    NTest::TStageKernelRun HashRun(EJoinBuildSide build) const
    {
        return NTest::TStageKernelRun(Hash.Slot, JoinStageWords(Hash, EJoinType::Inner, build), nullptr, 2);
    }

    TJoinKernels Hash;
    TGeneratedKernel Cross;
    std::vector<int64_t> Keys = {1, 2};
    std::vector<int64_t> Values = {10, 20};
    std::array<TColumn, 2> Columns = {
        TColumn{.Data = reinterpret_cast<char*>(Keys.data())},
        TColumn{.Data = reinterpret_cast<char*>(Values.data())},
    };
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
        run.Add(join.Batch(), 0);
        run.End(0);
        run.Run();
        run.Add(join.Batch(), 1);
        run.PushWatermark(10, 1);
        run.Run();
        run.Add(join.Batch(), 1);
        run.End(1);
        run.Run();
        EXPECT_EQ(run.Watermarks(), (TWatermarks{{1, 10}}));
        EXPECT_EQ(OutputCount(run), 2u);
    }
    {
        SCOPED_TRACE("symmetric");
        auto run = join.HashRun(EJoinBuildSide::Auto);
        run.Add(join.Batch(), 1);
        run.PushWatermark(10, 1);
        run.Run();
        run.PushWatermark(5, 0);
        run.Run();
        run.Add(join.Batch(), 0);
        EXPECT_EQ(run.Watermarks(), (TWatermarks{}));
        run.End(0);
        run.Run();
        EXPECT_EQ(run.Watermarks(), (TWatermarks{{1, 10}}));
        run.Add(join.Batch(), 1);
        run.End(1);
        run.Run();
        EXPECT_EQ(run.Watermarks(), (TWatermarks{{1, 10}}));
        EXPECT_EQ(OutputCount(run), 2u);
    }
    {
        SCOPED_TRACE("cross join");
        NTest::TStageKernelRun run(
            join.Cross.Slot, CrossJoinStageWords(EJoinType::Inner, /*streamRight=*/true, 100), nullptr, 2);
        run.Add(join.Batch(), 0);
        run.End(0);
        run.Run();
        run.Add(join.Batch(), 1);
        run.PushWatermark(10, 1);
        run.Run();
        run.Add(join.Batch(), 1);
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

INSTANTIATE_TEST_SUITE_P(Backends, JoinKernelTask, testing::Values(
    EKernelBackend::Llvm,
#ifdef QUMIR_ENABLE_TPDE
    EKernelBackend::Tpde,
#endif
    EKernelBackend::Vm));

TEST_F(JoinMaterialize, GathersFixedAndStringColumnsWithNullPadding) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    auto i32 = TestTypes().MakeInteger(TIntegerType::I32);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}, {"lname", TestTypes().Make<TStringType>()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}, {"rv", i32}});

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Left);
    auto kernels = compiler.CompileJoin(spec);

    // Left: 3 rows with a string payload column.
    std::vector<int64_t> lk = {1, 2, 3};
    std::string lnameBytes = "abb"; // "a", "bb", ""
    std::vector<int64_t> lnameOffsets = {0, 1, 3, 3};
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(lk.data())},
        TColumn{.Data = lnameBytes.data(), .Offsets = lnameOffsets.data(), .OffsetWidth = 8},
    };
    TRowSet lbatch{.ColumnCount = 2, .RowCount = 3, .Columns = lcols.data(), .RefCount = 1};

    // Right: 2 rows with an i32 payload column.
    std::vector<int64_t> rk = {1, 2};
    std::vector<int32_t> rv = {10, 20};
    std::vector<TColumn> rcols = {
        TColumn{.Data = reinterpret_cast<char*>(rk.data())},
        TColumn{.Data = reinterpret_cast<char*>(rv.data())},
    };
    TRowSet rbatch{.ColumnCount = 2, .RowCount = 2, .Columns = rcols.data(), .RefCount = 1};

    using TRow = std::tuple<std::optional<int64_t>, std::string, std::optional<int64_t>, std::optional<int32_t>>;
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = OutputRows(RunJoinStage(kernels, EJoinType::Left, build, {lbatch}, {rbatch}),
            [](const TRowSet& out, int64_t row) {
                EXPECT_EQ(out.ColumnCount, 4);
                EXPECT_EQ(out.Columns[1].OffsetWidth, 8);
                const auto* offsets = static_cast<const int64_t*>(out.Columns[1].Offsets);
                return TRow{
                    ValueAt<int64_t>(out.Columns[0], row),
                    std::string(out.Columns[1].Data + offsets[row], out.Columns[1].Data + offsets[row + 1]),
                    ValueAt<int64_t>(out.Columns[2], row),
                    ValueAt<int32_t>(out.Columns[3], row)};
            });
        EXPECT_EQ(rows, (std::vector<TRow>{
            {1, "a", 1, 10},
            {2, "bb", 2, 20},
            {3, "", std::nullopt, std::nullopt},
        }));
    }
}

// Every input batch keeps its own NULLs, also a streamed one.
TEST_F(JoinMaterialize, PropagatesSourceNullsFromEveryBatch) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}, {"lv", MakeNullableType(TestTypes(), i64)}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}});

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoin(spec);

    // Left: lv of row 1 is NULL at the source.
    std::vector<int64_t> lk = {1, 2};
    std::vector<int64_t> lv = {100, 200};
    std::vector<uint8_t> lvMask = {0b01};
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(lk.data())},
        TColumn{.Data = reinterpret_cast<char*>(lv.data()), .Mask = lvMask.data()},
    };
    TRowSet lbatch{.ColumnCount = 2, .RowCount = 2, .Columns = lcols.data(), .RefCount = 1};

    // Right: two batches, the second match in the second one.
    std::vector<int64_t> rkFirst = {1};
    std::vector<TColumn> rcolsFirst = {TColumn{.Data = reinterpret_cast<char*>(rkFirst.data())}};
    TRowSet rfirst{.ColumnCount = 1, .RowCount = 1, .Columns = rcolsFirst.data(), .RefCount = 1};
    std::vector<int64_t> rkSecond = {42, 2};
    std::vector<TColumn> rcolsSecond = {TColumn{.Data = reinterpret_cast<char*>(rkSecond.data())}};
    TRowSet rsecond{.ColumnCount = 1, .RowCount = 2, .Columns = rcolsSecond.data(), .RefCount = 1};

    using TRow = std::tuple<std::optional<int64_t>, std::optional<int64_t>, std::optional<int64_t>>;
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = OutputRows(RunJoinStage(kernels, EJoinType::Inner, build, {lbatch}, {rfirst, rsecond}),
            [](const TRowSet& out, int64_t row) {
                EXPECT_EQ(out.ColumnCount, 3);
                return TRow{
                    ValueAt<int64_t>(out.Columns[0], row),
                    ValueAt<int64_t>(out.Columns[1], row),
                    ValueAt<int64_t>(out.Columns[2], row)};
            });
        EXPECT_EQ(rows, (std::vector<TRow>{{1, 100, 1}, {2, std::nullopt, 2}}));
    }
}

TEST_F(JoinMaterialize, FullOuterPadsBothSides) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}});

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Full);
    auto kernels = compiler.CompileJoin(spec);

    std::vector<int64_t> leftValues = {1, 2};
    std::vector<TColumn> leftColumns = {TColumn{.Data = reinterpret_cast<char*>(leftValues.data())}};
    TRowSet leftBatch{.ColumnCount = 1, .RowCount = 2, .Columns = leftColumns.data(), .RefCount = 1};
    std::vector<int64_t> rightValues = {1, 3};
    std::vector<TColumn> rightColumns = {TColumn{.Data = reinterpret_cast<char*>(rightValues.data())}};
    TRowSet rightBatch{.ColumnCount = 1, .RowCount = 2, .Columns = rightColumns.data(), .RefCount = 1};

    const auto rows = OutputRows(RunJoinStage(kernels, EJoinType::Full, EJoinBuildSide::Auto, {leftBatch}, {rightBatch}),
        [](const TRowSet& out, int64_t row) {
            EXPECT_EQ(out.ColumnCount, 2);
            return TOptionalPair{ValueAt<int64_t>(out.Columns[0], row), ValueAt<int64_t>(out.Columns[1], row)};
        });
    EXPECT_EQ(rows, (std::vector<TOptionalPair>{{std::nullopt, 3}, {1, 1}, {2, std::nullopt}}));
}

TEST_F(JoinMaterialize, SemiAntiOutputsLeftColumnsOnly) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}, {"lv", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}});

    std::vector<int64_t> lk = {1, 2};
    std::vector<int64_t> lv = {10, 20};
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(lk.data())},
        TColumn{.Data = reinterpret_cast<char*>(lv.data())},
    };
    TRowSet lbatch{.ColumnCount = 2, .RowCount = 2, .Columns = lcols.data(), .RefCount = 1};
    std::vector<int64_t> rk = {2};
    std::vector<TColumn> rcols = {TColumn{.Data = reinterpret_cast<char*>(rk.data())}};
    TRowSet rbatch{.ColumnCount = 1, .RowCount = 1, .Columns = rcols.data(), .RefCount = 1};

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    for (const auto type : {EJoinType::LeftSemi, EJoinType::LeftAnti}) {
        auto kernels = compiler.CompileJoin(
            NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, type));
        for (const auto build : AllBuildSides) {
            SCOPED_TRACE(testing::Message() << "type " << static_cast<int>(type) << " build " << static_cast<int>(build));
            const auto rows = OutputRows(RunJoinStage(kernels, type, build, {lbatch}, {rbatch}),
                [](const TRowSet& out, int64_t row) {
                    EXPECT_EQ(out.ColumnCount, 2);
                    return TOptionalPair{ValueAt<int64_t>(out.Columns[0], row), ValueAt<int64_t>(out.Columns[1], row)};
                });
            EXPECT_EQ(rows, type == EJoinType::LeftSemi
                ? (std::vector<TOptionalPair>{{2, 20}})
                : (std::vector<TOptionalPair>{{1, 10}}));
        }
    }
}

TEST_F(JoinMaterialize, GathersBoolAndDecimalWorkers) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}, {"flag", TestTypes().Make<TBoolType>()}});
    // DECIMAL(20,2) is stored in i128 (BinInt); one of p <= 18 would be a plain i64.
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}, {"amount", MakeDecimalType(TestTypes(), {20, 2})}});

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Left);
    auto kernels = compiler.CompileJoin(spec);

    std::vector<int64_t> lk = {1, 2};
    std::vector<uint8_t> flags = {0b00000100}; // bit offset 2: true, false
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(lk.data())},
        TColumn{.Data = reinterpret_cast<char*>(flags.data()), .DataBitOffset = 2},
    };
    TRowSet lbatch{.ColumnCount = 2, .RowCount = 2, .Columns = lcols.data(), .RefCount = 1};

    std::vector<int64_t> rk = {1};
    std::vector<qdb_bin_int> amounts = {{.Lo = 1234, .Hi = 0}};
    std::vector<TColumn> rcols = {
        TColumn{.Data = reinterpret_cast<char*>(rk.data())},
        TColumn{.Data = reinterpret_cast<char*>(amounts.data())},
    };
    TRowSet rbatch{.ColumnCount = 2, .RowCount = 1, .Columns = rcols.data(), .RefCount = 1};

    using TRow = std::tuple<std::optional<int64_t>, bool, std::optional<uint64_t>, std::optional<uint64_t>>;
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = OutputRows(RunJoinStage(kernels, EJoinType::Left, build, {lbatch}, {rbatch}),
            [](const TRowSet& out, int64_t row) {
                EXPECT_EQ(out.ColumnCount, 4);
                const auto& flag = out.Columns[1];
                EXPECT_TRUE(MaskBit(flag, row));
                const auto bit = row + flag.DataBitOffset;
                const auto amount = ValueAt<qdb_bin_int>(out.Columns[3], row);
                return TRow{
                    ValueAt<int64_t>(out.Columns[0], row),
                    ((static_cast<uint8_t>(flag.Data[bit / 8]) >> (bit % 8)) & 1) != 0,
                    amount ? std::optional(amount->Lo) : std::nullopt,
                    amount ? std::optional(amount->Hi) : std::nullopt};
            });
        EXPECT_EQ(rows, (std::vector<TRow>{{1, true, 1234, 0}, {2, false, std::nullopt, std::nullopt}}));
    }
}

// An inner join may stream either input; the pairs follow the streamed rows.
TEST_P(JoinKernelTask, CrossJoinPairsSelectedRowsInStreamOrder) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}, {"lname", TestTypes().Make<TStringType>()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rv", i64}});

    std::vector<int64_t> lk = {1, 2, 3};
    std::string lnameBytes = "abbccc";
    std::vector<int64_t> lnameOffsets = {0, 1, 3, 6};
    std::vector<uint8_t> lsel = {1, 0, 1};
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(lk.data())},
        TColumn{.Data = lnameBytes.data(), .Offsets = lnameOffsets.data(), .OffsetWidth = 8},
    };
    TRowSet lbatch{
        .ColumnCount = 2, .RowCount = 3, .Columns = lcols.data(), .Selection = lsel.data(), .RefCount = 1};

    std::vector<int64_t> rv = {10, 20, 30};
    std::vector<uint8_t> rsel = {0, 1, 1};
    std::vector<TColumn> rcols = {TColumn{.Data = reinterpret_cast<char*>(rv.data())}};
    TRowSet rbatch{
        .ColumnCount = 1, .RowCount = 3, .Columns = rcols.data(), .Selection = rsel.data(), .RefCount = 1};

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
    const auto kernel = compiler.CompileCrossJoin(
        NKernel::BuildCrossJoinKernelSpec(TestTypes(), leftType, rightType));
    using TRow = std::tuple<std::optional<int64_t>, std::string, std::optional<int64_t>>;
    auto run = [&](bool streamRight) {
        return OutputBatches(
            NTest::RunKernelTaskPorts(
                kernel.Slot, CrossJoinStageWords(EJoinType::Inner, streamRight, 100), {{lbatch}, {rbatch}}),
            [](const TRowSet& out, int64_t row) {
                EXPECT_EQ(out.ColumnCount, 3);
                const auto* offsets = static_cast<const int64_t*>(out.Columns[1].Offsets);
                return TRow{
                    ValueAt<int64_t>(out.Columns[0], row),
                    std::string(out.Columns[1].Data + offsets[row], out.Columns[1].Data + offsets[row + 1]),
                    ValueAt<int64_t>(out.Columns[2], row)};
            });
    };
    EXPECT_EQ(run(/*streamRight*/ false),
        (std::vector<std::vector<TRow>>{{{1, "a", 20}, {1, "a", 30}, {3, "ccc", 20}, {3, "ccc", 30}}}));
    EXPECT_EQ(run(/*streamRight*/ true),
        (std::vector<std::vector<TRow>>{{{1, "a", 20}, {3, "ccc", 20}, {1, "a", 30}, {3, "ccc", 30}}}));
}

// Every join type over several batches and empty inputs gives the rows of the
// nested loop, in its order and cut into the same output batches.
TEST_P(JoinKernelTask, CrossJoinMatchesNestedLoop) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rv", i64}});

    // Batches of (value, selected).
    using TSide = std::vector<std::vector<std::pair<int64_t, bool>>>;
    struct TBatches {
        explicit TBatches(const TSide& side) {
            for (const auto& rows : side) {
                auto& values = Values.emplace_back();
                auto& selection = Selections.emplace_back();
                for (const auto& [value, selected] : rows) {
                    values.push_back(value);
                    selection.push_back(selected ? 1 : 0);
                }
                Columns.push_back({TColumn{.Data = reinterpret_cast<char*>(values.data())}});
            }
            for (size_t i = 0; i < side.size(); ++i) {
                RowSets.push_back(TRowSet{
                    .ColumnCount = 1, .RowCount = static_cast<int64_t>(side[i].size()),
                    .Columns = Columns[i].data(),
                    .Selection = Selections[i].data(), .RefCount = 1});
            }
        }

        std::vector<std::vector<int64_t>> Values;
        std::vector<std::vector<uint8_t>> Selections;
        std::vector<std::array<TColumn, 1>> Columns;
        std::vector<TRowSet> RowSets;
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
        const auto kernel = compiler.CompileCrossJoin(NKernel::BuildCrossJoinKernelSpec(
            TestTypes(), leftType, rightType, type, type == EJoinType::Inner ? nullptr : ParseExpr("(< lk rv)")));
        const bool leftOnly = type == EJoinType::LeftSemi || type == EJoinType::LeftAnti;
        for (const auto& [lefts, rights] : {std::pair{left, right}, {left, {}}, {{}, right}, {{}, {}}}) {
            SCOPED_TRACE(testing::Message() << lefts.size() << " left and " << rights.size() << " right batches");
            TBatches leftInput(lefts);
            TBatches rightInput(rights);
            const auto batches = OutputBatches(
                NTest::RunKernelTaskPorts(kernel.Slot, CrossJoinStageWords(type, /*streamRight*/ false, batchRows),
                    {leftInput.RowSets, rightInput.RowSets}),
                [leftOnly](const TRowSet& out, int64_t row) {
                    EXPECT_EQ(out.ColumnCount, leftOnly ? 1 : 2);
                    return TOptionalPair{
                        ValueAt<int64_t>(out.Columns[0], row),
                        leftOnly ? std::nullopt : ValueAt<int64_t>(out.Columns[1], row)};
                });
            EXPECT_EQ(batches, expected(type, lefts, rights));
        }
    }
}

namespace {

// Owned backing storage for one string column (payload bytes + i64 offsets).
struct TStringColumn {
    std::string Bytes;
    std::vector<int64_t> Offsets;

    explicit TStringColumn(const std::vector<std::string>& values) {
        Offsets.push_back(0);
        for (const auto& value : values) {
            Bytes += value;
            Offsets.push_back(static_cast<int64_t>(Bytes.size()));
        }
    }

    TColumn Column() {
        return TColumn{.Data = Bytes.data(), .Offsets = Offsets.data(), .OffsetWidth = 8};
    }
};

std::string ReadString(const TColumn& col, int64_t row) {
    const auto* offsets = static_cast<const int64_t*>(col.Offsets);
    return std::string(col.Data + offsets[row], col.Data + offsets[row + 1]);
}

std::vector<uint8_t> ValidityMask(const std::vector<bool>& valid) {
    std::vector<uint8_t> mask((valid.size() + 7) / 8, 0);
    for (size_t i = 0; i < valid.size(); ++i) {
        if (valid[i]) {
            mask[i / 8] |= static_cast<uint8_t>(1u << (i % 8));
        }
    }
    return mask;
}

// Backing storage for a nullable fixed-width column. A NULL row keeps
// `nullPayload` in its data slot: the kernel must ignore it.
template <class T> struct TNullableColumn {
    std::vector<T> Values;
    std::vector<uint8_t> Mask;

    TNullableColumn(const std::vector<std::optional<T>>& values, T nullPayload = T{}) {
        std::vector<bool> valid;
        for (const auto& value : values) {
            Values.push_back(value.value_or(nullPayload));
            valid.push_back(value.has_value());
        }
        Mask = ValidityMask(valid);
    }

    TColumn Column() {
        return TColumn{.Data = reinterpret_cast<char*>(Values.data()), .Mask = Mask.data()};
    }
};

} // namespace

TEST_F(JoinStringKey, InnerJoinMatchesAndMaterializes) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", TestTypes().Make<TStringType>()}, {"lv", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", TestTypes().Make<TStringType>()}, {"rv", i64}});

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner);
    auto kernels = compiler.CompileJoin(spec);

    TStringColumn lk({"apple", "banana", "apple"});
    std::vector<int64_t> lv = {10, 20, 30};
    std::vector<TColumn> lcols = {lk.Column(), TColumn{.Data = reinterpret_cast<char*>(lv.data())}};
    TRowSet lbatch{.ColumnCount = 2, .RowCount = 3, .Columns = lcols.data(), .RefCount = 1};

    TStringColumn rk({"banana", "apple", "cherry"});
    std::vector<int64_t> rv = {100, 200, 300};
    std::vector<TColumn> rcols = {rk.Column(), TColumn{.Data = reinterpret_cast<char*>(rv.data())}};
    TRowSet rbatch{.ColumnCount = 2, .RowCount = 3, .Columns = rcols.data(), .RefCount = 1};

    using TRow = std::tuple<std::string, std::optional<int64_t>, std::optional<int64_t>>;
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = OutputRows(RunJoinStage(kernels, EJoinType::Inner, build, {lbatch}, {rbatch}),
            [](const TRowSet& out, int64_t row) {
                EXPECT_EQ(ReadString(out.Columns[0], row), ReadString(out.Columns[2], row));
                return TRow{
                    ReadString(out.Columns[0], row),
                    ValueAt<int64_t>(out.Columns[1], row),
                    ValueAt<int64_t>(out.Columns[3], row)};
            });
        EXPECT_EQ(rows, (std::vector<TRow>{{"apple", 10, 200}, {"apple", 30, 200}, {"banana", 20, 100}}));
    }
}

TEST_F(JoinStringKey, SemiAntiClonesRightKeysAndSurvivesRehash) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", TestTypes().Make<TStringType>()}, {"lv", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", TestTypes().Make<TStringType>()}});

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

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec =
        NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::LeftAnti);
    auto kernels = compiler.CompileJoin(spec);

    TStringColumn lk(leftKeys);
    std::vector<TColumn> lcols = {lk.Column(), TColumn{.Data = reinterpret_cast<char*>(lv.data())}};
    TRowSet lbatch{
        .ColumnCount = 2,
        .RowCount = static_cast<int64_t>(leftKeys.size()),
        .Columns = lcols.data(),
        .RefCount = 1,
    };

    std::unordered_set<std::string> rset(rightKeys.begin(), rightKeys.end());
    std::vector<std::pair<std::string, int64_t>> expected;
    for (size_t i = 0; i < leftKeys.size(); ++i) {
        if (!rset.count(leftKeys[i])) {
            expected.emplace_back(leftKeys[i], lv[i]);
        }
    }
    std::ranges::sort(expected);

    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        // A right batch the join does not keep is released after its call;
        // scribbling over its payload then proves the kernel cloned its keys.
        TStringColumn rk(rightKeys);
        std::vector<TColumn> rcols = {rk.Column()};
        TRowSet rbatch{
            .ColumnCount = 1,
            .RowCount = static_cast<int64_t>(rightKeys.size()),
            .Columns = rcols.data(),
            .Destroy = [](TRowSet* batch) {
                auto& bytes = static_cast<TStringColumn*>(batch->Private)->Bytes;
                std::ranges::fill(bytes, '#');
            },
            .Private = &rk,
            .RefCount = 1,
        };
        const auto rows = OutputRows(RunJoinStage(kernels, EJoinType::LeftAnti, build, {lbatch}, {rbatch}),
            [](const TRowSet& out, int64_t row) {
                return std::pair{ReadString(out.Columns[0], row), reinterpret_cast<const int64_t*>(out.Columns[1].Data)[row]};
            });
        EXPECT_EQ(rows, expected);
    }
}

TEST_F(JoinStringKey, CompositeStringIntKey) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", TestTypes().Make<TStringType>()}, {"ln", i64}, {"lv", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", TestTypes().Make<TStringType>()}, {"rn", i64}, {"rv", i64}});

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
        leftType,
        rightType,
        {{"lk", "rk"}, {"ln", "rn"}},
        EJoinType::Inner);
    auto kernels = compiler.CompileJoin(spec);

    TStringColumn lk({"a", "a", "b"});
    std::vector<int64_t> ln = {1, 2, 1};
    std::vector<int64_t> lv = {10, 20, 30};
    std::vector<TColumn> lcols = {
        lk.Column(),
        TColumn{.Data = reinterpret_cast<char*>(ln.data())},
        TColumn{.Data = reinterpret_cast<char*>(lv.data())},
    };
    TRowSet lbatch{.ColumnCount = 3, .RowCount = 3, .Columns = lcols.data(), .RefCount = 1};

    TStringColumn rk({"a", "b", "a"});
    std::vector<int64_t> rn = {1, 1, 3};
    std::vector<int64_t> rv = {100, 200, 300};
    std::vector<TColumn> rcols = {
        rk.Column(),
        TColumn{.Data = reinterpret_cast<char*>(rn.data())},
        TColumn{.Data = reinterpret_cast<char*>(rv.data())},
    };
    TRowSet rbatch{.ColumnCount = 3, .RowCount = 3, .Columns = rcols.data(), .RefCount = 1};

    using TRow = std::tuple<std::string, std::optional<int64_t>, std::optional<int64_t>, std::optional<int64_t>>;
    for (const auto build : AllBuildSides) {
        SCOPED_TRACE(static_cast<int>(build));
        const auto rows = OutputRows(RunJoinStage(kernels, EJoinType::Inner, build, {lbatch}, {rbatch}),
            [](const TRowSet& out, int64_t row) {
                return TRow{
                    ReadString(out.Columns[0], row),
                    ValueAt<int64_t>(out.Columns[1], row),
                    ValueAt<int64_t>(out.Columns[2], row),
                    ValueAt<int64_t>(out.Columns[5], row)};
            });
        EXPECT_EQ(rows, (std::vector<TRow>{{"a", 1, 10, 100}, {"b", 1, 30, 200}}));
    }
}

// Probe bytes a row join may hold in the tests that do not exercise the budget;
// ample for their tiny batches.
constexpr size_t TestProbeHoldBytes = 1 << 20;

// The row join on the kernel ABI (#298), built for each backend and driven by
// TKernelTask.
class RowJoinStage : public NTest::TKernelHeapTest, public testing::WithParamInterface<EKernelBackend> {};

INSTANTIATE_TEST_SUITE_P(Backends, RowJoinStage, testing::Values(
    EKernelBackend::Llvm,
#ifdef QUMIR_ENABLE_TPDE
    EKernelBackend::Tpde,
#endif
    EKernelBackend::Vm));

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

std::string StringAt(const TColumn& column, int64_t row) {
    const auto* offsets = reinterpret_cast<const int64_t*>(column.Offsets);
    return std::string(
        column.Data + (offsets[row] - offsets[0]),
        offsets[row + 1] - offsets[row]);
}

} // namespace

// The row join table (kernel/join/join_rows.oz): rows with an equal key chain
// behind one entry, NULL keys never match, and a string payload of the probe
// side is gathered from its batch.
TEST_P(RowJoinStage, ChainsNullKeysAndStringPayload) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    auto nullableI64 = MakeNullableType(TestTypes(), i64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", nullableI64}, {"lname", TestTypes().Make<TStringType>()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", nullableI64}, {"rv", i64}});

    // Probe (left): keys 1, 2, NULL, 1, 7 with string payloads.
    std::vector<int64_t> lk = {1, 2, 0, 1, 7};
    std::vector<uint8_t> lkMask = {0b11011};
    std::string lnameBytes = "abbcdddd"; // "a", "bb", "", "c", "dddd"
    std::vector<int64_t> lnameOffsets = {0, 1, 3, 3, 4, 8};
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(lk.data()), .Mask = lkMask.data()},
        TColumn{.Data = lnameBytes.data(), .Offsets = lnameOffsets.data(), .OffsetWidth = 8},
    };
    TRowSet leftBatch{.ColumnCount = 2, .RowCount = 5, .Columns = lcols.data(), .RefCount = 1};

    // Build (right): key 1 twice (a chain), NULL, 2, 9.
    std::vector<int64_t> rk = {1, 1, 0, 2, 9};
    std::vector<uint8_t> rkMask = {0b11011};
    std::vector<int64_t> rv = {100, 200, 300, 400, 500};
    std::vector<TColumn> rcols = {
        TColumn{.Data = reinterpret_cast<char*>(rk.data()), .Mask = rkMask.data()},
        TColumn{.Data = reinterpret_cast<char*>(rv.data())},
    };
    TRowSet rightBatch{.ColumnCount = 2, .RowCount = 5, .Columns = rcols.data(), .RefCount = 1};

    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner);
    using TRow = std::tuple<int64_t, std::string, int64_t, int64_t>;
    std::vector<TRow> got;
    for (auto& out : RunRowJoin(GetParam(), spec, EJoinBuildSide::Right, {leftBatch}, {rightBatch})) {
        ASSERT_EQ(out.ColumnCount, 4);
        const auto* c0 = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
        const auto* c2 = reinterpret_cast<const int64_t*>(out.Columns[2].Data);
        const auto* c3 = reinterpret_cast<const int64_t*>(out.Columns[3].Data);
        const auto& lname = out.Columns[1];
        ASSERT_EQ(lname.OffsetWidth, 8);
        const auto* offsets = reinterpret_cast<const int64_t*>(lname.Offsets);
        for (int64_t i = 0; i < out.RowCount; ++i) {
            EXPECT_TRUE((out.Columns[0].Mask[i / 8] >> (i % 8)) & 1);
            EXPECT_TRUE((out.Columns[2].Mask[i / 8] >> (i % 8)) & 1);
            got.emplace_back(
                c0[i],
                std::string(lname.Data + (offsets[i] - offsets[0]), offsets[i + 1] - offsets[i]),
                c2[i],
                c3[i]);
        }
        Release(&out);
    }

    std::vector<TRow> expected =
        {{1, "a", 1, 100}, {1, "a", 1, 200}, {1, "c", 1, 100}, {1, "c", 1, 200}, {2, "bb", 2, 400}};
    std::sort(got.begin(), got.end());
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(got, expected);
}

// Build on the left with a string payload: the build side's strings are
// gathered from the rows' owned copies, and the rows of one key come out in
// build order.
TEST_P(RowJoinStage, BuildLeftStringPayloadInBuildOrder) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}, {"lname", TestTypes().Make<TStringType>()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}, {"rv", i64}});

    std::vector<int64_t> lk = {5, 5, 6, 5};
    std::string lnameBytes = "xyywzzz"; // "x", "yy", "w", "zzz"
    std::vector<int64_t> lnameOffsets = {0, 1, 3, 4, 7};
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(lk.data())},
        TColumn{.Data = lnameBytes.data(), .Offsets = lnameOffsets.data(), .OffsetWidth = 8},
    };
    TRowSet build{.ColumnCount = 2, .RowCount = 4, .Columns = lcols.data(), .RefCount = 1};

    std::vector<int64_t> rk = {5, 6, 8};
    std::vector<int64_t> rv = {50, 60, 80};
    std::vector<TColumn> rcols = {
        TColumn{.Data = reinterpret_cast<char*>(rk.data())},
        TColumn{.Data = reinterpret_cast<char*>(rv.data())},
    };
    TRowSet probe{.ColumnCount = 2, .RowCount = 3, .Columns = rcols.data(), .RefCount = 1};

    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner);
    using TRow = std::tuple<int64_t, std::string, int64_t, int64_t>;
    std::vector<TRow> got;
    for (auto& out : RunRowJoin(GetParam(), spec, EJoinBuildSide::Left, {build}, {probe})) {
        ASSERT_EQ(out.ColumnCount, 4);
        const auto* c0 = reinterpret_cast<const int64_t*>(out.Columns[0].Data);
        const auto* c2 = reinterpret_cast<const int64_t*>(out.Columns[2].Data);
        const auto* c3 = reinterpret_cast<const int64_t*>(out.Columns[3].Data);
        for (int64_t i = 0; i < out.RowCount; ++i) {
            got.emplace_back(c0[i], StringAt(out.Columns[1], i), c2[i], c3[i]);
        }
        Release(&out);
    }

    std::vector<TRow> expected = {
        {5, "x", 5, 50},
        {5, "yy", 5, 50},
        {5, "zzz", 5, 50},
        {6, "w", 6, 60},
    };
    EXPECT_EQ(got, expected);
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
        using namespace NQumir::NAst;
        auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
        const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}, {"lv", stringProbe
            ? TTypePtr(TestTypes().Make<TStringType>()) : TTypePtr(i64)}});
        const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}, {"rv", i64}});
        auto i64Column = [](std::vector<int64_t>& values) {
            return TColumn{.Data = reinterpret_cast<char*>(values.data())};
        };
        Columns_[0] = {i64Column(Keys_[0]), i64Column(Values_[0])};
        Columns_[1] = {i64Column(Keys_[1]), i64Column(Values_[1])};
        if (stringProbe) {
            Columns_[0][1] = TColumn{.Data = Names_.data(), .Offsets = NameOffsets_.data(), .OffsetWidth = 4};
        }
        TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = backend});
        auto spec = NKernel::BuildJoinKernelSpec(
            TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner);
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
    std::vector<std::tuple<int64_t, int64_t, int64_t>> Rows()
    {
        EXPECT_EQ(Run_->Step(), NScheduler::ETaskResult::FINISHED);
        return OutputRows(Run_->TakeOutputs(), [](const TRowSet& out, int64_t row) {
            return std::tuple(*ValueAt<int64_t>(out.Columns[0], row), *ValueAt<int64_t>(out.Columns[2], row),
                *ValueAt<int64_t>(out.Columns[3], row));
        });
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
        return TRowSet{
            .ColumnCount = 2,
            .RowCount = 2,
            .Columns = Columns_[input].data(),
            .Destroy = [](TRowSet* batch) { ++*static_cast<int*>(batch->Private); },
            .Private = &Released_,
            .RefCount = 1,
        };
    }

    size_t Build_;
    std::array<std::vector<int64_t>, 2> Keys_ = {{{1, 2}, {2, 3}}};
    std::array<std::vector<int64_t>, 2> Values_ = {{{10, 20}, {200, 300}}};
    std::array<std::array<uint8_t, 2>, 2> Unmatched_ = {{{1, 0}, {0, 1}}}; // drops key 2
    std::string Names_ = "aaaaaaaabbbbbbbb";
    std::vector<int32_t> NameOffsets_ = {0, 8, 16};
    std::array<std::array<TColumn, 2>, 2> Columns_;
    int Released_ = 0;
    std::optional<NTest::TStageKernelRun> Run_;
};

using TRowJoinRows = std::vector<std::tuple<int64_t, int64_t, int64_t>>;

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
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}, {"rv", i64}});

    constexpr int64_t buildRows = 500000;
    constexpr int64_t probeRows = 2000000;
    constexpr int64_t probeBatchRows = 65536;
    std::vector<int64_t> rk(buildRows);
    std::vector<int64_t> rv(buildRows);
    for (int64_t i = 0; i < buildRows; ++i) {
        rk[i] = 2 * i;
        rv[i] = 3 * rk[i];
    }
    std::vector<TColumn> rcols = {
        TColumn{.Data = reinterpret_cast<char*>(rk.data())},
        TColumn{.Data = reinterpret_cast<char*>(rv.data())},
    };
    TRowSet build{.ColumnCount = 2, .RowCount = buildRows, .Columns = rcols.data(), .RefCount = 1};

    std::vector<int64_t> lk(probeRows);
    for (int64_t i = 0; i < probeRows; ++i) {
        lk[i] = i;
    }
    std::vector<std::vector<TColumn>> lcols;
    std::vector<TRowSet> probes;
    for (int64_t start = 0; start < probeRows; start += probeBatchRows) {
        lcols.push_back({TColumn{.Data = reinterpret_cast<char*>(lk.data() + start)}});
    }
    for (size_t b = 0; b < lcols.size(); ++b) {
        const int64_t start = static_cast<int64_t>(b) * probeBatchRows;
        probes.push_back(TRowSet{
            .ColumnCount = 1,
            .RowCount = std::min(probeBatchRows, probeRows - start),
            .Columns = lcols[b].data(),
            .RefCount = 1,
        });
    }

    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner);
    int64_t matches = 0;
    int64_t keySum = 0;
    int64_t wrong = 0;
    for (auto& out : RunRowJoin(GetParam(), spec, EJoinBuildSide::Right, probes, {build})) {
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

namespace {

std::optional<int64_t> I64At(const TColumn& column, int64_t row) {
    if (column.Mask && !((column.Mask[row / 8] >> (row % 8)) & 1)) {
        return std::nullopt;
    }
    return reinterpret_cast<const int64_t*>(column.Data)[row];
}

std::optional<std::string> StringOrNullAt(const TColumn& column, int64_t row) {
    if (column.Mask && !((column.Mask[row / 8] >> (row % 8)) & 1)) {
        return std::nullopt;
    }
    return StringAt(column, row);
}

} // namespace

// A LEFT join that builds its null-supplying right side: every selected
// preserved row comes out with its matches, or once with NULLs for the right
// columns. NULL keys on both sides match nothing, a build key with two rows
// yields two pairs, and the build side's string and nullable payloads read as
// NULL on a padded row. The unselected probe row is not part of the input.
TEST_P(RowJoinStage, LeftOuterPadsUnmatchedProbeRows) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    auto nullableI64 = MakeNullableType(TestTypes(), i64);
    auto nullableString = MakeNullableType(TestTypes(), TestTypes().Make<TStringType>());
    const auto& leftType = *TestTypes().MakeStruct({{"lk", nullableI64}, {"lname", TestTypes().Make<TStringType>()}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", nullableI64}, {"rv", nullableI64}, {"rs", nullableString}});

    // Probe batch 1: keys 1, NULL, 2, 7, 1 (unselected).
    std::vector<int64_t> lk1 = {1, 0, 2, 7, 1};
    std::vector<uint8_t> lk1Mask = {0b11101};
    std::string lname1Bytes = "anbbsevenz"; // "a", "n", "bb", "seven", "z"
    std::vector<int64_t> lname1Offsets = {0, 1, 2, 4, 9, 10};
    std::vector<uint8_t> selection1 = {1, 1, 1, 1, 0};
    std::vector<TColumn> lcols1 = {
        TColumn{.Data = reinterpret_cast<char*>(lk1.data()), .Mask = lk1Mask.data()},
        TColumn{.Data = lname1Bytes.data(), .Offsets = lname1Offsets.data(), .OffsetWidth = 8},
    };
    TRowSet probe1{
        .ColumnCount = 2,
        .RowCount = 5,
        .Columns = lcols1.data(),
        .Selection = selection1.data(),
        .RefCount = 1,
    };
    // Probe batch 2: keys 1, NULL.
    std::vector<int64_t> lk2 = {1, 0};
    std::vector<uint8_t> lk2Mask = {0b01};
    std::string lname2Bytes = "cm";
    std::vector<int64_t> lname2Offsets = {0, 1, 2};
    std::vector<TColumn> lcols2 = {
        TColumn{.Data = reinterpret_cast<char*>(lk2.data()), .Mask = lk2Mask.data()},
        TColumn{.Data = lname2Bytes.data(), .Offsets = lname2Offsets.data(), .OffsetWidth = 8},
    };
    TRowSet probe2{.ColumnCount = 2, .RowCount = 2, .Columns = lcols2.data(), .RefCount = 1};

    // Build: (1, 100, "x"), (1, NULL, "yy"), (NULL, 300, "null"), (2, 400, NULL), (9, 500, "nine").
    std::vector<int64_t> rk = {1, 1, 0, 2, 9};
    std::vector<uint8_t> rkMask = {0b11011};
    std::vector<int64_t> rv = {100, 0, 300, 400, 500};
    std::vector<uint8_t> rvMask = {0b11101};
    std::string rsBytes = "xyynullnine";
    std::vector<int64_t> rsOffsets = {0, 1, 3, 7, 7, 11};
    std::vector<uint8_t> rsMask = {0b10111};
    std::vector<TColumn> rcols = {
        TColumn{.Data = reinterpret_cast<char*>(rk.data()), .Mask = rkMask.data()},
        TColumn{.Data = reinterpret_cast<char*>(rv.data()), .Mask = rvMask.data()},
        TColumn{
            .Data = rsBytes.data(),
            .Mask = rsMask.data(),
            .Offsets = rsOffsets.data(),
            .OffsetWidth = 8,
        },
    };
    TRowSet build{.ColumnCount = 3, .RowCount = 5, .Columns = rcols.data(), .RefCount = 1};

    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Left);
    using TRow = std::tuple<
        std::optional<int64_t>,
        std::string,
        std::optional<int64_t>,
        std::optional<int64_t>,
        std::optional<std::string>>;
    std::vector<TRow> got;
    for (auto& out : RunRowJoin(GetParam(), spec, EJoinBuildSide::Right, {probe1, probe2}, {build})) {
        EXPECT_EQ(out.ColumnCount, 5);
        for (int64_t i = 0; i < out.RowCount; ++i) {
            got.emplace_back(
                I64At(out.Columns[0], i),
                StringAt(out.Columns[1], i),
                I64At(out.Columns[2], i),
                I64At(out.Columns[3], i),
                StringOrNullAt(out.Columns[4], i));
        }
        Release(&out);
    }

    const auto null = std::nullopt;
    std::vector<TRow> expected = {
        {1, "a", 1, 100, "x"},
        {1, "a", 1, null, "yy"},
        {null, "n", null, null, null},
        {2, "bb", 2, 400, null},
        {7, "seven", null, null, null},
        {1, "c", 1, 100, "x"},
        {1, "c", 1, null, "yy"},
        {null, "m", null, null, null},
    };
    std::sort(got.begin(), got.end());
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(got, expected);
}

// A RIGHT join builds its null-supplying left side. With a two-column key a
// row matches only on both components: a probe row that agrees on one of them
// is padded, and so is one whose nullable component is NULL.
TEST_P(RowJoinStage, RightOuterMultiColumnKeyBuildsLeft) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    auto nullableI64 = MakeNullableType(TestTypes(), i64);
    const auto& leftType = *TestTypes().MakeStruct({{"la", i64}, {"lb", nullableI64}, {"lv", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"ra", i64}, {"rb", nullableI64}, {"rv", i64}});

    // Build: (1, 10, 100), (1, 20, 200), (2, 10, 300), (1, 10, 400), (3, NULL, 500).
    std::vector<int64_t> la = {1, 1, 2, 1, 3};
    std::vector<int64_t> lb = {10, 20, 10, 10, 0};
    std::vector<uint8_t> lbMask = {0b01111};
    std::vector<int64_t> lv = {100, 200, 300, 400, 500};
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(la.data())},
        TColumn{.Data = reinterpret_cast<char*>(lb.data()), .Mask = lbMask.data()},
        TColumn{.Data = reinterpret_cast<char*>(lv.data())},
    };
    TRowSet build{.ColumnCount = 3, .RowCount = 5, .Columns = lcols.data(), .RefCount = 1};

    // Probe: (1, 10, 1), (1, 30, 2), (2, 20, 3), (3, NULL, 4), (2, 10, 5).
    std::vector<int64_t> ra = {1, 1, 2, 3, 2};
    std::vector<int64_t> rb = {10, 30, 20, 0, 10};
    std::vector<uint8_t> rbMask = {0b10111};
    std::vector<int64_t> rv = {1, 2, 3, 4, 5};
    std::vector<TColumn> rcols = {
        TColumn{.Data = reinterpret_cast<char*>(ra.data())},
        TColumn{.Data = reinterpret_cast<char*>(rb.data()), .Mask = rbMask.data()},
        TColumn{.Data = reinterpret_cast<char*>(rv.data())},
    };
    TRowSet probe{.ColumnCount = 3, .RowCount = 5, .Columns = rcols.data(), .RefCount = 1};

    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(),
        leftType, rightType, {{"la", "ra"}, {"lb", "rb"}}, EJoinType::Right);
    using TRow = std::array<std::optional<int64_t>, 6>;
    std::vector<TRow> got;
    for (auto& out : RunRowJoin(GetParam(), spec, EJoinBuildSide::Left, {build}, {probe})) {
        EXPECT_EQ(out.ColumnCount, 6);
        for (int64_t i = 0; i < out.RowCount; ++i) {
            TRow row;
            for (int c = 0; c < 6; ++c) {
                row[c] = I64At(out.Columns[c], i);
            }
            got.push_back(row);
        }
        Release(&out);
    }

    const auto null = std::nullopt;
    std::vector<TRow> expected = {
        TRow{1, 10, 100, 1, 10, 1},
        TRow{1, 10, 400, 1, 10, 1},
        TRow{null, null, null, 1, 30, 2},
        TRow{null, null, null, 2, 20, 3},
        TRow{null, null, null, 3, null, 4},
        TRow{2, 10, 300, 2, 10, 5},
    };
    std::sort(got.begin(), got.end());
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(got, expected);
}

// An empty build side pads every preserved row; an empty preserved side
// produces nothing.
TEST_P(RowJoinStage, LeftOuterEmptySides) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}, {"rs", TestTypes().Make<TStringType>()}});
    auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, EJoinType::Left);

    std::vector<int64_t> lk = {4, 5, 4};
    std::vector<TColumn> lcols = {TColumn{.Data = reinterpret_cast<char*>(lk.data())}};
    TRowSet probe{.ColumnCount = 1, .RowCount = 3, .Columns = lcols.data(), .RefCount = 1};
    std::vector<std::pair<int64_t, std::optional<std::string>>> got;
    for (auto& out : RunRowJoin(GetParam(), spec, EJoinBuildSide::Right, {probe}, {})) {
        for (int64_t i = 0; i < out.RowCount; ++i) {
            EXPECT_EQ(I64At(out.Columns[1], i), std::nullopt);
            got.emplace_back(*I64At(out.Columns[0], i), StringOrNullAt(out.Columns[2], i));
        }
        Release(&out);
    }
    std::sort(got.begin(), got.end());
    EXPECT_EQ(got, (std::vector<std::pair<int64_t, std::optional<std::string>>>{
        {4, std::nullopt}, {4, std::nullopt}, {5, std::nullopt}}));

    std::vector<int64_t> rk = {4};
    std::string rsBytes = "four";
    std::vector<int64_t> rsOffsets = {0, 4};
    std::vector<TColumn> rcols = {
        TColumn{.Data = reinterpret_cast<char*>(rk.data())},
        TColumn{.Data = rsBytes.data(), .Offsets = rsOffsets.data(), .OffsetWidth = 8},
    };
    TRowSet build{.ColumnCount = 2, .RowCount = 1, .Columns = rcols.data(), .RefCount = 1};
    EXPECT_TRUE(RunRowJoin(GetParam(), spec, EJoinBuildSide::Right, {}, {build}).empty());
}

namespace {

using TSemiAntiRow = std::tuple<std::optional<int64_t>, std::string, std::optional<int64_t>>;

// Collects (lk, lname, lv) from the output batches of a SEMI/ANTI row join,
// which carry the left columns only, and releases them.
std::vector<TSemiAntiRow> SemiAntiRows(std::vector<TRowSet> outputs) {
    std::vector<TSemiAntiRow> got;
    for (auto& out : outputs) {
        EXPECT_EQ(out.ColumnCount, 3);
        for (int64_t i = 0; i < out.RowCount; ++i) {
            got.emplace_back(
                I64At(out.Columns[0], i),
                StringAt(out.Columns[1], i),
                I64At(out.Columns[2], i));
        }
        Release(&out);
    }
    std::sort(got.begin(), got.end());
    return got;
}

} // namespace

// A SEMI/ANTI join emits each selected left row at most once, whichever side
// it builds. A left build side marks the rows the right stream matches and
// emits them once the stream ends: SEMI the marked rows, ANTI the others. A
// right build side keeps the set of right keys and emits each left row as it
// streams. Key 1 has two left rows and four right rows in two batches, and
// each left row comes out once. A NULL key matches nothing, on either side:
// ANTI emits its left rows, NOT EXISTS style, with their string and nullable
// payloads. Unselected rows of both sides take no part.
TEST_P(RowJoinStage, SemiAntiEmitsEachLeftRowOnceFromEitherBuildSide) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    auto nullableI64 = MakeNullableType(TestTypes(), i64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", nullableI64}, {"lname", TestTypes().Make<TStringType>()}, {"lv", nullableI64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", nullableI64}});

    // Left batch 1: (1, "a", 10), (2, "bb", NULL), (NULL, "n", 30), (1, "c", 40).
    TNullableColumn<int64_t> lk1({1, 2, std::nullopt, 1});
    TStringColumn lname1({"a", "bb", "n", "c"});
    TNullableColumn<int64_t> lv1({10, std::nullopt, 30, 40});
    std::vector<TColumn> lcols1 = {lk1.Column(), lname1.Column(), lv1.Column()};
    TRowSet left1{.ColumnCount = 3, .RowCount = 4, .Columns = lcols1.data(), .RefCount = 1};
    // Left batch 2: (5, "e", 50), (7, "z", 70) unselected, (NULL, "m", NULL), (2, "d", 80).
    TNullableColumn<int64_t> lk2({5, 7, std::nullopt, 2});
    TStringColumn lname2({"e", "z", "m", "d"});
    TNullableColumn<int64_t> lv2({50, 70, std::nullopt, 80});
    std::vector<uint8_t> selection2 = {1, 0, 1, 1};
    std::vector<TColumn> lcols2 = {lk2.Column(), lname2.Column(), lv2.Column()};
    TRowSet left2{
        .ColumnCount = 3,
        .RowCount = 4,
        .Columns = lcols2.data(),
        .Selection = selection2.data(),
        .RefCount = 1,
    };

    // Right batch 1: 1, 1, NULL, 9. Right batch 2: 1, 2, 5 (unselected), 1, NULL.
    TNullableColumn<int64_t> rk1({1, 1, std::nullopt, 9});
    std::vector<TColumn> rcols1 = {rk1.Column()};
    TRowSet right1{.ColumnCount = 1, .RowCount = 4, .Columns = rcols1.data(), .RefCount = 1};
    TNullableColumn<int64_t> rk2({1, 2, 5, 1, std::nullopt});
    std::vector<uint8_t> rightSelection2 = {1, 1, 0, 1, 1};
    std::vector<TColumn> rcols2 = {rk2.Column()};
    TRowSet right2{
        .ColumnCount = 1,
        .RowCount = 5,
        .Columns = rcols2.data(),
        .Selection = rightSelection2.data(),
        .RefCount = 1,
    };

    const auto null = std::nullopt;
    for (auto buildSide : {EJoinBuildSide::Left, EJoinBuildSide::Right}) {
        SCOPED_TRACE(buildSide == EJoinBuildSide::Left ? "build left" : "build right");
        for (auto type : {EJoinType::LeftSemi, EJoinType::LeftAnti}) {
            SCOPED_TRACE(JoinTypeName(type));
            for (auto* batch : {&left1, &left2, &right1, &right2}) {
                batch->RefCount = 1;
            }
            auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, type);
            auto got = SemiAntiRows(RunRowJoin(GetParam(), spec, buildSide, {left1, left2}, {right1, right2}));
            std::vector<TSemiAntiRow> expected = type == EJoinType::LeftSemi
                ? std::vector<TSemiAntiRow>{{1, "a", 10}, {1, "c", 40}, {2, "bb", null}, {2, "d", 80}}
                : std::vector<TSemiAntiRow>{{null, "m", null}, {null, "n", 30}, {5, "e", 50}};
            std::sort(expected.begin(), expected.end());
            EXPECT_EQ(got, expected);
        }
    }
}

// Without right rows SEMI emits nothing and ANTI every selected left row,
// NULL keys included; without left rows neither emits anything. Either side
// may be the build side.
TEST_P(RowJoinStage, SemiAntiEmptySides) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    auto nullableI64 = MakeNullableType(TestTypes(), i64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", nullableI64}, {"lname", TestTypes().Make<TStringType>()}, {"lv", nullableI64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", nullableI64}});

    TNullableColumn<int64_t> lk({4, std::nullopt, 4});
    TStringColumn lname({"x", "y", "z"});
    TNullableColumn<int64_t> lv({1, 2, std::nullopt});
    std::vector<TColumn> lcols = {lk.Column(), lname.Column(), lv.Column()};
    TRowSet left{.ColumnCount = 3, .RowCount = 3, .Columns = lcols.data(), .RefCount = 1};
    TNullableColumn<int64_t> rk({4});
    std::vector<TColumn> rcols = {rk.Column()};
    TRowSet right{.ColumnCount = 1, .RowCount = 1, .Columns = rcols.data(), .RefCount = 1};

    const auto null = std::nullopt;
    for (auto buildSide : {EJoinBuildSide::Left, EJoinBuildSide::Right}) {
        SCOPED_TRACE(buildSide == EJoinBuildSide::Left ? "build left" : "build right");
        for (auto type : {EJoinType::LeftSemi, EJoinType::LeftAnti}) {
            SCOPED_TRACE(JoinTypeName(type));
            auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, type);
            left.RefCount = 1;
            const auto got = SemiAntiRows(RunRowJoin(GetParam(), spec, buildSide, {left}, {}));
            const std::vector<TSemiAntiRow> expected = type == EJoinType::LeftSemi
                ? std::vector<TSemiAntiRow>{}
                : std::vector<TSemiAntiRow>{{null, "y", 2}, {4, "x", 1}, {4, "z", null}};
            EXPECT_EQ(got, expected);
            right.RefCount = 1;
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
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}, {"lv", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}});

    constexpr int64_t leftRows = 40000;
    std::vector<int64_t> lk(leftRows), lv(leftRows);
    for (int64_t i = 0; i < leftRows; ++i) {
        lk[i] = i;
        lv[i] = i * 10;
    }
    std::vector<TColumn> lcols = {
        TColumn{.Data = reinterpret_cast<char*>(lk.data())},
        TColumn{.Data = reinterpret_cast<char*>(lv.data())},
    };
    TRowSet left{.ColumnCount = 2, .RowCount = leftRows, .Columns = lcols.data(), .RefCount = 1};
    std::vector<int64_t> rk;
    for (int64_t i = 0; i < leftRows; i += 3) {
        rk.push_back(i);
    }
    const auto rightRows = static_cast<int64_t>(rk.size());
    std::vector<TColumn> rcols = {TColumn{.Data = reinterpret_cast<char*>(rk.data())}};

    for (auto buildSide : {EJoinBuildSide::Left, EJoinBuildSide::Right}) {
        SCOPED_TRACE(buildSide == EJoinBuildSide::Left ? "build left" : "build right");
        for (auto type : {EJoinType::LeftSemi, EJoinType::LeftAnti}) {
            SCOPED_TRACE(JoinTypeName(type));
            left.RefCount = 1;
            std::vector<TRowSet> rights(3, TRowSet{
                .ColumnCount = 1, .RowCount = rightRows, .Columns = rcols.data(), .RefCount = 1});
            auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, type);
            std::vector<int64_t> got;
            for (auto& out : RunRowJoin(GetParam(), spec, buildSide, {left}, rights)) {
                for (int64_t i = 0; i < out.RowCount; ++i) {
                    const auto key = *I64At(out.Columns[0], i);
                    EXPECT_EQ(*I64At(out.Columns[1], i), key * 10);
                    got.push_back(key);
                }
                Release(&out);
            }
            std::vector<int64_t> expected;
            for (int64_t i = 0; i < leftRows; ++i) {
                if ((i % 3 == 0) == (type == EJoinType::LeftSemi)) {
                    expected.push_back(i);
                }
            }
            // EmitByMark scans the arena in build order; the probe keeps the
            // stream order.
            EXPECT_EQ(got, expected);
        }
    }
}

// Probe batches larger than the chunks they are looked up in: every row takes part once,
// whichever chunk it is in. The key of build row j is j % 700 and each third key is only on
// the probe side, so rows with several matches, with none and with a NULL key lie on both
// sides of every chunk border. Both sides have unselected rows. A string key comes with a
// residual, which rejects some pairs of a key and every pair of others.
TEST_P(RowJoinStage, ProbeBatchesOfSeveralChunks) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    constexpr int64_t buildRows = 1500;
    constexpr int64_t probeRows = 9000;

    // Row j of a side has the key j % 700, or NULL, and the value j.
    struct TSide {
        std::vector<std::optional<int64_t>> Keys;
        std::vector<uint8_t> Selection;
        std::vector<uint8_t> Mask;
        std::optional<TStringColumn> Strings;
        std::optional<TNullableColumn<int64_t>> Integers;
        std::vector<int64_t> Values;
        std::vector<TColumn> Columns;

        TSide(int64_t rows, bool build, bool stringKey) {
            std::vector<bool> valid;
            std::vector<std::string> strings;
            for (int64_t j = 0; j < rows; ++j) {
                const int64_t key = j % 700;
                const bool isNull = j % 11 == 5 || (build && key % 3 == 0);
                Keys.push_back(isNull ? std::nullopt : std::optional(key));
                valid.push_back(!isNull);
                strings.push_back("a key of " + std::to_string(key));
                Selection.push_back(j % 7 != 3);
                Values.push_back(j);
            }
            Mask = ValidityMask(valid);
            if (stringKey) {
                Strings.emplace(strings);
                Columns.push_back(Strings->Column());
                Columns.back().Mask = Mask.data();
            } else {
                Integers.emplace(Keys);
                Columns.push_back(Integers->Column());
            }
            Columns.push_back(TColumn{.Data = reinterpret_cast<char*>(Values.data())});
        }

        TRowSet Batch() {
            return TRowSet{
                .ColumnCount = 2,
                .RowCount = static_cast<int64_t>(Keys.size()),
                .Columns = Columns.data(),
                .Selection = Selection.data(),
                .RefCount = 1,
            };
        }
    };

    for (const bool stringKey : {false, true}) {
        auto key = MakeNullableType(TestTypes(), stringKey ? TTypePtr(TestTypes().Make<TStringType>()) : TTypePtr(i64));
        const auto& leftType = *TestTypes().MakeStruct({{"lk", key}, {"lv", i64}});
        const auto& rightType = *TestTypes().MakeStruct({{"rk", key}, {"rv", i64}});
        for (const auto& [type, buildSide] : {
                 std::pair{EJoinType::Inner, EJoinBuildSide::Left},
                 {EJoinType::Inner, EJoinBuildSide::Right},
                 {EJoinType::Left, EJoinBuildSide::Right},
                 {EJoinType::Right, EJoinBuildSide::Left},
                 {EJoinType::LeftSemi, EJoinBuildSide::Left},
                 {EJoinType::LeftSemi, EJoinBuildSide::Right},
                 {EJoinType::LeftAnti, EJoinBuildSide::Left},
                 {EJoinType::LeftAnti, EJoinBuildSide::Right}})
        {
            const bool buildLeft = buildSide == EJoinBuildSide::Left;
            SCOPED_TRACE(testing::Message() << JoinTypeName(type) << (buildLeft ? " build left" : " build right")
                << (stringKey ? ", string key, residual" : ""));
            TSide left(buildLeft ? buildRows : probeRows, buildLeft, stringKey);
            TSide right(buildLeft ? probeRows : buildRows, !buildLeft, stringKey);
            const bool leftOnly = type == EJoinType::LeftSemi || type == EJoinType::LeftAnti;

            std::vector<TOptionalPair> expected;
            std::vector<bool> rightMatched(right.Keys.size());
            for (size_t l = 0; l < left.Keys.size(); ++l) {
                bool matched = false;
                for (size_t r = l % 700; left.Selection[l] && left.Keys[l] && r < right.Keys.size(); r += 700) {
                    if (!right.Selection[r] || !right.Keys[r] || (stringKey && left.Values[l] >= right.Values[r])) {
                        continue;
                    }
                    matched = true;
                    rightMatched[r] = true;
                    if (!leftOnly) {
                        expected.emplace_back(left.Values[l], right.Values[r]);
                    }
                }
                if (left.Selection[l]
                    && ((!matched && type == EJoinType::Left)
                        || type == (matched ? EJoinType::LeftSemi : EJoinType::LeftAnti)))
                {
                    expected.emplace_back(left.Values[l], std::nullopt);
                }
            }
            for (size_t r = 0; r < right.Keys.size(); ++r) {
                if (type == EJoinType::Right && right.Selection[r] && !rightMatched[r]) {
                    expected.emplace_back(std::nullopt, right.Values[r]);
                }
            }
            std::ranges::sort(expected);

            auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType, {{"lk", "rk"}}, type,
                stringKey ? ParseExpr("(< lv rv)") : nullptr);
            const auto rows = OutputRows(RunRowJoin(GetParam(), spec, buildSide, {left.Batch()}, {right.Batch()}),
                [leftOnly](const TRowSet& out, int64_t row) {
                    return TOptionalPair{
                        ValueAt<int64_t>(out.Columns[1], row),
                        leftOnly ? std::nullopt : ValueAt<int64_t>(out.Columns[3], row)};
                });
            EXPECT_EQ(rows, expected);
        }
    }
}

// Build rows own their strings (#1065): the build batch is given back once its
// rows are appended, before any probe, and its destroy callback overwrites the
// strings. Its selection drops two rows that would match, as a filter does. The
// key has a string and an integer column; the inner join keeps the string key
// column and a nullable string column as payload, SEMI and ANTI the keys alone.
TEST_P(RowJoinStage, BuildRowsOwnTheirStrings) {
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    auto str = TestTypes().Make<TStringType>();
    const auto& leftType = *TestTypes().MakeStruct({{"lname", str}, {"lk", i64}, {"lv", i64}});
    const auto& rightType = *TestTypes().MakeStruct(
        {{"rname", str}, {"rk", i64}, {"rnote", MakeNullableType(TestTypes(), str)}});

    TStringColumn lname({"a", "a", "b", "c", "b"});
    std::vector<int64_t> lk = {1, 2, 1, 3, 2};
    std::vector<int64_t> lv = {10, 20, 30, 40, 50};
    std::vector<TColumn> lcols = {
        lname.Column(),
        TColumn{.Data = reinterpret_cast<char*>(lk.data())},
        TColumn{.Data = reinterpret_cast<char*>(lv.data())},
    };
    std::vector<int64_t> rk = {1, 2, 1, 2, 2, 3};
    std::vector<uint8_t> selection = {1, 0, 1, 1, 1, 0};
    const auto rnoteMask = ValidityMask({true, true, true, true, false, true});
    struct TBuildStrings {
        TStringColumn Name{{"a", "a", "a", "b", "a", "c"}};
        TStringColumn Note{{"x", "drop", "yy", "zzz", "", "gone"}};
        int Destroyed = 0;
    };
    auto scribble = [](TRowSet* rs) {
        auto* strings = static_cast<TBuildStrings*>(rs->Private);
        std::ranges::fill(strings->Name.Bytes, '#');
        std::ranges::fill(strings->Note.Bytes, '#');
        ++strings->Destroyed;
    };
    auto stringAt = [](const TColumn& column, int64_t row) -> std::optional<std::string> {
        if (column.Mask && !((column.Mask[row / 8] >> (row % 8)) & 1)) {
            return std::nullopt;
        }
        return ReadString(column, row);
    };

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
    for (auto type : {EJoinType::Inner, EJoinType::LeftSemi, EJoinType::LeftAnti}) {
        SCOPED_TRACE(JoinTypeName(type));
        TBuildStrings strings;
        auto rnote = strings.Note.Column();
        rnote.Mask = rnoteMask.data();
        std::vector<TColumn> rcols = {strings.Name.Column(), TColumn{.Data = reinterpret_cast<char*>(rk.data())}, rnote};
        auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType,
            {{"lname", "rname"}, {"lk", "rk"}}, type);
        const auto kernels = compiler.CompileRowJoin(spec, /*buildIsLeft=*/false);
        NTest::TStageKernelRun run(
            kernels.Slot, RowJoinStageWords(kernels, EJoinBuildSide::Right, TestProbeHoldBytes), nullptr, 2);
        run.Add(TRowSet{
            .ColumnCount = 3,
            .RowCount = 6,
            .Columns = rcols.data(),
            .Selection = selection.data(),
            .Destroy = scribble,
            .Private = &strings,
            .RefCount = 1,
        }, 1);
        run.End(1);
        run.Run();
        EXPECT_EQ(strings.Destroyed, 1) << "the build batch is given back before the probe";
        run.Add(TRowSet{.ColumnCount = 3, .RowCount = 5, .Columns = lcols.data(), .RefCount = 1}, 0);
        run.End(0);
        run.Run();
        using TRow = std::tuple<int64_t, std::optional<std::string>, std::optional<std::string>>;
        std::vector<TRow> got;
        for (auto& out : run.TakeOutputs()) {
            for (int64_t i = 0; i < out.RowCount; ++i) {
                if (type == EJoinType::Inner) {
                    ASSERT_EQ(out.ColumnCount, 6);
                    got.emplace_back(*I64At(out.Columns[2], i), stringAt(out.Columns[3], i), stringAt(out.Columns[5], i));
                } else {
                    ASSERT_EQ(out.ColumnCount, 3);
                    got.emplace_back(*I64At(out.Columns[2], i), std::nullopt, std::nullopt);
                }
            }
            Release(&out);
        }
        std::ranges::sort(got);
        std::vector<TRow> expected;
        if (type == EJoinType::Inner) {
            expected = {{10, "a", "x"}, {10, "a", "yy"}, {20, "a", std::nullopt}, {50, "b", "zzz"}};
        } else if (type == EJoinType::LeftSemi) {
            expected = {{10, std::nullopt, std::nullopt}, {20, std::nullopt, std::nullopt}, {50, std::nullopt, std::nullopt}};
        } else {
            expected = {{30, std::nullopt, std::nullopt}, {40, std::nullopt, std::nullopt}};
        }
        EXPECT_EQ(got, expected);
    }
}

// The same on the left build side: a RIGHT join gathers the build strings of its
// pairs, an ANTI join emits by mark after the probe, also the row with a NULL key
// part from its NULL-key arena. SEMI emits by mark like ANTI.
TEST_P(RowJoinStage, BuildLeftRowsOwnTheirStrings) {
    using namespace NQumir::NAst;
    auto nullableI64 = MakeNullableType(TestTypes(), TestTypes().MakeInteger(TIntegerType::I64));
    auto str = TestTypes().Make<TStringType>();
    const auto& leftType = *TestTypes().MakeStruct(
        {{"lname", str}, {"lk", nullableI64}, {"lnote", MakeNullableType(TestTypes(), str)}});
    const auto& rightType = *TestTypes().MakeStruct({{"rname", str}, {"rk", nullableI64}, {"rv", nullableI64}});

    std::vector<int64_t> lk = {1, 2, 1, 0, 3, 1};
    const auto lkMask = ValidityMask({true, true, true, false, true, true});
    const auto lnoteMask = ValidityMask({true, true, true, true, false, true});
    std::vector<uint8_t> selection = {1, 0, 1, 1, 1, 0};
    struct TBuildStrings {
        TStringColumn Name{{"a", "a", "b", "a", "c", "a"}};
        TStringColumn Note{{"x", "drop", "yy", "zzz", "", "gone"}};
        int Destroyed = 0;
    };
    auto scribble = [](TRowSet* rs) {
        auto* strings = static_cast<TBuildStrings*>(rs->Private);
        std::ranges::fill(strings->Name.Bytes, '#');
        std::ranges::fill(strings->Note.Bytes, '#');
        ++strings->Destroyed;
    };
    TStringColumn rname({"a", "a", "c", "d"});
    std::vector<int64_t> rk = {1, 2, 3, 4};
    std::vector<int64_t> rv = {10, 20, 30, 40};
    const auto rightMask = ValidityMask({true, true, true, true});
    std::vector<TColumn> rcols = {
        rname.Column(),
        TColumn{.Data = reinterpret_cast<char*>(rk.data()), .Mask = rightMask.data()},
        TColumn{.Data = reinterpret_cast<char*>(rv.data()), .Mask = rightMask.data()},
    };
    auto stringAt = [](const TColumn& column, int64_t row) -> std::optional<std::string> {
        if (column.Mask && !((column.Mask[row / 8] >> (row % 8)) & 1)) {
            return std::nullopt;
        }
        return ReadString(column, row);
    };

    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Backend = GetParam()});
    for (auto type : {EJoinType::Right, EJoinType::LeftAnti}) {
        SCOPED_TRACE(JoinTypeName(type));
        TBuildStrings strings;
        auto lnote = strings.Note.Column();
        lnote.Mask = lnoteMask.data();
        std::vector<TColumn> lcols = {
            strings.Name.Column(),
            TColumn{.Data = reinterpret_cast<char*>(lk.data()), .Mask = lkMask.data()},
            lnote,
        };
        auto spec = NKernel::BuildJoinKernelSpec(TestTypes(), leftType, rightType,
            {{"lname", "rname"}, {"lk", "rk"}}, type);
        const auto kernels = compiler.CompileRowJoin(spec, /*buildIsLeft=*/true);
        NTest::TStageKernelRun run(
            kernels.Slot, RowJoinStageWords(kernels, EJoinBuildSide::Left, TestProbeHoldBytes), nullptr, 2);
        run.Add(TRowSet{
            .ColumnCount = 3,
            .RowCount = 6,
            .Columns = lcols.data(),
            .Selection = selection.data(),
            .Destroy = scribble,
            .Private = &strings,
            .RefCount = 1,
        }, 0);
        run.End(0);
        run.Run();
        EXPECT_EQ(strings.Destroyed, 1) << "the build batch is given back before the probe";
        run.Add(TRowSet{.ColumnCount = 3, .RowCount = 4, .Columns = rcols.data(), .RefCount = 1}, 1);
        run.End(1);
        run.Run();
        using TRow = std::tuple<std::optional<int64_t>, std::optional<std::string>, std::optional<std::string>>;
        std::vector<TRow> got;
        for (auto& out : run.TakeOutputs()) {
            ASSERT_EQ(out.ColumnCount, type == EJoinType::Right ? 6 : 3);
            for (int64_t i = 0; i < out.RowCount; ++i) {
                got.emplace_back(type == EJoinType::Right ? I64At(out.Columns[5], i) : std::nullopt,
                    stringAt(out.Columns[0], i), stringAt(out.Columns[2], i));
            }
            Release(&out);
        }
        std::ranges::sort(got);
        std::vector<TRow> expected;
        if (type == EJoinType::Right) {
            expected = {{10, "a", "x"}, {20, std::nullopt, std::nullopt}, {30, "c", std::nullopt},
                {40, std::nullopt, std::nullopt}};
        } else {
            expected = {{std::nullopt, "a", "zzz"}, {std::nullopt, "b", "yy"}};
        }
        EXPECT_EQ(got, expected);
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
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const bool buildLeft = type == EJoinType::LeftSemi || type == EJoinType::LeftAnti;
    const auto& keyOnly = *TestTypes().MakeStruct({{buildLeft ? "rk" : "lk", i64}});
    const auto& keyValue = *TestTypes().MakeStruct({{buildLeft ? "lk" : "rk", i64}, {buildLeft ? "lv" : "rv", i64}});

    constexpr int64_t probeRows = 80000;
    constexpr int64_t probeBatchRows = probeRows / 2;
    constexpr int64_t buildRows = 60000;
    std::vector<int64_t> probeKeys(probeRows);
    for (int64_t i = 0; i < probeRows; ++i) {
        probeKeys[i] = i;
    }
    std::vector<int64_t> buildKeys(buildRows);
    std::vector<int64_t> buildValues(buildRows);
    for (int64_t i = 0; i < buildRows; ++i) {
        buildKeys[i] = 2 * i;
        buildValues[i] = 6 * i;
    }
    std::vector<TColumn> buildCols = {
        TColumn{.Data = reinterpret_cast<char*>(buildKeys.data())},
        TColumn{.Data = reinterpret_cast<char*>(buildValues.data())},
    };
    std::vector<std::vector<TColumn>> probeCols = {
        {TColumn{.Data = reinterpret_cast<char*>(probeKeys.data())}},
        {TColumn{.Data = reinterpret_cast<char*>(probeKeys.data() + probeBatchRows)}},
    };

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
        for (auto& columns : probeCols) {
            task.Add(TRowSet{
                .ColumnCount = 1,
                .RowCount = probeBatchRows,
                .Columns = columns.data(),
                .Destroy = [](TRowSet* batch) { ++*static_cast<int*>(batch->Private); },
                .Private = &run.DestroyedProbes,
                .RefCount = 1,
            }, 1 - build);
            EXPECT_TRUE(task.Taken(1 - build));
        }
        task.End(1 - build);
        task.Push(TRowSet{.ColumnCount = 2, .RowCount = buildRows, .Columns = buildCols.data(), .RefCount = 1}, build);
        task.End(build);
        auto result = NScheduler::ETaskResult::OK;
        while (result != NScheduler::ETaskResult::FINISHED && !(stopAfterFirst && !run.Chunks.empty())) {
            result = task.Step();
            for (auto& out : task.TakeOutputs()) {
                if (run.Chunks.empty()) {
                    run.RetainedAtFirstOutput = counters.RetainedInputBytes;
                }
                for (int64_t i = 0; i < out.RowCount; ++i) {
                    run.Rows.push_back({I64At(out.Columns[0], i), I64At(out.Columns[1], i),
                        out.ColumnCount > 2 ? I64At(out.Columns[2], i) : std::nullopt});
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
    using namespace NQumir::NAst;
    auto i64 = TestTypes().MakeInteger(TIntegerType::I64);
    const auto& leftType = *TestTypes().MakeStruct({{"lk", i64}, {"lv", i64}});
    const auto& rightType = *TestTypes().MakeStruct({{"rk", i64}, {"rv", i64}});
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
