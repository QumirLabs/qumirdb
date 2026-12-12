#include <gtest/gtest.h>
#include "stage_kernel_test_util.h"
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
#include <array>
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
  (fun test_radix_sort_indices_u8
       ((var values <ptr u8>)
        (var indices <ptr u32>)
        (var work <ptr u32>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool))
    (block
      (call radix_sort_indices values indices work counts n (: 8 i64) desc)))

  (fun test_radix_sort_indices_i8
       ((var values <ptr i8>)
        (var indices <ptr u32>)
        (var work <ptr u32>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool))
    (block
      (call radix_sort_indices values indices work counts n (: 8 i64) desc)))

  (fun test_radix_sort_indices_u16
       ((var values <ptr u16>)
        (var indices <ptr u32>)
        (var work <ptr u32>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool))
    (block
      (call radix_sort_indices values indices work counts n (: 16 i64) desc)))

  (fun test_radix_sort_indices_i16
       ((var values <ptr i16>)
        (var indices <ptr u32>)
        (var work <ptr u32>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool))
    (block
      (call radix_sort_indices values indices work counts n (: 16 i64) desc)))

  (fun test_radix_sort_indices_u32
       ((var values <ptr u32>)
        (var indices <ptr u32>)
        (var work <ptr u32>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool))
    (block
      (call radix_sort_indices values indices work counts n (: 32 i64) desc)))

  (fun test_radix_sort_indices_i32
       ((var values <ptr i32>)
        (var indices <ptr u32>)
        (var work <ptr u32>)
        (var counts <ptr u32>)
        (var n i64)
        (var desc bool))
    (block
      (call radix_sort_indices values indices work counts n (: 32 i64) desc)))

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

template<typename T>
std::vector<uint32_t> StableSortedIndices(const std::vector<T>& values) {
    std::vector<uint32_t> expected(values.size());
    std::iota(expected.begin(), expected.end(), 0);
    std::stable_sort(expected.begin(), expected.end(), [&](uint32_t lhs, uint32_t rhs) {
        return values[lhs] < values[rhs];
    });
    return expected;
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

// Sorts `values` ascending through the oz entry `name` and expects the stable order.
template <class T>
void ExpectRadixSortsAscending(const char* name, std::vector<T> values)
{
    void* entry = nullptr;
    auto runner = CompileRadixOperation(name, entry);
    ASSERT_NE(entry, nullptr);
    auto sort = reinterpret_cast<void(*)(T*, uint32_t*, uint32_t*, uint32_t*, int64_t, bool)>(entry);

    std::vector<uint32_t> indices(values.size());
    std::vector<uint32_t> work(values.size());
    std::vector<uint32_t> counts(256);
    std::iota(indices.begin(), indices.end(), 0);

    sort(values.data(), indices.data(), work.data(), counts.data(), values.size(), false);
    EXPECT_EQ(indices, StableSortedIndices(values));
}

TEST(SortRadixOz, SortsU32IndicesAscending) {
    ExpectRadixSortsAscending<uint32_t>("test_radix_sort_indices_u32", {7, 3, 7, 1, 9, 3, 0, 7});
}

TEST(SortRadixOz, SortsU8IndicesAscending) {
    ExpectRadixSortsAscending<uint8_t>("test_radix_sort_indices_u8", {7, 3, 7, 1, 255, 3, 0, 7});
}

TEST(SortRadixOz, SortsI8IndicesAscending) {
    ExpectRadixSortsAscending<int8_t>("test_radix_sort_indices_i8",
        {-7, 3, -7, 1, 127, 3, 0, std::numeric_limits<int8_t>::min()});
}

TEST(SortRadixOz, SortsU16IndicesAscending) {
    ExpectRadixSortsAscending<uint16_t>("test_radix_sort_indices_u16", {700, 3, 700, 1, 65535, 3, 0, 7});
}

TEST(SortRadixOz, SortsI16IndicesAscending) {
    ExpectRadixSortsAscending<int16_t>("test_radix_sort_indices_i16",
        {-700, 3, -700, 1, 32767, 3, 0, std::numeric_limits<int16_t>::min()});
}

TEST(SortRadixOz, SortsU32IndicesDescendingStably) {
    void* entry = nullptr;
    auto runner = CompileRadixOperation("test_radix_sort_indices_u32", entry);
    ASSERT_NE(entry, nullptr);
    auto sort = reinterpret_cast<void(*)(uint32_t*, uint32_t*, uint32_t*, uint32_t*, int64_t, bool)>(entry);

    std::vector<uint32_t> values = {7, 3, 7, 1, 9, 3, 0, 7};
    std::vector<uint32_t> indices(values.size());
    std::vector<uint32_t> work(values.size());
    std::vector<uint32_t> counts(256);
    std::iota(indices.begin(), indices.end(), 0);

    sort(values.data(), indices.data(), work.data(), counts.data(), values.size(), true);

    std::vector<uint32_t> expected(values.size());
    std::iota(expected.begin(), expected.end(), 0);
    std::stable_sort(expected.begin(), expected.end(), [&](uint32_t lhs, uint32_t rhs) {
        return values[lhs] > values[rhs];
    });
    EXPECT_EQ(indices, expected);
}

TEST(SortRadixOz, GenericSortUsesI32RadixKeyOverload) {
    void* entry = nullptr;
    auto runner = CompileRadixOperation("test_radix_sort_indices_i32", entry);
    ASSERT_NE(entry, nullptr);
    auto sort = reinterpret_cast<void(*)(int32_t*, uint32_t*, uint32_t*, uint32_t*, int64_t, bool)>(entry);

    std::vector<int32_t> values = {-7, 3, -7, 1, 9, 3, 0, std::numeric_limits<int32_t>::min()};
    std::vector<uint32_t> indices(values.size());
    std::vector<uint32_t> work(values.size());
    std::vector<uint32_t> counts(256);
    std::iota(indices.begin(), indices.end(), 0);

    sort(values.data(), indices.data(), work.data(), counts.data(), values.size(), false);
    EXPECT_EQ(indices, StableSortedIndices(values));
}

namespace {

using namespace NQdb;

void CountRelease(TRowSet* rowSet) {
    ++*static_cast<int*>(rowSet->Private);
}

// A batch of (k, v) i64 rows; KMask, when set, is the validity of k.
struct TSortBatch {
    std::vector<int64_t> K;
    std::vector<int64_t> V;
    std::vector<uint8_t> KMask;
    std::vector<uint8_t> Selection;
    std::array<TColumn, 2> Columns{};

    TRowSet RowSet(int* released) {
        Columns = {
            TColumn{.Data = reinterpret_cast<char*>(K.data()), .Mask = KMask.empty() ? nullptr : KMask.data()},
            TColumn{.Data = reinterpret_cast<char*>(V.data())},
        };
        return TRowSet{
            .Columns = Columns.data(),
            .ColumnCount = 2,
            .RowCount = static_cast<int64_t>(K.size()),
            .Selection = Selection.empty() ? nullptr : Selection.data(),
            .Destroy = CountRelease,
            .Private = released,
            .RefCount = 1,
        };
    }
};

// One output row: k, or nullopt for NULL, and v.
using TSortRow = std::pair<std::optional<int64_t>, int64_t>;

bool KValid(const TColumn& column, int64_t row) {
    return !column.Mask || ((column.Mask[row / 8] >> (row % 8)) & 1) != 0;
}

std::vector<TSortRow> Rows(const TRowSet& rows) {
    const auto* k = reinterpret_cast<const int64_t*>(rows.Columns[0].Data);
    const auto* v = reinterpret_cast<const int64_t*>(rows.Columns[1].Data);
    std::vector<TSortRow> out;
    for (int64_t row = 0; row < rows.RowCount; ++row) {
        out.emplace_back(KValid(rows.Columns[0], row) ? std::optional(k[row]) : std::nullopt, v[row]);
    }
    return out;
}

// The sort stage on the kernel ABI (#298), built for each backend and driven by
// TKernelTask: it takes every batch, then outputs the sorted rows a batch per call.
class SortKernelTask : public testing::TestWithParam<EKernelBackend> {
protected:
    // The stage over (k, v); a top-sort keeping `limit` rows when set.
    TSortPlanData Compile(const std::vector<TSortKey>& keys, std::optional<int64_t> limit, bool nullableK = false) {
        auto i64 = TestTypes().MakeInteger();
        const auto inputType = TestTypes().MakeStruct({
            {"k", nullableK ? MakeNullableType(TestTypes(), i64) : i64}, {"v", i64}});
        return BuildSortPlanData(TestTypes(), inputType, keys, limit ? "top-sort" : "sort", limit, {
            .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &Kernels_, .Backend = GetParam()});
    }

    // The stage over (k string, v i64).
    TSortPlanData CompileStringKey(const std::vector<TSortKey>& keys, bool nullable) {
        auto string = TestTypes().Make<NQumir::NAst::TStringType>();
        const auto inputType = TestTypes().MakeStruct({
            {"k", nullable ? MakeNullableType(TestTypes(), string) : string}, {"v", TestTypes().MakeInteger()}});
        return BuildSortPlanData(TestTypes(), inputType, keys, "sort", std::nullopt, {
            .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &Kernels_, .Backend = GetParam()});
    }

    // The output batches of the stage over the batches, which it releases.
    std::vector<std::vector<TSortRow>> Run(const TSortPlanData& plan, std::vector<TSortBatch>& batches) {
        int released = 0;
        std::vector<TRowSet> inputs;
        for (auto& batch : batches) {
            inputs.push_back(batch.RowSet(&released));
        }
        auto outputs = NTest::RunKernelTask(Kernels_[plan.Kernel].Slot, plan.Words, std::move(inputs));
        EXPECT_EQ(released, static_cast<int>(batches.size()));
        std::vector<std::vector<TSortRow>> rows;
        for (auto& output : outputs) {
            rows.push_back(Rows(output));
            Release(&output);
        }
        return rows;
    }

    std::vector<TGeneratedKernel> Kernels_;
};

std::vector<TSortRow> Concat(const std::vector<std::vector<TSortRow>>& batches) {
    std::vector<TSortRow> rows;
    for (const auto& batch : batches) {
        rows.insert(rows.end(), batch.begin(), batch.end());
    }
    return rows;
}

TEST_P(SortKernelTask, OutputsTheSortedRowsABatchPerCall) {
    std::mt19937 random(7);
    std::uniform_int_distribution<int64_t> keyDistribution(-50, 50);
    std::vector<TSortBatch> batches(3);
    std::vector<TSortRow> expected;
    int64_t v = 0;
    for (size_t b = 0; b < batches.size(); ++b) {
        for (int i = 0; i < 1000; ++i, ++v) {
            batches[b].K.push_back(keyDistribution(random));
            batches[b].V.push_back(v);
            // The second batch selects its even rows.
            if (b == 1) {
                batches[b].Selection.push_back(i % 2 == 0 ? 0xff : 0);
            }
            if (b != 1 || i % 2 == 0) {
                expected.emplace_back(batches[b].K.back(), v);
            }
        }
    }
    std::sort(expected.begin(), expected.end(), [](const TSortRow& a, const TSortRow& b) {
        return std::tuple(-*a.first, a.second) < std::tuple(-*b.first, b.second);
    });

    const auto plan = Compile({{.Column = "k", .Direction = ESortDirection::Desc}, {.Column = "v"}}, std::nullopt);
    const auto outputs = Run(plan, batches);
    ASSERT_EQ(outputs.size(), 3u);
    EXPECT_EQ(outputs[0].size(), 1024u);
    EXPECT_EQ(outputs[1].size(), 1024u);
    EXPECT_EQ(Concat(outputs), expected);
}

// A batch much larger than the limit goes through the heap, a small one
// through the radix sort; both merge into the kept rows.
TEST_P(SortKernelTask, KeepsTheFirstRowsOfATopSort) {
    std::mt19937 random(11);
    std::vector<TSortBatch> batches(3);
    std::vector<TSortRow> all;
    int64_t v = 0;
    const std::array<size_t, 3> sizes = {100, 8, 30};
    for (size_t b = 0; b < batches.size(); ++b) {
        for (size_t i = 0; i < sizes[b]; ++i, ++v) {
            batches[b].K.push_back(std::uniform_int_distribution<int64_t>(0, 20)(random));
            batches[b].V.push_back(v);
            all.emplace_back(batches[b].K.back(), v);
        }
    }
    std::sort(all.begin(), all.end());
    const std::vector<TSortKey> keys = {{.Column = "k"}, {.Column = "v"}};

    const auto plan = Compile(keys, 5);
    EXPECT_EQ(Concat(Run(plan, batches)), std::vector<TSortRow>(all.begin(), all.begin() + 5));
    EXPECT_TRUE(Run(Compile(keys, 0), batches).empty());
}

TEST_P(SortKernelTask, OrdersNullKeysAsAsked) {
    // Rows 1 and 3 have a null k.
    std::vector<TSortBatch> batches = {{.K = {30, 0, 10, 0, 20}, .V = {1, 2, 3, 4, 5}, .KMask = {0b10101}}};
    const std::vector<TSortRow> ascending = {{10, 3}, {20, 5}, {30, 1}, {std::nullopt, 2}, {std::nullopt, 4}};
    const std::vector<TSortRow> descending = {{std::nullopt, 2}, {std::nullopt, 4}, {30, 1}, {20, 5}, {10, 3}};
    const std::vector<TSortKey> asc = {{.Column = "k"}, {.Column = "v"}};
    const std::vector<TSortKey> desc = {{.Column = "k", .Direction = ESortDirection::Desc}, {.Column = "v"}};

    EXPECT_EQ(Concat(Run(Compile(asc, std::nullopt, true), batches)), ascending);
    EXPECT_EQ(Concat(Run(Compile(desc, std::nullopt, true), batches)), descending);
    EXPECT_EQ(Concat(Run(Compile(desc, 3, true), batches)),
        std::vector<TSortRow>(descending.begin(), descending.begin() + 3));
}

// Strings of a shared prefix longer than 8 bytes, duplicates and empty strings, in batches
// that start their offsets at a base, with Data at that byte, as the Parquet source slices a buffer.
TEST_P(SortKernelTask, SortsStringKeys) {
    std::mt19937 random(42);
    struct TStringBatch {
        std::vector<std::string> K;
        std::vector<int64_t> V;
        std::vector<uint8_t> Mask;
        std::string Data;
        std::vector<int32_t> Offsets;
        std::array<TColumn, 2> Columns{};

        TRowSet RowSet(int* released, int32_t offsetBase) {
            Data.assign(offsetBase, '#');
            Offsets.assign(1, offsetBase);
            for (const auto& value : K) {
                Data += value;
                Offsets.push_back(static_cast<int32_t>(Data.size()));
            }
            Columns = {
                TColumn{.Data = Data.data() + offsetBase, .Mask = Mask.empty() ? nullptr : Mask.data(),
                        .Offsets = Offsets.data(), .OffsetWidth = 4},
                TColumn{.Data = reinterpret_cast<char*>(V.data())},
            };
            return TRowSet{
                .Columns = Columns.data(),
                .ColumnCount = 2,
                .RowCount = static_cast<int64_t>(K.size()),
                .Destroy = CountRelease,
                .Private = released,
                .RefCount = 1,
            };
        }
    };
    std::vector<TStringBatch> batches(2);
    // Every 7th row is NULL (an empty string in the data) when the key is nullable.
    using TStringRow = std::tuple<bool, std::string, int64_t>;
    std::vector<TStringRow> all;
    int64_t v = 0;
    for (auto& batch : batches) {
        batch.Mask.assign(32, 0xff);
        for (int i = 0; i < 250; ++i, ++v) {
            std::string value = (i % 3 == 0) ? "shared-prefix-longer-than-8-" : "";
            const int length = static_cast<int>(random() % 12);
            for (int j = 0; j < length; ++j) {
                value += static_cast<char>('a' + random() % 4);
            }
            const bool null = v % 7 == 0;
            if (null) {
                value.clear();
                batch.Mask[i / 8] &= ~(1 << (i % 8));
            }
            batch.K.push_back(value);
            batch.V.push_back(v);
            all.emplace_back(null, std::move(value), v);
        }
    }

    for (bool nullable : {true, false}) {
        for (bool desc : {false, true}) {
            // NULLs sort last ascending and first descending.
            auto expected = all;
            for (auto& row : expected) {
                std::get<0>(row) = nullable && std::get<0>(row);
            }
            std::sort(expected.begin(), expected.end(), [&](const auto& a, const auto& b) {
                const bool aNull = nullable && std::get<0>(a);
                const bool bNull = nullable && std::get<0>(b);
                if (aNull != bNull) {
                    return aNull == desc;
                }
                if (!aNull && std::get<1>(a) != std::get<1>(b)) {
                    return desc ? std::get<1>(b) < std::get<1>(a) : std::get<1>(a) < std::get<1>(b);
                }
                return std::get<2>(a) < std::get<2>(b);
            });
            const auto plan = CompileStringKey({
                {.Column = "k", .Direction = desc ? ESortDirection::Desc : ESortDirection::Asc}, {.Column = "v"}}, nullable);
            int released = 0;
            std::vector<TRowSet> inputs;
            for (auto& batch : batches) {
                if (!nullable) {
                    batch.Mask.clear();
                }
            }
            inputs.push_back(batches[0].RowSet(&released, 0));
            inputs.push_back(batches[1].RowSet(&released, 1000));
            auto outputs = NTest::RunKernelTask(Kernels_[plan.Kernel].Slot, plan.Words, std::move(inputs));
            EXPECT_EQ(released, 2);

            std::vector<TStringRow> rows;
            for (auto& output : outputs) {
                const auto& column = output.Columns[0];
                const auto* ids = reinterpret_cast<const int64_t*>(output.Columns[1].Data);
                for (int64_t row = 0; row < output.RowCount; ++row) {
                    const auto offset = [&](int64_t at) {
                        return column.OffsetWidth == 4 ? static_cast<int64_t>(static_cast<const int32_t*>(column.Offsets)[at])
                                                       : static_cast<const int64_t*>(column.Offsets)[at];
                    };
                    const bool null = !KValid(column, row);
                    rows.emplace_back(null,
                        std::string(column.Data + offset(row) - offset(0), column.Data + offset(row + 1) - offset(0)), ids[row]);
                }
                Release(&output);
            }
            EXPECT_EQ(rows, expected) << "nullable " << nullable << " desc " << desc;
        }
    }
}

TEST_P(SortKernelTask, FinishesAnEmptyInputWithoutOutput) {
    std::vector<TSortBatch> none;
    EXPECT_TRUE(Run(Compile({{.Column = "k"}}, std::nullopt), none).empty());
    EXPECT_TRUE(Run(Compile({{.Column = "k"}}, 10), none).empty());
}

// The call without input asks for the next output: there is none before the end
// of the input. The stage copies the rows it keeps and leaves each batch to the
// host; after the end each call without input takes the next batch of rows.
TEST_P(SortKernelTask, KeepsEachBatchUntilItsLastRowIsOutput) {
    const auto plan = Compile({{.Column = "v", .Direction = ESortDirection::Desc}}, std::nullopt);
    const auto& slot = *Kernels_[plan.Kernel].Slot;
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TKeptInputs kept;
    TKeptInputsScope keptScope(kept);
    TStringArena strings;
    const TKernelParams params{.Strings = &strings, .Words = plan.Words.data()};
    auto* state = slot.Call<TKernelCreateFn>(0, &params);
    const auto execute = [&](int64_t port, TRowSet* input) {
        TRowSet output = {};
        const int64_t status = slot.Call<TKernelExecuteFn>(1, state, port, input, &output);
        std::vector<TSortRow> rows;
        if (output.RowCount > 0 || output.Private) {
            AdoptKernelOwnedRowSet(output);
            rows = Rows(output);
            Release(&output);
        }
        return std::pair(status, rows);
    };

    EXPECT_EQ(execute(KernelNoInput, nullptr), std::pair(int64_t{KernelNeedInput}, std::vector<TSortRow>{}));
    // high holds v 1000..1499, all in the first output; low holds v 0..999.
    TSortBatch high;
    TSortBatch low;
    for (int64_t v = 0; v < 1500; ++v) {
        auto& batch = v >= 1000 ? high : low;
        batch.K.push_back(0);
        batch.V.push_back(v);
    }
    int highReleased = 0;
    int lowReleased = 0;
    for (auto [batch, released] : {std::pair(&high, &highReleased), std::pair(&low, &lowReleased)}) {
        auto input = batch->RowSet(released);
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

    std::vector<TSortBatch> batches = {
        {.K = {3, 1, 2}, .V = {30, 10, 20}}, {.K = {6, 4, 5}, .V = {60, 40, 50}}};
    TExecutionState state(1);
    TExecutionContext worker{.State = &state};
    TTaskExecutionGuard pin(worker, 0, &counters);
    const auto outputs = Run(plan, batches);
    EXPECT_EQ(Concat(outputs), (std::vector<TSortRow>{{1, 10}, {2, 20}, {3, 30}, {4, 40}, {5, 50}, {6, 60}}));
    EXPECT_EQ(counters.RetainedInputPeakBytes, 2 * 3 * 2 * 8u);
}

INSTANTIATE_TEST_SUITE_P(Backends, SortKernelTask, testing::Values(
    EKernelBackend::Llvm,
#ifdef QUMIR_ENABLE_TPDE
    EKernelBackend::Tpde,
#endif
    EKernelBackend::Vm));

} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    return RUN_ALL_TESTS();
}
