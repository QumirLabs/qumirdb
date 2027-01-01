#include <gtest/gtest.h>
#include "stage_kernel_test_util.h"
#include "test_batch.h"
#include "test_types.h"

#include <stdint.h>

#include <qdb/exec/instrumentation/operator.h>
#include <qdb/exec/planner_helpers.h>
#include <qdb/kernel/finalize.h>
#include <qdb/kernel/kept_inputs.h>
#include <qdb/kernel/lib.h>
#include <qdb/plan/types/nullable.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/runner/runner_llvm.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <numeric>
#include <optional>
#include <random>
#include <tuple>
#include <type_traits>
#include <vector>

namespace {

/*
123
^
 ^
  ^
example: 123, 120, 341, 145

sort by 0
0 -> 1
1 -> 1 -> 2
3 -> 1 -> 3
5 -> 1 -> 4

*/

template<typename T>
requires (std::is_integral_v<T> && !std::is_same_v<T, bool>)
auto RadixKey(T x) {
    using U = std::make_unsigned_t<T>;
    U u = std::bit_cast<U>(x);

    if constexpr (std::is_signed_v<T>) {
        u ^= (U(1) << (sizeof(T) * 8 - 1));
    }

    return u;
}

// Every NaN is one key above +inf, and -0 is the key of +0.
uint32_t RadixKey(float x) {
    if (std::isnan(x)) {
        return 0xffffffffU;
    }
    uint32_t u = std::bit_cast<uint32_t>(x == 0.0f ? 0.0f : x);
    uint32_t sign = u >> 31;
    uint32_t mask = (-sign) | 0x80000000U;
    return u ^ mask;
}

uint64_t RadixKey(double x) {
    if (std::isnan(x)) {
        return 0xffffffffffffffffULL;
    }
    uint64_t u = std::bit_cast<uint64_t>(x == 0.0 ? 0.0 : x);
    uint64_t sign = u >> 63;
    uint64_t mask = (-sign) | 0x8000000000000000ULL;
    return u ^ mask;
}

const char* TestRadixWrapperSource = R"(
(block
  (fun test_radix_key_i32 ((var value i32)) -> u64
    (block
      (return (call qumir_radix_key value))))

  (fun test_radix_key_f64 ((var value f64)) -> u64
    (block
      (return (call qumir_radix_key value))))

  (fun test_radix_key_f32 ((var value f32)) -> u64
    (block
      (return (call qumir_radix_key value)))))
)";

std::unique_ptr<NQumir::TLLVMRunner> CompileRadixOperation(
    const std::string& entryName,
    void*& entry)
{
    std::vector<NQumir::NAst::TExprPtr> programStmts;
    auto addLibrary = [&](const std::string& name, bool skipUse) -> bool {
        auto library = NQdb::NKernel::ParseFunctionLibrary(NQdb::TestTypes(),
            NQdb::NKernel::ReadKernel("sort", name));
        if (!library) {
            ADD_FAILURE() << library.error().ToString();
            return false;
        }
        for (auto& stmt : *library) {
            if (skipUse && NQumir::NAst::TMaybeNode<NQumir::NAst::TUseExpr>(stmt)) {
                continue;
            }
            programStmts.push_back(std::move(stmt));
        }
        return true;
    };
    if (!addLibrary("radix.oz", false)) {
        return {};
    }
    auto wrappers = NQdb::NKernel::ParseFunctionLibrary(NQdb::TestTypes(), TestRadixWrapperSource);
    if (!wrappers) {
        ADD_FAILURE() << wrappers.error().ToString();
        return {};
    }
    for (auto& stmt : *wrappers) {
        programStmts.push_back(std::move(stmt));
    }

    NQumir::TLLVMRunnerOptions options;
    options.CoreInput = true;
    options.NativeCode = true;
    options.AllowOverloads = true;
    auto runner = std::make_unique<NQumir::TLLVMRunner>(options, nullptr, &NQdb::TestTypes());
    auto program = NQumir::MakeIntrusive<NQumir::NAst::TBlockExpr>(
        NQumir::TLocation{}, std::move(programStmts));
    std::string error;
    entry = runner->CompileKernelAst(program, entryName, &error);
    EXPECT_NE(entry, nullptr) << error;
    return runner;
}

} // namespace

TEST(SortRadixOz, NumericKeysMatchPrototype) {
    void* i32Entry = nullptr;
    auto i32Runner = CompileRadixOperation("test_radix_key_i32", i32Entry);
    ASSERT_NE(i32Entry, nullptr);
    auto i32Key = reinterpret_cast<uint64_t(*)(int32_t)>(i32Entry);
    EXPECT_EQ(i32Key(std::numeric_limits<int32_t>::min()), RadixKey(std::numeric_limits<int32_t>::min()));
    EXPECT_EQ(i32Key(-1), RadixKey(-1));
    EXPECT_EQ(i32Key(0), RadixKey(0));
    EXPECT_EQ(i32Key(42), RadixKey(42));
    EXPECT_EQ(i32Key(std::numeric_limits<int32_t>::max()), RadixKey(std::numeric_limits<int32_t>::max()));

    void* f64Entry = nullptr;
    auto f64Runner = CompileRadixOperation("test_radix_key_f64", f64Entry);
    ASSERT_NE(f64Entry, nullptr);
    auto f64Key = reinterpret_cast<uint64_t(*)(double)>(f64Entry);
    // Subnormals and DBL_MAX are the neighbours of the zeros and of the infinities.
    using TLimits = std::numeric_limits<double>;
    const double inf = TLimits::infinity();
    const double nan = TLimits::quiet_NaN();
    const double maxSubnormal = std::nextafter(TLimits::min(), 0.0);
    const std::vector<double> ascending = {
        -inf, -TLimits::max(), -2345.6, -TLimits::min(), -maxSubnormal, -TLimits::denorm_min(),
        0.0, TLimits::denorm_min(), maxSubnormal, TLimits::min(), 1.2, 555.99, TLimits::max(), inf, nan};
    for (size_t i = 0; i < ascending.size(); ++i) {
        EXPECT_EQ(f64Key(ascending[i]), RadixKey(ascending[i])) << i;
        if (i > 0) {
            EXPECT_LT(f64Key(ascending[i - 1]), f64Key(ascending[i])) << i;
        }
    }
    EXPECT_EQ(f64Key(-0.0), f64Key(0.0));
    const double negNan = std::bit_cast<double>(0xfff8000000000001ULL);
    EXPECT_EQ(f64Key(negNan), RadixKey(negNan));
    EXPECT_EQ(f64Key(negNan), f64Key(nan));
}

TEST(SortRadixOz, F32KeyMatchesPrototypeAndKeepsFloatOrder) {
    void* entry = nullptr;
    auto runner = CompileRadixOperation("test_radix_key_f32", entry);
    ASSERT_NE(entry, nullptr);
    auto f32Key = reinterpret_cast<uint64_t(*)(float)>(entry);
    // The order of the f64 key: NaN after +inf, -0.0 and 0.0 are one key.
    const float inf = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const std::vector<float> ascending = {
        -inf, -3.4e38f, -2345.6f, -1.0f, -1e-45f, 0.0f, 1e-45f, 1.2f, 555.99f,
        3.4e38f, inf, nan};
    for (size_t i = 0; i < ascending.size(); ++i) {
        EXPECT_EQ(f32Key(ascending[i]), RadixKey(ascending[i])) << i;
        EXPECT_LE(f32Key(ascending[i]), 0xffffffffULL) << i;
        if (i > 0) {
            EXPECT_LT(f32Key(ascending[i - 1]), f32Key(ascending[i])) << i;
        }
    }
    EXPECT_EQ(f32Key(-0.0f), f32Key(0.0f));
    // A NaN with the sign bit set is the same key as any other NaN.
    const float negNan = std::bit_cast<float>(0xffc00000U);
    EXPECT_EQ(f32Key(negNan), RadixKey(negNan));
    EXPECT_EQ(f32Key(negNan), f32Key(nan));
}

namespace {

using namespace NQdb;

using TSortRows = TRowsOf<int64_t, int64_t>;
using TSortRow = TSortRows::value_type;

// The sort stage on the kernel ABI (#298), built for each backend and driven by
// TKernelTask: it takes every batch, then outputs the sorted rows a batch per call.
class SortKernelTask : public testing::TestWithParam<EKernelBackend> {
protected:
    // The stage over (k, v); a top-sort keeping `limit` rows when set.
    TStageKernel Compile(const std::vector<TSortKey>& keys, std::optional<int64_t> limit, bool nullableK = false) {
        auto i64 = TestTypes().MakeInteger();
        const auto inputType = TestTypes().MakeStruct({
            {"k", nullableK ? MakeNullableType(TestTypes(), i64) : i64}, {"v", i64}});
        return BuildSortPlanData(TestTypes(), inputType, keys, limit ? "top-sort" : "sort", limit, {
            .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &Kernels_, .Backend = GetParam()});
    }

    // The stage over (k string, v i64).
    TStageKernel CompileStringKey(const std::vector<TSortKey>& keys, bool nullable) {
        auto string = TestTypes().Make<NQumir::NAst::TStringType>();
        const auto inputType = TestTypes().MakeStruct({
            {"k", nullable ? MakeNullableType(TestTypes(), string) : string}, {"v", TestTypes().MakeInteger()}});
        return BuildSortPlanData(TestTypes(), inputType, keys, "sort", std::nullopt, {
            .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &Kernels_, .Backend = GetParam()});
    }

    // The output batches of the stage over copies of the batches, which it releases.
    std::vector<TRowSet> Run(const TStageKernel& plan, std::vector<TBatch> batches) {
        int released = 0;
        std::vector<TRowSet> inputs;
        for (auto& batch : batches) {
            inputs.push_back(batch.Once(released));
        }
        auto outputs = NTest::RunKernelTask(Kernels_[plan.Index].Slot, plan.Words, std::move(inputs));
        EXPECT_EQ(released, std::ssize(batches));
        return outputs;
    }

    // Its output rows.
    TSortRows RunRows(const TStageKernel& plan, const std::vector<TBatch>& batches) {
        return AllRows<int64_t, int64_t>(Run(plan, batches));
    }

    std::vector<TGeneratedKernel> Kernels_;
};

TEST_P(SortKernelTask, OutputsTheSortedRowsABatchPerCall) {
    std::mt19937 random(7);
    std::uniform_int_distribution<int64_t> keyDistribution(-50, 50);
    std::vector<TBatch> batches;
    TSortRows expected;
    for (const int64_t from : {0, 1000, 2000}) {
        const auto keys = Each(1000, [&](int64_t) { return keyDistribution(random); });
        // The second batch selects its even rows.
        std::vector<uint8_t> selection;
        for (int64_t row = 0; row < 1000; ++row) {
            const bool selected = from != 1000 || row % 2 == 0;
            selection.push_back(selected ? 0xff : 0);
            if (selected) {
                expected.emplace_back(keys[row], from + row);
            }
        }
        batches.push_back(TBatch(I64(keys), I64(Range(from, 1000)))
            .Select(from == 1000 ? selection : std::vector<uint8_t>{}));
    }
    std::sort(expected.begin(), expected.end(), [](const TSortRow& a, const TSortRow& b) {
        return std::tuple(-*std::get<0>(a), std::get<1>(a)) < std::tuple(-*std::get<0>(b), std::get<1>(b));
    });

    const auto plan = Compile({{.Column = "k", .Direction = ESortDirection::Desc}, {.Column = "v"}}, std::nullopt);
    auto outputs = Run(plan, batches);
    ASSERT_EQ(outputs.size(), 3u);
    EXPECT_EQ(outputs[0].RowCount, 1024);
    EXPECT_EQ(outputs[1].RowCount, 1024);
    EXPECT_EQ((AllRows<int64_t, int64_t>(std::move(outputs))), expected);
}

// A batch much larger than the limit goes through the heap, a small one
// through the radix sort; both merge into the kept rows.
TEST_P(SortKernelTask, KeepsTheFirstRowsOfATopSort) {
    std::mt19937 random(11);
    std::vector<TBatch> batches;
    TSortRows all;
    for (const int64_t size : {100, 8, 30}) {
        const auto keys = Each(size, [&](int64_t) { return std::uniform_int_distribution<int64_t>(0, 20)(random); });
        const auto values = Range(std::ssize(all), size);
        for (int64_t row = 0; row < size; ++row) {
            all.emplace_back(keys[row], values[row]);
        }
        batches.emplace_back(I64(keys), I64(values));
    }
    std::sort(all.begin(), all.end());
    const std::vector<TSortKey> keys = {{.Column = "k"}, {.Column = "v"}};

    EXPECT_EQ(RunRows(Compile(keys, 5), batches), TSortRows(all.begin(), all.begin() + 5));
    EXPECT_TRUE(Run(Compile(keys, 0), batches).empty());
}

TEST_P(SortKernelTask, OrdersNullKeysAsAsked) {
    const std::vector<TBatch> batches = {TBatch(I64({30, 0, 10, 0, 20}).Null({1, 3}), I64({1, 2, 3, 4, 5}))};
    const TSortRows ascending = {{10, 3}, {20, 5}, {30, 1}, {std::nullopt, 2}, {std::nullopt, 4}};
    const TSortRows descending = {{std::nullopt, 2}, {std::nullopt, 4}, {30, 1}, {20, 5}, {10, 3}};
    const std::vector<TSortKey> asc = {{.Column = "k"}, {.Column = "v"}};
    const std::vector<TSortKey> desc = {{.Column = "k", .Direction = ESortDirection::Desc}, {.Column = "v"}};

    EXPECT_EQ(RunRows(Compile(asc, std::nullopt, true), batches), ascending);
    EXPECT_EQ(RunRows(Compile(desc, std::nullopt, true), batches), descending);
    EXPECT_EQ(RunRows(Compile(desc, 3, true), batches), TSortRows(descending.begin(), descending.begin() + 3));
}

// Strings of a shared prefix longer than 8 bytes, duplicates, empty strings and zero bytes, in
// batches that start their offsets at a base, with Data at that byte, as the Parquet source slices
// a buffer.
TEST_P(SortKernelTask, SortsStringKeys) {
    std::mt19937 random(42);
    using TStringRows = TRowsOf<std::string, int64_t>;
    // Every 7th row is NULL when the key is nullable and an empty string when it is not.
    auto isNull = [](int64_t v) { return v % 7 == 0; };
    const auto keys = Each(500, [&](int64_t v) {
        std::string value = (v % 250 % 3 == 0) ? "shared-prefix-longer-than-8-" : "";
        const int length = static_cast<int>(random() % 12);
        for (int i = 0; i < length; ++i) {
            value += "\0abc"[random() % 4];
        }
        return isNull(v) ? std::string() : value;
    });
    auto batch = [&](int64_t from, int32_t firstOffset, bool nullable) {
        auto column = Str<int32_t>({keys.begin() + from, keys.begin() + from + 250}, firstOffset);
        std::vector<int64_t> nulls;
        for (int64_t row = 0; row < 250; ++row) {
            if (isNull(from + row)) {
                nulls.push_back(row);
            }
        }
        return TBatch(nullable ? std::move(column).Null(nulls) : column, I64(Range(from, 250)));
    };

    for (bool nullable : {true, false}) {
        for (bool desc : {false, true}) {
            TStringRows expected;
            for (int64_t v = 0; v < 500; ++v) {
                expected.emplace_back(nullable && isNull(v) ? std::nullopt : std::optional(keys[v]), v);
            }
            // NULLs sort last ascending and first descending.
            std::sort(expected.begin(), expected.end(), [&](const auto& a, const auto& b) {
                const auto& [aKey, aValue] = a;
                const auto& [bKey, bValue] = b;
                if (aKey.has_value() != bKey.has_value()) {
                    return aKey.has_value() != desc;
                }
                if (aKey != bKey) {
                    return desc ? bKey < aKey : aKey < bKey;
                }
                return aValue < bValue;
            });
            const auto plan = CompileStringKey({
                {.Column = "k", .Direction = desc ? ESortDirection::Desc : ESortDirection::Asc}, {.Column = "v"}}, nullable);
            auto outputs = Run(plan, {batch(0, 0, nullable), batch(250, 1000, nullable)});
            EXPECT_EQ((AllRows<std::string, int64_t>(std::move(outputs))), expected)
                << "nullable " << nullable << " desc " << desc;
        }
    }
}

TEST_P(SortKernelTask, FinishesAnEmptyInputWithoutOutput) {
    EXPECT_TRUE(Run(Compile({{.Column = "k"}}, std::nullopt), {}).empty());
    EXPECT_TRUE(Run(Compile({{.Column = "k"}}, 10), {}).empty());
}

// The call without input asks for the next output: there is none before the end
// of the input. The stage copies the rows it keeps and leaves each batch to the
// host; after the end each call without input takes the next batch of rows.
TEST_P(SortKernelTask, KeepsEachBatchUntilItsLastRowIsOutput) {
    const auto plan = Compile({{.Column = "v", .Direction = ESortDirection::Desc}}, std::nullopt);
    const auto& slot = *Kernels_[plan.Index].Slot;
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TKeptInputs kept;
    TKernelTaskScope keptScope(kept);
    TStringArena strings;
    const TKernelParams params{.Strings = &strings, .Words = plan.Words.data()};
    auto* state = slot.Call<TKernelCreateFn>(0, &params);
    const auto execute = [&](int64_t port, TRowSet* input) {
        TRowSet output = {};
        const int64_t status = slot.Call<TKernelExecuteFn>(1, state, port, input, &output);
        TSortRows rows;
        if (output.RowCount > 0 || output.Private) {
            AdoptKernelOwnedRowSet(output);
            rows = Rows<int64_t, int64_t>(output);
            Release(&output);
        }
        return std::pair(status, rows);
    };

    EXPECT_EQ(execute(KernelNoInput, nullptr), std::pair(int64_t{KernelNeedInput}, TSortRows{}));
    // All of high is in the first output.
    TBatch high(I64(std::vector<int64_t>(500)), I64(Range(1000, 500)));
    TBatch low(I64(std::vector<int64_t>(1000)), I64(Range(0, 1000)));
    int highReleased = 0;
    int lowReleased = 0;
    for (auto [batch, released] : {std::pair(&high, &highReleased), std::pair(&low, &lowReleased)}) {
        auto input = batch->Once(*released);
        kept.Lend(&input);
        EXPECT_EQ(execute(0, &input).first, KernelNeedInput);
        // Kept without a copy: the call's release no longer frees the batch.
        EXPECT_EQ(input.Destroy, nullptr);
        Release(&input);
    }
    EXPECT_EQ(highReleased + lowReleased, 0);

    const auto [first, firstRows] = execute(0, nullptr);
    EXPECT_EQ(first, KernelHasOutput);
    ASSERT_EQ(firstRows.size(), 1024u);
    EXPECT_EQ(firstRows.front(), TSortRow(0, 1499));
    EXPECT_EQ(highReleased, 1);
    EXPECT_EQ(lowReleased, 0);
    const auto [last, lastRows] = execute(KernelNoInput, nullptr);
    EXPECT_EQ(last, KernelFinished);
    ASSERT_EQ(lastRows.size(), 476u);
    EXPECT_EQ(lastRows.back(), TSortRow(0, 0));
    EXPECT_EQ(lowReleased, 1);
}

// The retained-input observation runs the instrumentation kernel from inside the
// sort kernel, through an extern: a call into the program that is already running.
TEST_P(SortKernelTask, ObservesRetainedInputsFromInsideTheKernel) {
    auto i64 = TestTypes().MakeInteger();
    const auto inputType = TestTypes().MakeStruct({{"k", i64}, {"v", i64}});
    TKernelCompilerOptions options{
        .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &Kernels_, .BindNow = false, .Backend = GetParam()};
    const auto plan = BuildSortPlanData(TestTypes(), inputType, {{.Column = "k"}, {.Column = "v"}}, "sort", std::nullopt, options);
    TOperatorInstrumentation counters;
    counters.Kernel = TKernelCompiler(options).CompileInstrumentation();
    counters.Inputs.push_back(TRowSetInstrumentation{.Kernel = counters.Kernel, .Widths = {8, 8}});
    FinalizeKernels(Kernels_, SharedTestTypes(), TestAnnotation(), GetParam());

    const std::vector<TBatch> batches = {
        TBatch(I64({3, 1, 2}), I64({30, 10, 20})), TBatch(I64({6, 4, 5}), I64({60, 40, 50}))};
    TExecutionState state(1);
    TExecutionContext worker{.State = &state};
    TTaskExecutionGuard pin(worker, 0, &counters);
    EXPECT_EQ(RunRows(plan, batches), (TSortRows{{1, 10}, {2, 20}, {3, 30}, {4, 40}, {5, 50}, {6, 60}}));
    EXPECT_EQ(counters.RetainedInputPeakBytes, 2 * 3 * 2 * 8u);
}

QDB_INSTANTIATE_BACKEND_TESTS(SortKernelTask);

} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    return RUN_ALL_TESTS();
}
