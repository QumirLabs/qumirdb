#include <gtest/gtest.h>
#include "expected_result.h"
#include "kernel_heap_fixture.h"
#include "stage_kernel_test_util.h"
#include "test_types.h"
#include "test_util.h"
#include "test_worker_pool.h"

#include <qdb/kernel/compiler.h>
#include <qdb/kernel/spec.h>
#include <qdb/modules/qumirdb.h>
#include <qdb/plan/types/date.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/plan/types/nullable.h>
#include <qdb/scheduler/channel.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/impl/threaded_scheduler.h>
#include <qdb/scheduler/tasks/hop.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <qumir/codegen/llvm/llvm_initializer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace NQdb;
using namespace NQdb::NScheduler;
using NQumir::NAst::TIntegerType;

namespace {

// The kernels run on a task heap, as under a scheduler: a compacted batch is
// allocated there and must leave it before its windows are released.
using HopExec = NTest::TKernelHeapTest;

struct TTimeType {
    TIntegerType::EKind Kind = TIntegerType::I64;
    int32_t Width = 8;
    bool Unsigned = false;
    bool Date = false;
    bool Nullable = false;

    auto operator<=>(const TTimeType&) const = default;
};

constexpr TTimeType TimeI64{};
constexpr TTimeType NullableTimeI64{.Nullable = true};

// The input rows: ts (the time), v (nullable i64), name (nullable string), id (i32).
// A row is told by its id: v is 10 * id, NULL for every third id; name is NameOf(id),
// NULL for every fifth.
const NQumir::NAst::TStructType& RowType(const TTimeType& time) {
    auto& types = TestTypes();
    NQumir::NAst::TTypePtr ts = time.Date
        ? MakeDateType(types)
        : NQumir::NAst::TTypePtr(types.MakeInteger(time.Kind));
    if (time.Nullable) {
        ts = MakeNullableType(types, ts);
    }
    return *types.MakeStruct({
        {"ts", ts},
        {"v", MakeNullableType(types, types.MakeInteger())},
        {"name", MakeNullableType(types, types.Make<NQumir::NAst::TStringType>())},
        {"id", types.MakeInteger(TIntegerType::I32)},
    });
}

const std::vector<std::string> RowColumns = {"ts", "v", "name", "id"};
constexpr int64_t WindowStartColumn = 4;

// One compiled program per time type: the windows of a case only change the words of the code.
TKernelCompiler::THopDispatch HopKernels(const TTimeType& time) {
    static std::map<TTimeType, TKernelCompiler::THopDispatch> compiled;
    auto it = compiled.find(time);
    if (it == compiled.end()) {
        TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
        it = compiled.emplace(time, compiler.CompileHop(RowType(time), 0)).first;
    }
    return it->second;
}

std::shared_ptr<const THopCode> HopCode(
    const TTimeType& time, uint64_t slide, uint64_t size, uint64_t offset = 0)
{
    auto plan = PlanHop(RowType(time), "ts", RowColumns, true, slide, size, offset);
    if (!plan) {
        throw std::runtime_error(plan.error().ToString());
    }
    return MakeHopCode(HopKernels(time), std::move(*plan));
}

struct TRow {
    int64_t Id = 0;
    std::optional<int64_t> Time;
    bool Selected = true;
};

std::string NameOf(int64_t id) {
    return "r" + std::to_string(id) + std::string(id % 4, 'x');
}

struct TBatchOptions {
    TTimeType Time;
    int OffsetWidth = 4;
    bool ForceSelection = false;
};

struct TBatchData {
    std::vector<char> Time;
    std::vector<uint8_t> TimeMask;
    std::vector<int64_t> Value;
    std::vector<uint8_t> ValueMask;
    std::vector<int32_t> Offsets32;
    std::vector<int64_t> Offsets64;
    std::string Names;
    std::vector<uint8_t> NameMask;
    std::vector<int32_t> Id;
    std::vector<uint8_t> Selection;
    std::vector<TColumn> Columns;
    int* Destroyed = nullptr;
};

void DestroyBatch(TRowSet* rowSet) {
    auto* data = static_cast<TBatchData*>(rowSet->Private);
    if (data->Destroyed) {
        ++*data->Destroyed;
    }
    delete data;
}

// The bitmaps of v start at this bit, so a window adds its first row to an offset.
constexpr int32_t ValueMaskBitOffset = 3;

void SetBit(std::vector<uint8_t>& mask, size_t bit) {
    mask[bit / 8] |= uint8_t(1) << (bit % 8);
}

// A batch of `rows`. Where the contract leaves a slot undefined (the time of a NULL,
// the values of an unselected row) it holds garbage, and an unselected string is empty.
TRowSet MakeBatch(const std::vector<TRow>& rows, const TBatchOptions& options, int* destroyed = nullptr) {
    auto* data = new TBatchData;
    data->Destroyed = destroyed;
    const size_t n = rows.size();
    const int32_t width = options.Time.Width;
    const bool anyNullTime = std::ranges::any_of(rows, [](const TRow& row) { return !row.Time; });
    const bool anyUnselected = std::ranges::any_of(rows, [](const TRow& row) { return !row.Selected; });

    data->Time.resize(n * width);
    data->TimeMask.assign(n / 8 + 1, 0);
    data->ValueMask.assign((n + ValueMaskBitOffset) / 8 + 1, 0);
    data->NameMask.assign(n / 8 + 1, 0);
    data->Offsets32.push_back(0);
    data->Offsets64.push_back(0);
    for (size_t i = 0; i < n; ++i) {
        const auto& row = rows[i];
        const bool garbage = !row.Selected || !row.Time;
        // Garbage that is out of order and, as a signed time, below zero.
        const int64_t time = garbage
            ? static_cast<int64_t>(0xa5a5a5a5a5a5a5a5ull - i * 977)
            : *row.Time;
        std::memcpy(data->Time.data() + i * width, &time, width);
        if (row.Time) {
            SetBit(data->TimeMask, i);
        }
        data->Value.push_back(row.Selected ? row.Id * 10 : -1);
        if (row.Selected && row.Id % 3 != 0) {
            SetBit(data->ValueMask, i + ValueMaskBitOffset);
        }
        if (row.Selected && row.Id % 5 != 0) {
            data->Names += NameOf(row.Id);
            SetBit(data->NameMask, i);
        }
        data->Offsets32.push_back(static_cast<int32_t>(data->Names.size()));
        data->Offsets64.push_back(static_cast<int64_t>(data->Names.size()));
        data->Id.push_back(row.Selected ? static_cast<int32_t>(row.Id) : -1);
        data->Selection.push_back(row.Selected ? 1 : 0);
    }

    data->Columns = {
        TColumn{
            .Data = data->Time.data(),
            .Mask = anyNullTime ? data->TimeMask.data() : nullptr,
        },
        TColumn{
            .Data = reinterpret_cast<char*>(data->Value.data()),
            .Mask = data->ValueMask.data(),
            .MaskBitOffset = ValueMaskBitOffset,
        },
        TColumn{
            .Data = data->Names.data(),
            .Mask = data->NameMask.data(),
            .Offsets = options.OffsetWidth == 4
                ? static_cast<void*>(data->Offsets32.data())
                : static_cast<void*>(data->Offsets64.data()),
            .OffsetWidth = static_cast<uint8_t>(options.OffsetWidth),
        },
        TColumn{.Data = reinterpret_cast<char*>(data->Id.data())},
    };
    return TRowSet{
        .ColumnCount = 4,
        .RowCount = static_cast<int64_t>(n),
        .Columns = data->Columns.data(),
        .Selection = anyUnselected || options.ForceSelection ? data->Selection.data() : nullptr,
        .Hash = nullptr,
        .Destroy = DestroyBatch,
        .Private = data,
        .RefCount = 1,
    };
}

struct TWindowRows {
    uint64_t Start = 0;
    std::vector<int64_t> Ids;

    bool operator==(const TWindowRows&) const = default;
};

std::ostream& operator<<(std::ostream& out, const TWindowRows& window) {
    out << "{start " << window.Start << ":";
    for (const auto id : window.Ids) {
        out << " " << id;
    }
    return out << "}";
}

uint64_t LoadTime(const char* data, const TTimeType& time, int64_t row) {
    uint64_t bits = 0;
    std::memcpy(&bits, data + row * time.Width, time.Width);
    return bits;
}

uint64_t TimeBits(int64_t value, const TTimeType& time) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, time.Width);
    return bits;
}

// Checks every column of every row against `rows`, the input by id.
TWindowRows ReadWindow(const TRowSet& window, const TTimeType& time, const std::map<int64_t, TRow>& rows) {
    TWindowRows result;
    EXPECT_EQ(window.ColumnCount, 5);
    EXPECT_GT(window.RowCount, 0);
    EXPECT_EQ(window.Selection, nullptr);
    EXPECT_EQ(window.Hash, nullptr);
    EXPECT_EQ(window.RefCount, 1);
    if (window.ColumnCount != 5 || window.RowCount <= 0) {
        return result;
    }
    const auto& ts = window.Columns[0];
    const auto& value = window.Columns[1];
    const auto& name = window.Columns[2];
    const auto& id = window.Columns[3];
    const auto& start = window.Columns[WindowStartColumn];
    EXPECT_EQ(start.Mask, nullptr);
    EXPECT_EQ(start.Offsets, nullptr);
    EXPECT_EQ(start.Dictionary, nullptr);
    result.Start = LoadTime(start.Data, time, 0);

    // What host code relies on in a batch from another task.
    const auto offsetAt = [&](int64_t row) -> int64_t {
        return name.OffsetWidth == 4
            ? static_cast<const int32_t*>(name.Offsets)[row]
            : static_cast<const int64_t*>(name.Offsets)[row];
    };
    EXPECT_TRUE(name.OffsetWidth == 4 || name.OffsetWidth == 8);
    EXPECT_EQ(offsetAt(0), 0);

    for (int64_t row = 0; row < window.RowCount; ++row) {
        EXPECT_EQ(LoadTime(start.Data, time, row), result.Start);
        const int64_t rowId = reinterpret_cast<const int32_t*>(id.Data)[row];
        result.Ids.push_back(rowId);
        const auto input = rows.find(rowId);
        if (input == rows.end() || !input->second.Time) {
            ADD_FAILURE() << "a window holds row " << rowId << ", which has no time or is no input row";
            continue;
        }
        EXPECT_TRUE(IsValid(ts, row));
        EXPECT_EQ(LoadTime(ts.Data, time, row), TimeBits(*input->second.Time, time)) << "row " << rowId;
        EXPECT_EQ(IsValid(value, row), rowId % 3 != 0) << "row " << rowId;
        if (rowId % 3 != 0) {
            EXPECT_EQ(reinterpret_cast<const int64_t*>(value.Data)[row], rowId * 10);
        }
        EXPECT_EQ(IsValid(name, row), rowId % 5 != 0) << "row " << rowId;
        const std::string text(name.Data + offsetAt(row), static_cast<size_t>(offsetAt(row + 1) - offsetAt(row)));
        EXPECT_EQ(text, rowId % 5 != 0 ? NameOf(rowId) : "") << "row " << rowId;
    }
    return result;
}

// The windows of one batch by brute force: every window of the grid up to the last
// time, and of each the rows that it holds by a scan, in time order and then in the
// order of the batch.
std::vector<TWindowRows> Oracle(
    const std::vector<TRow>& rows, const TTimeType& time, uint64_t slide, uint64_t size, uint64_t offset)
{
    std::vector<std::pair<uint64_t, int64_t>> timed;
    uint64_t last = 0;
    for (const auto& row : rows) {
        if (!row.Selected || !row.Time || (!time.Unsigned && *row.Time < 0)) {
            continue;
        }
        timed.emplace_back(static_cast<uint64_t>(*row.Time), row.Id);
        last = std::max(last, timed.back().first);
    }
    std::ranges::stable_sort(timed, {}, &std::pair<uint64_t, int64_t>::first);
    std::vector<TWindowRows> windows;
    if (timed.empty()) {
        return windows;
    }
    for (uint64_t start = offset; start <= last; start += slide) {
        TWindowRows window{.Start = start};
        for (const auto& [at, id] : timed) {
            if (at >= start && at - start < size) {
                window.Ids.push_back(id);
            }
        }
        if (!window.Ids.empty()) {
            windows.push_back(std::move(window));
        }
    }
    return windows;
}

struct THopHarness {
    THopHarness(std::shared_ptr<const THopCode> code, size_t inputCapacity = 1, size_t outputCapacity = 1)
        : Input(inputCapacity)
        , Output(outputCapacity)
        , Task(std::make_unique<THopTask>(
              std::move(code), TInputPort{.Connection = &Input}, TOutputPort{.Connection = &Output}))
    {
        Input.SetStatsEnabled(true);
        Output.SetStatsEnabled(true);
    }

    std::optional<TRowSet> Fetch() {
        TRowSet window = {};
        return Output.Fetch(0, window) == EFetchResult::OK
            ? std::optional<TRowSet>(window)
            : std::nullopt;
    }

    TOneToOneConnection Input;
    TOneToOneConnection Output;
    std::unique_ptr<THopTask> Task;
};

std::map<int64_t, TRow> RowsById(const std::vector<std::vector<TRow>>& batches) {
    std::map<int64_t, TRow> rows;
    for (const auto& batch : batches) {
        for (const auto& row : batch) {
            EXPECT_TRUE(rows.emplace(row.Id, row).second) << "duplicate id " << row.Id;
        }
    }
    return rows;
}

// `destroyed` counts the batches released.
std::vector<TWindowRows> RunHop(
    const std::shared_ptr<const THopCode>& code,
    const std::vector<std::vector<TRow>>& batches,
    const TBatchOptions& options,
    int* destroyed = nullptr)
{
    const auto rows = RowsById(batches);
    THopHarness harness(code);
    std::vector<TWindowRows> windows;
    size_t next = 0;
    for (int step = 0; step < 1000000; ++step) {
        const auto result = harness.Task->Execute();
        while (auto window = harness.Fetch()) {
            windows.push_back(ReadWindow(*window, options.Time, rows));
            Release(&*window);
        }
        if (result == ETaskResult::FINISHED) {
            return windows;
        }
        if (result == ETaskResult::NEED_DATA) {
            if (next < batches.size()) {
                EXPECT_TRUE(harness.Input.Push(0, MakeBatch(batches[next++], options, destroyed)));
            } else {
                harness.Input.Finish(0);
            }
        }
    }
    ADD_FAILURE() << "the task did not finish";
    return windows;
}

std::vector<TWindowRows> OracleOf(
    const std::vector<std::vector<TRow>>& batches, const TTimeType& time,
    uint64_t slide, uint64_t size, uint64_t offset)
{
    // A window that spans batches comes out as one piece per batch.
    std::vector<TWindowRows> windows;
    for (const auto& batch : batches) {
        auto piece = Oracle(batch, time, slide, size, offset);
        windows.insert(windows.end(), piece.begin(), piece.end());
    }
    return windows;
}

std::vector<TRow> RowsAt(const std::vector<int64_t>& times, int64_t firstId = 1) {
    std::vector<TRow> rows;
    for (const auto time : times) {
        rows.push_back({.Id = firstId++, .Time = time});
    }
    return rows;
}

std::vector<TWindowRows> CheckHop(
    const std::vector<std::vector<TRow>>& batches, const TBatchOptions& options,
    uint64_t slide, uint64_t size, uint64_t offset = 0)
{
    int destroyed = 0;
    auto windows = RunHop(HopCode(options.Time, slide, size, offset), batches, options, &destroyed);
    EXPECT_EQ(windows, OracleOf(batches, options.Time, slide, size, offset))
        << "slide " << slide << " size " << size << " offset " << offset;
    EXPECT_EQ(destroyed, static_cast<int>(batches.size()));
    return windows;
}

const std::vector<int64_t> SparseTimes = {25, 26, 30, 31, 45, 59, 60, 200, 201, 500};

} // namespace

TEST_F(HopExec, Tumbling) {
    auto windows = CheckHop({RowsAt(SparseTimes)}, {}, 10, 10);
    // 20: 25 26; 30: 30 31; 40: 45; 50: 59; 60: 60; 200: 200 201; 500: 500.
    ASSERT_EQ(windows.size(), 7u);
    EXPECT_EQ(windows[0], (TWindowRows{.Start = 20, .Ids = {1, 2}}));
    EXPECT_EQ(windows[6], (TWindowRows{.Start = 500, .Ids = {10}}));
}

TEST_F(HopExec, HoppingRepeatsARowOncePerWindow) {
    auto windows = CheckHop({RowsAt(SparseTimes)}, {}, 10, 30);
    // Row 1 (time 25) is in the windows that start at 0, 10 and 20.
    ASSERT_GE(windows.size(), 3u);
    EXPECT_EQ(windows[0], (TWindowRows{.Start = 0, .Ids = {1, 2}}));
    EXPECT_EQ(windows[1], (TWindowRows{.Start = 10, .Ids = {1, 2, 3, 4}}));
    EXPECT_EQ(windows[2], (TWindowRows{.Start = 20, .Ids = {1, 2, 3, 4, 5}}));
    size_t copies = 0;
    for (const auto& window : windows) {
        copies += std::ranges::count(window.Ids, 1);
    }
    EXPECT_EQ(copies, 3u);
}

TEST_F(HopExec, SizeNotAMultipleOfSlide) {
    CheckHop({RowsAt(SparseTimes)}, {}, 7, 10, 3);
    CheckHop({RowsAt(SparseTimes)}, {}, 3, 10);
}

TEST_F(HopExec, ShiftedGrid) {
    auto windows = CheckHop({RowsAt(SparseTimes)}, {}, 10, 30, 5);
    ASSERT_FALSE(windows.empty());
    for (const auto& window : windows) {
        EXPECT_EQ(window.Start % 10, 5u);
    }
}

TEST_F(HopExec, GapsSkipEmptyWindows) {
    // A million empty windows between the rows: the task must not walk them.
    auto windows = CheckHop({RowsAt({5, 6, 10000007, 10000008})}, {}, 10, 20);
    ASSERT_EQ(windows.size(), 3u);
    EXPECT_EQ(windows[0], (TWindowRows{.Start = 0, .Ids = {1, 2}}));
    EXPECT_EQ(windows[1], (TWindowRows{.Start = 9999990, .Ids = {3, 4}}));
    EXPECT_EQ(windows[2], (TWindowRows{.Start = 10000000, .Ids = {3, 4}}));
}

TEST_F(HopExec, SlideLargerThanSizeLeavesRowsOutside) {
    // Windows [0, 3), [10, 13), ...: the rows at 5 and 25 are in none.
    auto windows = CheckHop({RowsAt({1, 5, 11, 25, 30})}, {}, 10, 3);
    ASSERT_EQ(windows.size(), 3u);
    EXPECT_EQ(windows[2], (TWindowRows{.Start = 30, .Ids = {5}}));

    // Every row is past the window [0, 3) and before the window [10, 13).
    EXPECT_TRUE(CheckHop({RowsAt({5, 7})}, {}, 10, 3).empty());
}

TEST_F(HopExec, SingleRow) {
    auto windows = CheckHop({RowsAt({100})}, {}, 10, 30);
    ASSERT_EQ(windows.size(), 3u);
    EXPECT_EQ(windows[0].Start, 80u);
    EXPECT_EQ(windows[2].Start, 100u);
}

TEST_F(HopExec, WindowsStartBeforeTheFirstRow) {
    // The grid has no window before 0, so the row at 5 is in one window, not three.
    auto windows = CheckHop({RowsAt({5, 25})}, {}, 10, 30);
    ASSERT_EQ(windows.size(), 3u);
    EXPECT_EQ(windows[0], (TWindowRows{.Start = 0, .Ids = {1, 2}}));
    EXPECT_EQ(windows[1], (TWindowRows{.Start = 10, .Ids = {2}}));
    EXPECT_EQ(windows[2], (TWindowRows{.Start = 20, .Ids = {2}}));
}

TEST_F(HopExec, EqualTimesAndDenseRows) {
    CheckHop({RowsAt({0, 0, 0, 1, 2, 3, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 12, 12})}, {}, 1, 5);
    CheckHop({RowsAt({7, 7, 7, 7})}, {}, 2, 6, 1);
}

TEST_F(HopExec, AbsoluteGridAcrossBatches) {
    // The second batch starts inside the windows of the first: its pieces carry the
    // same starts, not a grid of its own.
    const std::vector<std::vector<TRow>> batches = {RowsAt({25, 26, 31}, 1), RowsAt({33, 47, 58}, 10)};
    auto windows = CheckHop(batches, {}, 10, 30);
    std::map<uint64_t, std::vector<int64_t>> merged;
    for (const auto& window : windows) {
        auto& ids = merged[window.Start];
        ids.insert(ids.end(), window.Ids.begin(), window.Ids.end());
    }
    EXPECT_EQ(merged[10], (std::vector<int64_t>{1, 2, 3, 10}));
    EXPECT_EQ(merged[30], (std::vector<int64_t>{3, 10, 11, 12}));
}

TEST_F(HopExec, RowsBeforeTheOffsetAndEmptyBatches) {
    // No window: before the offset, below zero, or no rows at all.
    EXPECT_TRUE(CheckHop({RowsAt({1, 2, 3})}, {}, 10, 30, 100).empty());
    EXPECT_TRUE(CheckHop({RowsAt({-50, -3})}, {}, 10, 30).empty());
    EXPECT_TRUE(CheckHop(std::vector<std::vector<TRow>>(2), {}, 10, 30).empty());
    // Some rows before the offset, and a batch without windows between two with them.
    CheckHop({RowsAt({-7, 1, 2, 9, 14}, 1), RowsAt({2, 3}, 10), {}, RowsAt({15, 16, 40}, 20)}, {}, 10, 30, 8);
}

TEST_F(HopExec, RandomAgainstOracle) {
    std::mt19937_64 rng(20261224);
    for (int round = 0; round < 300; ++round) {
        const uint64_t slide = rng() % 40 + 1;
        const uint64_t size = rng() % 90 + 1;
        const uint64_t offset = rng() % (slide + 3);
        std::vector<std::vector<TRow>> batches(rng() % 4 + 1);
        int64_t id = 1;
        int64_t time = static_cast<int64_t>(rng() % 60) - 20;
        for (auto& batch : batches) {
            const size_t rows = rng() % 70;
            for (size_t i = 0; i < rows; ++i) {
                time += static_cast<int64_t>(rng() % 6) + (rng() % 25 == 0 ? 700 : 0);
                batch.push_back({.Id = id++, .Time = time});
            }
        }
        TBatchOptions options{.OffsetWidth = round % 2 ? 4 : 8};
        CheckHop(batches, options, slide, size, offset);
        // The same rows out of time order, some of them unselected (#1271).
        for (auto& batch : batches) {
            std::ranges::shuffle(batch, rng);
            for (auto& row : batch) {
                row.Selected = rng() % 8 != 0;
            }
        }
        CheckHop(batches, {.OffsetWidth = options.OffsetWidth, .ForceSelection = true}, slide, size, offset);
        if (HasFailure()) {
            FAIL() << "round " << round;
        }
    }
}

TEST_F(HopExec, SelectionIsCompactedAway) {
    std::mt19937_64 rng(7);
    for (const int percent : {0, 5, 50, 95, 100}) {
        for (const auto& [slide, size, offset] :
            {std::tuple{10u, 30u, 0u}, std::tuple{7u, 10u, 3u}, std::tuple{10u, 10u, 0u}})
        {
            std::vector<std::vector<TRow>> batches(3);
            int64_t id = 1;
            int64_t time = 0;
            for (auto& batch : batches) {
                for (int i = 0; i < 120; ++i) {
                    time += static_cast<int64_t>(rng() % 7) + (i % 40 == 39 ? 400 : 0);
                    batch.push_back({
                        .Id = id++,
                        .Time = time,
                        .Selected = static_cast<int>(rng() % 100) < percent,
                    });
                }
            }
            for (const int offsetWidth : {4, 8}) {
                CheckHop(batches, {.OffsetWidth = offsetWidth, .ForceSelection = true}, slide, size, offset);
            }
        }
    }
}

TEST_F(HopExec, NullTimesAreDropped) {
    std::mt19937_64 rng(11);
    for (const int percent : {0, 10, 60, 100}) {
        std::vector<std::vector<TRow>> batches(2);
        int64_t id = 1;
        int64_t time = 0;
        for (auto& batch : batches) {
            for (int i = 0; i < 150; ++i) {
                time += static_cast<int64_t>(rng() % 5);
                TRow row{.Id = id++, .Time = time};
                if (static_cast<int>(rng() % 100) < percent) {
                    row.Time.reset();
                }
                // Both at once: a NULL time in an unselected row is read by nobody.
                row.Selected = rng() % 4 != 0;
                batch.push_back(row);
            }
        }
        CheckHop(batches, {.Time = NullableTimeI64}, 10, 30);
        CheckHop(batches, {.Time = NullableTimeI64}, 3, 8, 2);
    }
    // NULLs first and last, as a sort leaves them.
    std::vector<TRow> rows = RowsAt({0, 0, 5, 6, 17, 0});
    rows[0].Time.reset();
    rows[1].Time.reset();
    rows[5].Time.reset();
    auto windows = CheckHop({rows}, {.Time = NullableTimeI64}, 10, 10);
    ASSERT_EQ(windows.size(), 2u);
    EXPECT_EQ(windows[0], (TWindowRows{.Start = 0, .Ids = {3, 4}}));
    EXPECT_EQ(windows[1], (TWindowRows{.Start = 10, .Ids = {5}}));
}

TEST_F(HopExec, DenseBatchIsViewedNotCopied) {
    // A Selection that selects every row and a mask without a NULL lose no row, so
    // the windows are views of the input's own buffers.
    const auto rows = RowsAt({1, 2, 13, 14, 25});
    for (const bool nullable : {false, true}) {
        const TTimeType time = nullable ? NullableTimeI64 : TimeI64;
        TBatchOptions options{.Time = time, .ForceSelection = true};
        THopHarness harness(HopCode(time, 10, 10));
        TRowSet batch = MakeBatch(rows, options);
        auto* data = static_cast<TBatchData*>(batch.Private);
        std::vector<uint8_t> allValid(1, 0xff);
        if (nullable) {
            batch.Columns[0].Mask = allValid.data();
        }
        const char* times = data->Time.data();
        const char* names = data->Names.data();
        ASSERT_TRUE(harness.Input.Push(0, std::move(batch)));

        ASSERT_EQ(harness.Task->Execute(), ETaskResult::OK);
        auto first = harness.Fetch();
        ASSERT_TRUE(first);
        EXPECT_EQ(first->Columns[0].Data, times);
        // The first window starts at offset 0 and shares the offsets as well.
        EXPECT_EQ(first->Columns[2].Offsets, data->Offsets32.data());
        Release(&*first);

        ASSERT_EQ(harness.Task->Execute(), ETaskResult::OK);
        auto second = harness.Fetch();
        ASSERT_TRUE(second);
        EXPECT_EQ(second->RowCount, 2);
        EXPECT_EQ(second->Columns[0].Data, times + 2 * sizeof(int64_t));
        EXPECT_EQ(second->Columns[1].MaskBitOffset, ValueMaskBitOffset + 2);
        // The bytes of the strings are shared; the offsets are the window's own, from 0.
        EXPECT_EQ(second->Columns[2].Data, names + data->Offsets32[2]);
        EXPECT_NE(second->Columns[2].Offsets, data->Offsets32.data() + 2);
        EXPECT_EQ(static_cast<const int32_t*>(second->Columns[2].Offsets)[0], 0);
        Release(&*second);
    }
}

TEST_F(HopExec, WindowsCarryOnlyThePlannedColumns) {
    // Without the time column: the windows past the first rebase the name offsets.
    const auto rows = RowsAt({1, 5, 12, 18, 25, 31});
    const auto expected = Oracle(rows, TimeI64, 10, 30, 0);
    for (const bool windowStart : {false, true}) {
        SCOPED_TRACE(windowStart ? "with the window start" : "without the window start");
        auto plan = PlanHop(RowType(TimeI64), "ts", {"id", "name"}, windowStart, 10, 30, 0);
        ASSERT_TRUE(plan) << plan.error().ToString();
        THopHarness harness(MakeHopCode(HopKernels(TimeI64), std::move(*plan)));
        ASSERT_TRUE(harness.Input.Push(0, MakeBatch(rows, {})));
        harness.Input.Finish(0);
        std::vector<TWindowRows> windows;
        while (harness.Task->Execute() != ETaskResult::FINISHED) {
            auto window = harness.Fetch();
            ASSERT_TRUE(window);
            ASSERT_EQ(window->ColumnCount, windowStart ? 3 : 2);
            ASSERT_LT(windows.size(), expected.size());
            const auto* ids = reinterpret_cast<const int32_t*>(window->Columns[0].Data);
            const auto& name = window->Columns[1];
            const auto* offsets = static_cast<const int32_t*>(name.Offsets);
            TWindowRows read{
                .Start = windowStart ? LoadTime(window->Columns[2].Data, TimeI64, 0) : expected[windows.size()].Start,
            };
            for (int64_t row = 0; row < window->RowCount; ++row) {
                read.Ids.push_back(ids[row]);
                const std::string text(name.Data + offsets[row], static_cast<size_t>(offsets[row + 1] - offsets[row]));
                EXPECT_EQ(text, ids[row] % 5 != 0 ? NameOf(ids[row]) : "") << "row " << ids[row];
            }
            windows.push_back(std::move(read));
            Release(&*window);
        }
        EXPECT_EQ(windows, expected);
    }
}

TEST_F(HopExec, TimeTypes) {
    const std::vector<TTimeType> types = {
        {.Kind = TIntegerType::I8, .Width = 1},
        {.Kind = TIntegerType::U8, .Width = 1, .Unsigned = true},
        {.Kind = TIntegerType::I16, .Width = 2},
        {.Kind = TIntegerType::U16, .Width = 2, .Unsigned = true},
        {.Kind = TIntegerType::I32, .Width = 4},
        {.Kind = TIntegerType::U32, .Width = 4, .Unsigned = true},
        {.Kind = TIntegerType::I64, .Width = 8},
        {.Kind = TIntegerType::U64, .Width = 8, .Unsigned = true},
        {.Kind = TIntegerType::I32, .Width = 4, .Date = true},
        {.Kind = TIntegerType::I32, .Width = 4, .Date = true, .Nullable = true},
    };
    for (const auto& type : types) {
        SCOPED_TRACE("width " + std::to_string(type.Width) + (type.Unsigned ? " unsigned" : " signed")
            + (type.Date ? " date" : ""));
        std::vector<int64_t> times = {0, 3, 4, 11, 12, 40, 41, 77, 90};
        if (!type.Unsigned) {
            // Times below zero are before every window.
            times.insert(times.begin(), {-100, -1});
        }
        auto rows = RowsAt(times);
        CheckHop({rows}, {.Time = type}, 5, 15, 2);
        // The radix sort of a batch out of time order reads keys of the time's width.
        const std::vector<TRow> reversed(rows.rbegin(), rows.rend());
        CheckHop({reversed}, {.Time = type}, 5, 15, 2);
        if (type.Nullable) {
            rows[3].Time.reset();
            CheckHop({rows}, {.Time = type}, 5, 15, 2);
        }
    }
}

TEST_F(HopExec, DatesNearToday) {
    // Days since 1970: a week of rows, weekly windows that slide by a day.
    const TTimeType date{.Kind = TIntegerType::I32, .Width = 4, .Date = true};
    auto windows = CheckHop({RowsAt({20800, 20801, 20801, 20803, 20806})}, {.Time = date}, 1, 7);
    ASSERT_FALSE(windows.empty());
    EXPECT_EQ(windows.front(), (TWindowRows{.Start = 20794, .Ids = {1}}));
    EXPECT_EQ(windows.back(), (TWindowRows{.Start = 20806, .Ids = {5}}));
}

TEST_F(HopExec, UnsignedTimesAboveTheSignedRange) {
    const TTimeType u64{.Kind = TIntegerType::U64, .Width = 8, .Unsigned = true};
    const uint64_t half = uint64_t{1} << 63;
    const uint64_t quarter = uint64_t{1} << 62;
    const auto rows = RowsAt({
        static_cast<int64_t>(half + 5),
        static_cast<int64_t>(half + 6),
        static_cast<int64_t>(half + (uint64_t{1} << 61)),
    });
    // Window 2 of a grid of quarters: [2^63, 2^63 + 2^62).
    auto windows = RunHop(HopCode(u64, quarter, quarter), {rows}, {.Time = u64});
    ASSERT_EQ(windows.size(), 1u);
    EXPECT_EQ(windows[0], (TWindowRows{.Start = half, .Ids = {1, 2, 3}}));
}

TEST_F(HopExec, WindowEndPastTheTimeTypeFails) {
    // [100, 130) does not end at an i8 time: no wrapped window end.
    const TTimeType i8{.Kind = TIntegerType::I8, .Width = 1};
    int destroyed = 0;
    EXPECT_THROW(RunHop(HopCode(i8, 10, 30), {RowsAt({1, 105})}, {.Time = i8}, &destroyed), NQumir::TError);
    EXPECT_EQ(destroyed, 1);

    // The last window of the range that still ends inside it is fine.
    auto windows = RunHop(HopCode(i8, 10, 27), {RowsAt({1, 105})}, {.Time = i8});
    ASSERT_FALSE(windows.empty());
    EXPECT_EQ(windows.back(), (TWindowRows{.Start = 100, .Ids = {2}}));

    const TTimeType u64{.Kind = TIntegerType::U64, .Width = 8, .Unsigned = true};
    const uint64_t quarter = uint64_t{1} << 62;
    EXPECT_THROW(
        RunHop(HopCode(u64, quarter, quarter), {RowsAt({static_cast<int64_t>(3 * quarter + 9)})}, {.Time = u64}),
        NQumir::TError);
}

// The same program on the Qumir VM, the backend of a browser: the window column,
// the rebased offsets, a compaction and a sort.
TEST_F(HopExec, RunsOnTheVm) {
    TKernelCompiler compiler({
        .Types = SharedTestTypes(),
        .Annotation = TestAnnotation(),
        .Backend = EKernelBackend::Vm,
    });
    const TTimeType date{.Kind = TIntegerType::I32, .Width = 4, .Date = true, .Nullable = true};
    auto plan = PlanHop(RowType(date), "ts", RowColumns, true, 10, 30, 5);
    ASSERT_TRUE(plan) << plan.error().ToString();
    const auto code = MakeHopCode(compiler.CompileHop(RowType(date), 0), std::move(*plan));

    auto rows = RowsAt({1, 5, 12, 18, 25, 31, 44, 47, 90});
    const std::vector<std::vector<TRow>> dense = {rows};
    EXPECT_EQ(RunHop(code, dense, {.Time = date}), OracleOf(dense, date, 10, 30, 5));
    rows[2].Selected = false;
    rows[6].Time.reset();
    const std::vector<std::vector<TRow>> sparse = {rows};
    EXPECT_EQ(RunHop(code, sparse, {.Time = date}), OracleOf(sparse, date, 10, 30, 5));
    const std::vector<TRow> reversed(rows.rbegin(), rows.rend());
    const std::vector<std::vector<TRow>> unsorted = {reversed};
    EXPECT_EQ(RunHop(code, unsorted, {.Time = date}), OracleOf(unsorted, date, 10, 30, 5));
}

// The batch lives until its last window is released, in any order of release.
TEST_F(HopExec, BatchIsReleasedOnceAfterTheLastWindow) {
    enum class EOrder { Forward, Reverse, Interleaved };
    for (const auto order : {EOrder::Forward, EOrder::Reverse, EOrder::Interleaved}) {
        for (const bool compacted : {false, true}) {
            int destroyed = 0;
            auto rows = RowsAt({1, 5, 12, 18, 25, 31, 44, 47, 90});
            // Compaction replaces the input by a batch of the kept rows at once.
            rows[3].Selected = !compacted;
            THopHarness harness(HopCode(TimeI64, 10, 30), 1, 64);
            ASSERT_TRUE(harness.Input.Push(0, MakeBatch(rows, {}, &destroyed)));
            harness.Input.Finish(0);

            std::vector<TRowSet> windows;
            while (harness.Task->Execute() != ETaskResult::FINISHED) {
            }
            while (auto window = harness.Fetch()) {
                windows.push_back(*window);
            }
            ASSERT_GT(windows.size(), 3u);
            // The task is done and holds nothing: only the windows keep the batch.
            harness.Task.reset();
            EXPECT_EQ(destroyed, compacted ? 1 : 0);

            std::vector<size_t> indexes;
            const size_t n = windows.size();
            for (size_t i = 0; i < n; ++i) {
                if (order == EOrder::Forward) {
                    indexes.push_back(i);
                } else if (order == EOrder::Reverse) {
                    indexes.push_back(n - 1 - i);
                } else if (i % 2 == 0) {
                    indexes.push_back(i);
                }
            }
            if (order == EOrder::Interleaved) {
                for (size_t i = n; i > 0; --i) {
                    if ((i - 1) % 2 == 1) {
                        indexes.push_back(i - 1);
                    }
                }
            }
            ASSERT_EQ(indexes.size(), n);
            const auto byId = RowsById({rows});
            for (const size_t index : indexes) {
                EXPECT_EQ(destroyed, compacted ? 1 : 0);
                // Still readable, whatever was released before it.
                ReadWindow(windows[index], TimeI64, byId);
                Release(&windows[index]);
            }
            EXPECT_EQ(destroyed, 1);
        }
    }
}

TEST_F(HopExec, BatchWithoutWindowsIsReleasedAtOnce) {
    const auto run = [](std::vector<TRow> rows, uint64_t offset) {
        int destroyed = 0;
        THopHarness harness(HopCode(NullableTimeI64, 10, 30, offset));
        EXPECT_TRUE(harness.Input.Push(0, MakeBatch(rows, {.Time = NullableTimeI64}, &destroyed)));
        EXPECT_EQ(harness.Task->Execute(), ETaskResult::NEED_DATA);
        EXPECT_FALSE(harness.Fetch());
        return destroyed;
    };
    EXPECT_EQ(run(RowsAt({1, 2, 3}), 1000), 1);
    EXPECT_EQ(run({}, 0), 1);
    auto unselected = RowsAt({1, 2, 3});
    auto nulls = RowsAt({1, 2, 3});
    for (size_t i = 0; i < 3; ++i) {
        unselected[i].Selected = false;
        nulls[i].Time.reset();
    }
    EXPECT_EQ(run(unselected, 0), 1);
    EXPECT_EQ(run(nulls, 0), 1);
}

TEST_F(HopExec, TaskDestroyedMidBatchReleasesIt) {
    int destroyed = 0;
    {
        THopHarness harness(HopCode(TimeI64, 10, 30));
        ASSERT_TRUE(harness.Input.Push(0, MakeBatch(RowsAt({1, 5, 12, 18, 25}), {}, &destroyed)));
        // One window in the output lane, the batch open in the task.
        ASSERT_EQ(harness.Task->Execute(), ETaskResult::OK);
        ASSERT_EQ(harness.Task->Execute(), ETaskResult::BLOCKED_OUTPUT);
        EXPECT_EQ(destroyed, 0);
    }
    EXPECT_EQ(destroyed, 1);
}

// The windows leave the task and its heap, as they do under a scheduler: a compacted
// batch has to be detached from the heap, or its columns are freed with it.
TEST_F(HopExec, WindowsOfACompactedBatchOutliveTheTaskHeap) {
    auto rows = RowsAt({1, 5, 12, 18, 25, 31, 44, 47, 90});
    rows[3].Selected = false;
    int destroyed = 0;
    std::vector<TRowSet> windows;
    {
        TKernelHeap heap;
        TKernelHeapScope scope(heap);
        THopHarness harness(HopCode(TimeI64, 10, 30), 1, 64);
        ASSERT_TRUE(harness.Input.Push(0, MakeBatch(rows, {}, &destroyed)));
        harness.Input.Finish(0);
        while (harness.Task->Execute() != ETaskResult::FINISHED) {
        }
        while (auto window = harness.Fetch()) {
            windows.push_back(*window);
        }
    }
    ASSERT_GT(windows.size(), 3u);
    const auto byId = RowsById({rows});
    for (auto& window : windows) {
        ReadWindow(window, TimeI64, byId);
        Release(&window);
    }
    EXPECT_EQ(destroyed, 1);
}

std::shared_ptr<const THopCode> Counted(const std::shared_ptr<const THopCode>& code, int& made) {
    auto counted = std::make_shared<THopCode>(*code);
    counted->FillWindowStart = [fill = code->FillWindowStart, &made](char* out, int64_t rows, uint64_t start) {
        ++made;
        fill(out, rows, start);
    };
    return counted;
}

TEST_F(HopExec, MakesOneWindowAtATime) {
    int made = 0;
    THopHarness harness(Counted(HopCode(TimeI64, 1, 8), made), 1, 4);
    const auto rows = RowsAt({0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15});
    const auto byId = RowsById({rows});
    const auto expected = Oracle(rows, TimeI64, 1, 8, 0);
    ASSERT_EQ(expected.size(), 16u);
    ASSERT_TRUE(harness.Input.Push(0, MakeBatch(rows, {})));

    for (size_t i = 0; i < expected.size(); ++i) {
        // The lane has room for four, yet a run makes and pushes one window.
        ASSERT_EQ(harness.Task->Execute(), ETaskResult::OK);
        EXPECT_EQ(made, static_cast<int>(i + 1));
        auto window = harness.Fetch();
        ASSERT_TRUE(window);
        EXPECT_FALSE(harness.Fetch());
        EXPECT_EQ(ReadWindow(*window, TimeI64, byId), expected[i]);
        Release(&*window);
    }
    EXPECT_EQ(harness.Task->Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(made, 16);
}

TEST_F(HopExec, BlockedOutputDoesNoWork) {
    int made = 0;
    int destroyed = 0;
    THopHarness harness(Counted(HopCode(TimeI64, 10, 10), made), 2, 1);
    // The first batch is one window, the second is two.
    ASSERT_TRUE(harness.Input.Push(0, MakeBatch(RowsAt({1, 2}, 1), {}, &destroyed)));
    ASSERT_TRUE(harness.Input.Push(0, MakeBatch(RowsAt({11, 25}, 10), {}, &destroyed)));
    const auto byId = RowsById({RowsAt({1, 2}, 1), RowsAt({11, 25}, 10)});

    ASSERT_EQ(harness.Task->Execute(), ETaskResult::OK);
    EXPECT_EQ(made, 1);
    EXPECT_EQ(harness.Input.Stats().Popped, 1u);

    // The lane is full: no window is made and the next batch stays in the input.
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(harness.Task->Execute(), ETaskResult::BLOCKED_OUTPUT);
        EXPECT_EQ(made, 1);
        EXPECT_EQ(harness.Input.Stats().Popped, 1u);
    }

    auto first = harness.Fetch();
    ASSERT_TRUE(first);
    EXPECT_EQ(ReadWindow(*first, TimeI64, byId), (TWindowRows{.Start = 0, .Ids = {1, 2}}));
    Release(&*first);
    EXPECT_EQ(destroyed, 1);

    ASSERT_EQ(harness.Task->Execute(), ETaskResult::OK);
    EXPECT_EQ(made, 2);
    EXPECT_EQ(harness.Input.Stats().Popped, 2u);
    ASSERT_EQ(harness.Task->Execute(), ETaskResult::BLOCKED_OUTPUT);
    EXPECT_EQ(made, 2);

    auto second = harness.Fetch();
    ASSERT_TRUE(second);
    EXPECT_EQ(ReadWindow(*second, TimeI64, byId), (TWindowRows{.Start = 10, .Ids = {10}}));
    Release(&*second);
    ASSERT_EQ(harness.Task->Execute(), ETaskResult::OK);
    auto third = harness.Fetch();
    ASSERT_TRUE(third);
    EXPECT_EQ(ReadWindow(*third, TimeI64, byId), (TWindowRows{.Start = 20, .Ids = {11}}));
    // The task let go of the batch with its last window.
    EXPECT_EQ(destroyed, 1);
    Release(&*third);
    EXPECT_EQ(destroyed, 2);
}

TEST_F(HopExec, FinishesAfterTheInput) {
    THopHarness harness(HopCode(TimeI64, 10, 10));
    TRowSet none = {};
    EXPECT_EQ(harness.Task->Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(harness.Output.Fetch(0, none), EFetchResult::NO_DATA);

    ASSERT_TRUE(harness.Input.Push(0, MakeBatch(RowsAt({1, 15}), {})));
    harness.Input.Finish(0);
    ASSERT_EQ(harness.Task->Execute(), ETaskResult::OK);
    // The input has ended, but its windows are not out yet.
    ASSERT_EQ(harness.Task->Execute(), ETaskResult::BLOCKED_OUTPUT);
    auto first = harness.Fetch();
    ASSERT_TRUE(first);
    Release(&*first);
    EXPECT_EQ(harness.Output.Fetch(0, none), EFetchResult::NO_DATA);

    ASSERT_EQ(harness.Task->Execute(), ETaskResult::OK);
    // Finishing waits for room too: the task does nothing while the lane is full.
    ASSERT_EQ(harness.Task->Execute(), ETaskResult::BLOCKED_OUTPUT);
    auto second = harness.Fetch();
    ASSERT_TRUE(second);
    Release(&*second);

    EXPECT_EQ(harness.Task->Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(harness.Output.Fetch(0, none), EFetchResult::FINISHED);
    EXPECT_EQ(harness.Task->Execute(), ETaskResult::FINISHED);
}

// A watermark W becomes the start of the first window that ends after W: none below the
// offset, then one per slide, after the windows of the rows before it.
TEST_F(HopExec, WatermarkBecomesAWindowStartBound) {
    THopHarness harness(HopCode(TimeI64, 10, 30, 5), 8, 8);
    ASSERT_TRUE(harness.Input.PushWatermark(0, {.Time = 3}));
    ASSERT_TRUE(harness.Input.Push(0, MakeBatch(RowsAt({7, 8}), {})));
    for (const uint64_t time : {7, 20, 34, 35, 44, 45}) {
        ASSERT_TRUE(harness.Input.PushWatermark(0, {.Time = time}));
    }
    std::vector<std::string> items;
    for (int step = 0; step < 20; ++step) {
        const auto result = harness.Task->Execute();
        auto taken = LaneItems(harness.Output);
        items.insert(items.end(), taken.begin(), taken.end());
        if (result == ETaskResult::NEED_DATA) {
            break;
        }
    }
    EXPECT_EQ(items, (std::vector<std::string>{"r2", "w5", "w15", "w25"}));
}

// Rows end an idle mark at the consumer, so the next idle mark goes on though its window start
// bound has not moved.
TEST_F(HopExec, SendsAnIdleMarkAgainAfterRows) {
    THopHarness harness(HopCode(TimeI64, 10, 10), 8, 8);
    ASSERT_TRUE(harness.Input.PushWatermark(0, {.Tag = TWatermark::IdleTag, .Time = 23}));
    ASSERT_TRUE(harness.Input.Push(0, MakeBatch(RowsAt({25}), {})));
    ASSERT_TRUE(harness.Input.PushWatermark(0, {.Tag = TWatermark::IdleTag, .Time = 25}));
    std::vector<std::string> items;
    for (int step = 0; step < 10; ++step) {
        const auto result = harness.Task->Execute();
        auto taken = LaneItems(harness.Output);
        items.insert(items.end(), taken.begin(), taken.end());
        if (result == ETaskResult::NEED_DATA) {
            break;
        }
    }
    EXPECT_EQ(items, (std::vector<std::string>{"i20", "r1", "i20"}));
}

TEST_F(HopExec, UnsupportedColumnsFailWhenPrepared) {
    auto& types = TestTypes();
    const auto i64 = types.MakeInteger();
    const auto error = [&](std::vector<std::pair<std::string, NQumir::NAst::TTypePtr>> fields) -> std::string {
        TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
        auto plan = CompileHopPlan(compiler, *types.MakeStruct(std::move(fields)), "ts", {"ts"}, true, 10, 30, 0);
        return plan ? "" : plan.error().ToString();
    };

    // A bool column is bit-packed and a DictString column is codes into a dictionary
    // of its batch: neither is cut at a byte of its own.
    EXPECT_NE(error({{"ts", i64}, {"flag", types.Make<NQumir::NAst::TBoolType>()}})
        .find("HOP does not support column flag"), std::string::npos);
    EXPECT_NE(error({{"ts", i64}, {"flag", MakeNullableType(types, types.Make<NQumir::NAst::TBoolType>())}})
        .find("HOP does not support column flag"), std::string::npos);
    EXPECT_NE(error({{"ts", i64}, {"city", NQumir::NRegistry::QumirDbNamedType(types, "DictString")}})
        .find("HOP does not support column city"), std::string::npos);

    // The time is an integer, a DATE or a TIMESTAMP.
    EXPECT_NE(error({{"ts", types.MakeFloat(NQumir::NAst::TFloatType::F64)}, {"x", i64}})
        .find("HOP time column ts must be an integer, a DATE or a TIMESTAMP"), std::string::npos);
    EXPECT_NE(error({{"ts", types.Make<NQumir::NAst::TStringType>()}, {"x", i64}})
        .find("HOP time column ts must be an integer, a DATE or a TIMESTAMP"), std::string::npos);
    EXPECT_NE(error({{"ts", MakeDecimalType(types, {.Precision = 30, .Scale = 2})}, {"x", i64}})
        .find("HOP time column ts must be an integer, a DATE or a TIMESTAMP"), std::string::npos);

    EXPECT_EQ(error({{"ts", MakeDateType(types)}, {"x", types.MakeFloat(NQumir::NAst::TFloatType::F64)}}), "");
    EXPECT_EQ(error({{"ts", MakeTimestampType(types)}, {"x", i64}}), "");
}

TEST_F(HopExec, BatchThatBreaksItsSchemaFails) {
    int destroyed = 0;
    {
        THopHarness harness(HopCode(TimeI64, 10, 30));
        TRowSet batch = MakeBatch(RowsAt({1, 2}), {}, &destroyed);
        batch.ColumnCount = 3;
        ASSERT_TRUE(harness.Input.Push(0, std::move(batch)));
        EXPECT_THROW(harness.Task->Execute(), std::logic_error);
    }
    EXPECT_EQ(destroyed, 1);
}

// Only a DictString column reads its Dictionary; a join leaves it unset in the others.
TEST_F(HopExec, IgnoresTheDictionaryOfAPlainColumn) {
    TStringDictionary dictionary{};
    THopHarness harness(HopCode(TimeI64, 10, 30));
    TRowSet batch = MakeBatch(RowsAt({1, 2}), {});
    batch.Columns[1].Dictionary = &dictionary;
    batch.Columns[2].Dictionary = &dictionary;
    ASSERT_TRUE(harness.Input.Push(0, std::move(batch)));
    EXPECT_NO_THROW(harness.Task->Execute());
    auto window = harness.Fetch();
    ASSERT_TRUE(window);
    Release(&*window);
}

namespace {

// A stream of HOP input: each call hands out a batch of rows at `Times`, or waits when it
// has none, and then vouches for the times below `Watermark`. After the last call it waits
// until released, then ends.
struct TTimedCall {
    std::vector<int64_t> Times;
    uint64_t Watermark = 0;
};

struct TTimedStream {
    std::vector<TTimedCall> Calls;
    size_t Next = 0;
    int64_t NextId = 1;
    uint64_t Watermark = 0;
    std::atomic<bool> Released = false;
};

// What the windowed aggregate emitted: per window its start, count(*) and sum(id).
struct TCollectedWindows {
    std::mutex Lock;
    std::vector<std::tuple<uint64_t, int64_t, int64_t>> Windows;
    std::vector<uint64_t> Bounds;
};

} // namespace

// HOP and the windowed final aggregate on the threaded scheduler, over a stream that reports
// event time. HOP turns the source's W into W', the start of the first window that holds W, and
// the aggregate emits exactly the windows that start before W' while the source waits, then
// passes W' on; the end of the stream emits the rest. Sliding windows, slide 10 and size 30, on
// a grid shifted by 5.
TEST_F(HopExec, WindowedAggregateClosesTheWindowsBeforeTheHopBound) {
    // Ids 1-3 at 5, 12, 17 with W 17, ids 4-6 at 26, 34, 38 with W 38, then a wait with W 45.
    // W' is 5 (nothing closes), 15 (window 5 closes) and 25 (window 15 closes; window 25 holds
    // the time 45, so it stays open).
    auto stream = std::make_shared<TTimedStream>();
    stream->Calls = {{{5, 12, 17}, 17}, {{26, 34, 38}, 38}, {{}, 45}};
    auto sourceCode = std::make_shared<TSourceCode>([](void* raw, TRowSet& rowSet) {
        auto& timed = *static_cast<TTimedStream*>(raw);
        if (timed.Next == timed.Calls.size()) {
            return timed.Released.load(std::memory_order_acquire) ? ETaskResult::FINISHED : ETaskResult::WAITING;
        }
        const auto& call = timed.Calls[timed.Next++];
        timed.Watermark = call.Watermark;
        if (call.Times.empty()) {
            return ETaskResult::WAITING;
        }
        rowSet = MakeBatch(RowsAt(call.Times, timed.NextId), {});
        timed.NextId += static_cast<int64_t>(call.Times.size());
        return ETaskResult::OK;
    });
    sourceCode->Watermark = [](void* raw) {
        return TWatermark{.Time = static_cast<TTimedStream*>(raw)->Watermark};
    };

    // count(*) and sum(id) by the window start, the HOP column after the input columns.
    auto& types = TestTypes();
    auto fields = RowType(TimeI64).Fields;
    fields.emplace_back("window_start", types.MakeInteger());
    const auto& input = *types.MakeStruct(std::move(fields));
    const auto spec = NKernel::BuildAggregateKernelSpec(types, TestAnnotation(), input, {"window_start"}, {
        {.Name = "n", .Func = "count"},
        {.Name = "s", .Func = "sum", .Arg = NQumir::MakeIntrusive<NQumir::NAst::TIdentExpr>(NQumir::TLocation{}, "id")},
    });
    TKernelCompiler compiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()});
    const auto kernel = NTest::CompileAggregateKernel(compiler, spec, EPipelineSinkKind::WindowedAggregate);
    auto code = std::make_shared<TKernelCode>(TKernelCode{
        .Slot = kernel.Slot,
        .Words = NTest::AggregateWords(kernel, {}, FallbackPipelineWindowRows,
            TAggregateWindow{.Column = WindowStartColumn, .Width = 8}),
    });
    auto collected = std::make_shared<TCollectedWindows>();
    auto sinkCode = std::make_shared<TSinkCode>([](void* raw, const TRowSet& rows) {
        auto& windows = *static_cast<TCollectedWindows*>(raw);
        std::lock_guard lock(windows.Lock);
        for (int64_t row = 0; row < rows.RowCount; ++row) {
            windows.Windows.emplace_back(
                reinterpret_cast<const uint64_t*>(rows.Columns[0].Data)[row],
                reinterpret_cast<const int64_t*>(rows.Columns[1].Data)[row],
                reinterpret_cast<const int64_t*>(rows.Columns[2].Data)[row]);
        }
        return ETaskResult::OK;
    });
    sinkCode->WriteWatermark = [](void* raw, TWatermark watermark) {
        auto& windows = *static_cast<TCollectedWindows*>(raw);
        std::lock_guard lock(windows.Lock);
        windows.Bounds.push_back(watermark.Time);
        return ETaskResult::OK;
    };

    TTaskGraph graph;
    auto sourceToHop = std::make_unique<TOneToOneConnection>(1);
    auto hopToAggregate = std::make_unique<TOneToOneConnection>(1);
    auto aggregateToSink = std::make_unique<TOneToOneConnection>(1);
    auto& source = graph.AddOwnedNode(std::make_unique<TSourceTask>(
        sourceCode, stream, TOutputPort{.Connection = sourceToHop.get()}));
    auto& hop = graph.AddOwnedNode(std::make_unique<THopTask>(HopCode(TimeI64, 10, 30, 5),
        TInputPort{.Connection = sourceToHop.get()}, TOutputPort{.Connection = hopToAggregate.get()}));
    auto& aggregate = graph.AddOwnedNode(std::make_unique<TKernelTask>(code,
        std::vector{TInputPort{.Connection = hopToAggregate.get()}},
        TOutputPort{.Connection = aggregateToSink.get()}));
    auto& sink = graph.AddOwnedNode(std::make_unique<TSinkTask>(
        sinkCode, collected, TInputPort{.Connection = aggregateToSink.get()}));
    graph.AddOwnedEdge(source, hop, std::move(sourceToHop));
    graph.AddOwnedEdge(hop, aggregate, std::move(hopToAggregate));
    graph.AddOwnedEdge(aggregate, sink, std::move(aggregateToSink));

    TThreadedScheduler scheduler(Unwrap(graph.Seal()), TestWorkerPool(), 2);
    TSchedulerChannel channel(scheduler);
    using TWindows = std::vector<std::tuple<uint64_t, int64_t, int64_t>>;
    TWindows whileWaiting;
    std::thread waker([&] {
        const auto count = [&] {
            std::lock_guard lock(collected->Lock);
            return collected->Windows.size();
        };
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (count() < 2 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // Room for a window that the bound leaves open to come out by mistake.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        {
            std::lock_guard lock(collected->Lock);
            whileWaiting = collected->Windows;
        }
        stream->Released.store(true, std::memory_order_release);
        channel.Notify(&source);
    });
    const auto run = scheduler.Run();
    waker.join();
    ASSERT_TRUE(Succeeded(run));
    EXPECT_EQ(whileWaiting, (TWindows{{5, 5, 15}, {15, 4, 18}}));
    EXPECT_EQ(collected->Windows, (TWindows{{5, 5, 15}, {15, 4, 18}, {25, 3, 15}, {35, 1, 6}}));
    EXPECT_EQ(collected->Bounds, (std::vector<uint64_t>{5, 15, 25}));
}

int main(int argc, char** argv) {
    NQumir::NCodeGen::TLLVMInitializer initializer;
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
