#include <gtest/gtest.h>

#include <qdb/exec/join_exec.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/lib.h>
#include <qdb/kernel/query_modules.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/runner/runner_llvm.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "test_batch.h"
#include "test_types.h"

namespace {

using NQdb::Each;
using NQdb::F32;
using NQdb::F64;
using NQdb::I32;
using NQdb::I64;
using NQdb::Str;
using NQdb::TBatch;

const char* TestSortRowIdWrapperSource = R"(
(block
  (fun test_sort_row_ids
       ((var rows <ptr i64>)
        (var size i64)
        (var store <ptr TRowSet>))
    (block
      (call heap_top_k rows size size store)))
  ;; The Select slot of the top-sort.
  (fun test_top_k
       ((var store <ptr TRowSet>)
        (var rows <ptr i64>)
        (var size i64)
        (var limit i64)) -> i64
    (block
      (return (call heap_top_k rows size limit store)))))
)";

struct TCompiledRowIdSort {
    using TSort = void (*)(int64_t*, int64_t, NQdb::TRowSet*);
    using TTopK = int64_t (*)(NQdb::TRowSet*, int64_t*, int64_t, int64_t);

    std::unique_ptr<NQumir::TLLVMRunner> Runner;
    TSort Sort = nullptr;
    TTopK TopK = nullptr;
};

TCompiledRowIdSort
CompileRowIdSort(const std::vector<NQdb::TSortRadixKeyInput>& keys) {
    std::vector<NQumir::NAst::TExprPtr> statements;
    auto heap = NQdb::NKernel::ParseFunctionLibrary(NQdb::TestTypes(),
        NQdb::NKernel::ReadKernel("sort", "heap.oz"));
    if (!heap) {
        ADD_FAILURE() << heap.error().ToString();
        return {};
    }
    for (auto& statement : *heap) {
        statements.push_back(std::move(statement));
    }
    statements.push_back(NQdb::BuildSortRowIdLessAst(NQdb::TestTypes(), keys));

    auto wrapper =
        NQdb::NKernel::ParseFunctionLibrary(NQdb::TestTypes(), TestSortRowIdWrapperSource);
    if (!wrapper) {
        ADD_FAILURE() << wrapper.error().ToString();
        return {};
    }
    for (auto& statement : *wrapper) {
        statements.push_back(std::move(statement));
    }

    auto options = NQdb::KernelRunnerOptions();
    options.NativeCode = true;
    auto runner = std::make_unique<NQumir::TLLVMRunner>(options, nullptr, &NQdb::TestTypes());
    auto program = NQumir::MakeIntrusive<NQumir::NAst::TBlockExpr>(
        NQumir::TLocation{}, std::move(statements));
    NQdb::NKernel::TQueryModules modules(NQdb::TestTypes(), NQdb::TestModuleBase());
    auto entries = NQdb::CompileKernelAst(*runner, modules, {.Ast = std::move(program)},
                                          {"test_sort_row_ids", "test_top_k"});
    if (!entries) {
        ADD_FAILURE() << entries.error().what();
        return {.Runner = std::move(runner)};
    }
    auto sort = entries->find("test_sort_row_ids");
    auto topK = entries->find("test_top_k");
    if (sort == entries->end() || !sort->second || topK == entries->end() || !topK->second) {
        ADD_FAILURE() << "an entry of the row id sort is missing";
        return {.Runner = std::move(runner)};
    }
    return {
        .Runner = std::move(runner),
        .Sort = reinterpret_cast<TCompiledRowIdSort::TSort>(sort->second),
        .TopK = reinterpret_cast<TCompiledRowIdSort::TTopK>(topK->second),
    };
}

// The ids of every row of these batches.
std::vector<int64_t> MakeRowIds(const std::vector<NQdb::TRowSet>& store) {
    std::vector<int64_t> rows;
    for (int32_t batch = 0; batch < std::ssize(store); ++batch) {
        for (int32_t row = 0; row < store[batch].RowCount; ++row) {
            rows.push_back(NQdb::MakeRowId(batch, row));
        }
    }
    return rows;
}

// The ids of these (batch, row).
std::vector<int64_t> RowIds(const std::vector<std::pair<int32_t, int32_t>>& positions) {
    std::vector<int64_t> rows;
    for (const auto& [batch, row] : positions) {
        rows.push_back(NQdb::MakeRowId(batch, row));
    }
    return rows;
}

TEST(SortRowId, SortsSeveralBatchesByMixedNumericKeys) {
    using namespace NQumir::NAst;

    auto i64 = NQdb::TestTypes().MakeInteger();
    auto i32 = NQdb::TestTypes().MakeInteger(TIntegerType::I32);
    auto compiled = CompileRowIdSort({
        {.ColumnIndex = 0, .Type = i64, .Desc = true},
        {.ColumnIndex = 1, .Type = i32},
    });
    ASSERT_NE(compiled.Sort, nullptr);

    TBatch first(I64({2, 1, 2}), I32({1, 9, 1}));
    TBatch second(I64({2, 1, 2}), I32({0, 9, 1}));
    std::vector<NQdb::TRowSet> store = {first, second};

    auto rows = MakeRowIds(store);
    compiled.Sort(rows.data(), std::ssize(rows), store.data());

    EXPECT_EQ(rows, RowIds({{1, 0}, {0, 0}, {0, 2}, {1, 2}, {0, 1}, {1, 1}}));
}

// Special values in two batches; ties (+-0) are decided by the second key.
template<typename TFloat>
std::vector<int64_t> SortFloatKeyRows(bool desc, int64_t topLimit) {
    using namespace NQumir::NAst;
    const TFloat inf = std::numeric_limits<TFloat>::infinity();
    const TFloat nan = std::numeric_limits<TFloat>::quiet_NaN();
    auto batch = [](const std::vector<TFloat>& keys, const std::vector<int32_t>& seconds) {
        if constexpr (std::is_same_v<TFloat, float>) {
            return TBatch(F32(keys), I32(seconds));
        } else {
            return TBatch(F64(keys), I32(seconds));
        }
    };
    TBatch first = batch({nan, TFloat(-0.0), TFloat(0.1), -inf}, {0, 3, 0, 0});
    TBatch second = batch({TFloat(0.0), inf, TFloat(-1.5), nan}, {1, 0, 0, 1});
    std::vector<NQdb::TRowSet> store = {first, second};
    auto compiled = CompileRowIdSort({
        {.ColumnIndex = 0, .Type = first.Types()[0], .Desc = desc},
        {.ColumnIndex = 1, .Type = first.Types()[1]},
    });
    auto rows = MakeRowIds(store);
    if (topLimit == 0) {
        EXPECT_NE(compiled.Sort, nullptr);
        if (!compiled.Sort) {
            return {};
        }
        compiled.Sort(rows.data(), std::ssize(rows), store.data());
        return rows;
    }
    EXPECT_NE(compiled.TopK, nullptr);
    if (!compiled.TopK) {
        return {};
    }
    const int64_t kept = compiled.TopK(store.data(), rows.data(), std::ssize(rows), topLimit);
    rows.resize(static_cast<size_t>(kept));
    return rows;
}

// The rows of SortFloatKeyRows ascending: NaN above +inf and equal to NaN,
// -0 equal to 0, the second key ordering the peers.
std::vector<int64_t> FloatKeyRowsAscending() {
    return RowIds({{0, 3}, {1, 2}, {1, 0}, {0, 1}, {0, 2}, {1, 1}, {0, 0}, {1, 3}});
}

std::vector<int64_t> FloatKeyRowsDescending() {
    return RowIds({{0, 0}, {1, 3}, {1, 1}, {0, 2}, {1, 0}, {0, 1}, {1, 2}, {0, 3}});
}

TEST(SortRowId, F32KeyOrdersLikeF64) {
    for (bool desc : {false, true}) {
        auto f32Rows = SortFloatKeyRows<float>(desc, 0);
        EXPECT_EQ(f32Rows, desc ? FloatKeyRowsDescending() : FloatKeyRowsAscending());
        EXPECT_EQ(f32Rows, SortFloatKeyRows<double>(desc, 0));
    }
}

TEST(HeapTopK, F32KeyOrdersLikeF64) {
    for (bool desc : {false, true}) {
        auto f32Rows = SortFloatKeyRows<float>(desc, 5);
        auto expected = desc ? FloatKeyRowsDescending() : FloatKeyRowsAscending();
        expected.resize(5);
        EXPECT_EQ(f32Rows, expected);
        EXPECT_EQ(f32Rows, SortFloatKeyRows<double>(desc, 5));
    }
}

// Rows 1 and 4 are NULL.
TBatch NullableStrings() {
    return TBatch(Str<int32_t>({"12345678beta", "unused", "12345678alpha", "12345678beta", "unused", "12345678alpha"})
        .Null({1, 4}));
}

TEST(SortRowId, SortsNullableStringsWithSqlNullOrder) {
    TBatch strings = NullableStrings();
    std::vector<NQdb::TRowSet> store = {strings};

    auto nullsFirst = CompileRowIdSort({{
        .ColumnIndex = 0,
        .Type = strings.Types()[0],
        .NullsFirst = true,
    }});
    ASSERT_NE(nullsFirst.Sort, nullptr);
    auto rows = MakeRowIds(store);
    nullsFirst.Sort(rows.data(), std::ssize(rows), store.data());
    EXPECT_EQ(rows, RowIds({{0, 1}, {0, 4}, {0, 2}, {0, 5}, {0, 0}, {0, 3}}));

    auto descNullsLast = CompileRowIdSort({{
        .ColumnIndex = 0,
        .Type = strings.Types()[0],
        .Desc = true,
        .NullsFirst = false,
    }});
    ASSERT_NE(descNullsLast.Sort, nullptr);
    rows = MakeRowIds(store);
    descNullsLast.Sort(rows.data(), std::ssize(rows), store.data());
    EXPECT_EQ(rows, RowIds({{0, 0}, {0, 3}, {0, 2}, {0, 5}, {0, 1}, {0, 4}}));
}

TEST(HeapTopK, SelectsSortedPrefixFromRandomRows) {
    using namespace NQumir::NAst;

    auto i64 = NQdb::TestTypes().MakeInteger();
    auto i32 = NQdb::TestTypes().MakeInteger(TIntegerType::I32);
    auto compiled = CompileRowIdSort({
        {.ColumnIndex = 0, .Type = i64, .Desc = true},
        {.ColumnIndex = 1, .Type = i32},
    });
    const auto select = compiled.TopK;
    ASSERT_NE(select, nullptr);

    constexpr int32_t batchRows = 2048;
    constexpr int32_t rowCount = batchRows * 2;
    std::mt19937 random(42);
    std::uniform_int_distribution<int64_t> primaryDistribution(-20, 20);
    std::uniform_int_distribution<int32_t> secondaryDistribution(-10, 10);
    std::vector<int64_t> primary(rowCount);
    std::vector<int32_t> secondary(rowCount);
    for (int32_t row = 0; row < rowCount; ++row) {
        primary[row] = primaryDistribution(random);
        secondary[row] = secondaryDistribution(random);
    }

    TBatch first(
        I64({primary.begin(), primary.begin() + batchRows}), I32({secondary.begin(), secondary.begin() + batchRows}));
    TBatch second(
        I64({primary.begin() + batchRows, primary.end()}), I32({secondary.begin() + batchRows, secondary.end()}));
    std::vector<NQdb::TRowSet> store = {first, second};

    auto input = MakeRowIds(store);
    std::shuffle(input.begin(), input.end(), random);
    auto expected = input;
    std::sort(expected.begin(), expected.end(), [&](int64_t left, int64_t right) {
        const int32_t leftRow =
            NQdb::BatchIndex(left) * batchRows + NQdb::RowIndex(left);
        const int32_t rightRow =
            NQdb::BatchIndex(right) * batchRows + NQdb::RowIndex(right);
        if (primary[leftRow] != primary[rightRow]) {
            return primary[leftRow] > primary[rightRow];
        }
        if (secondary[leftRow] != secondary[rightRow]) {
            return secondary[leftRow] < secondary[rightRow];
        }
        return left < right;
    });

    const std::array<int64_t, 6> limits = {
        0, 1, 7, 37, rowCount, rowCount + 100,
    };
    for (int64_t limit : limits) {
        auto rows = input;
        const int64_t kept = select(
            store.data(), rows.data(), static_cast<int64_t>(rows.size()), limit);
        const int64_t expectedCount = std::min<int64_t>(rowCount, limit);
        EXPECT_EQ(kept, expectedCount);
        EXPECT_TRUE(std::equal(
            rows.begin(), rows.begin() + kept, expected.begin()));
    }

    EXPECT_EQ(select(nullptr, nullptr, 0, 10), 0);
}

TEST(HeapTopK, AppliesNullableStringOrder) {
    TBatch strings = NullableStrings();
    std::vector<NQdb::TRowSet> store = {strings};
    auto compiled = CompileRowIdSort({{
        .ColumnIndex = 0,
        .Type = strings.Types()[0],
        .NullsFirst = true,
    }});
    ASSERT_NE(compiled.TopK, nullptr);

    auto rows = MakeRowIds(store);
    std::reverse(rows.begin(), rows.end());
    ASSERT_EQ(compiled.TopK(store.data(), rows.data(), std::ssize(rows), 4), 4);
    rows.resize(4);
    EXPECT_EQ(rows, RowIds({{0, 1}, {0, 4}, {0, 2}, {0, 5}}));
}

// The kept prefixes of every size and limit, so the parent and last-parent
// indexes meet odd and even sizes, a limit of 0, 1, half, all and more than all.
TEST(HeapTopK, KeepsSortedPrefixAtSmallSizes) {
    auto i64 = NQdb::TestTypes().MakeInteger();
    auto compiled = CompileRowIdSort({{.ColumnIndex = 0, .Type = i64}});
    ASSERT_NE(compiled.TopK, nullptr);

    for (int64_t size = 0; size <= 17; ++size) {
        const auto keys = Each(size, [](int64_t i) { return i * 7 % 5; });
        TBatch batch{I64(keys)};
        std::vector<NQdb::TRowSet> store = {batch};
        auto expected = MakeRowIds(store);
        std::sort(expected.begin(), expected.end(), [&](int64_t left, int64_t right) {
            const auto l = keys[NQdb::RowIndex(left)];
            const auto r = keys[NQdb::RowIndex(right)];
            return l != r ? l < r : left < right;
        });
        for (int64_t limit : {int64_t{0}, int64_t{1}, size / 2, size, size + 1}) {
            auto rows = MakeRowIds(store);
            std::reverse(rows.begin(), rows.end());
            const int64_t kept = compiled.TopK(store.data(), rows.data(), size, limit);
            const int64_t expectedKept = std::min(size, limit);
            ASSERT_EQ(kept, expectedKept) << "size " << size << " limit " << limit;
            EXPECT_TRUE(std::equal(rows.begin(), rows.begin() + kept, expected.begin()))
                << "size " << size << " limit " << limit;
        }
    }
}

// Random strings with shared prefixes longer than 8 bytes, duplicates and an
// offset base; equal strings keep the order of their rows.
TEST(HeapTopK, SortsRandomStringsWithSharedPrefixes) {
    using namespace NQumir::NAst;

    std::mt19937 random(42);
    std::vector<std::string> values;
    for (int i = 0; i < 500; ++i) {
        std::string value = (i % 3 == 0) ? "shared-prefix-longer-than-8-" : "";
        const int length = static_cast<int>(random() % 12);
        for (int j = 0; j < length; ++j) {
            value += static_cast<char>('a' + random() % 4);
        }
        values.push_back(std::move(value));
    }
    const int64_t size = static_cast<int64_t>(values.size());
    auto stringType = NQdb::TestTypes().Make<TStringType>();

    for (bool desc : {false, true}) {
        auto compiled = CompileRowIdSort({{.ColumnIndex = 0, .Type = stringType, .Desc = desc}});
        ASSERT_NE(compiled.TopK, nullptr);
        for (int32_t offsetBase : {0, 1000}) {
            TBatch batch{Str<int32_t>(values, offsetBase)};
            std::vector<NQdb::TRowSet> store = {batch};
            auto expected = MakeRowIds(store);
            std::stable_sort(expected.begin(), expected.end(), [&](int64_t left, int64_t right) {
                const auto& l = values[NQdb::RowIndex(left)];
                const auto& r = values[NQdb::RowIndex(right)];
                return desc ? r < l : l < r;
            });
            auto rows = MakeRowIds(store);
            std::shuffle(rows.begin(), rows.end(), random);
            ASSERT_EQ(compiled.TopK(store.data(), rows.data(), size, size), size);
            EXPECT_EQ(rows, expected) << "desc " << desc << " offset base " << offsetBase;
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    NQumir::NCodeGen::TLLVMInitializer initializer;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
