#include "kernel_heap_fixture.h"
#include "stage_kernel_test_util.h"

// The layouts of the aggregate hash table: the row layout's kernels
// (kernel/aggregation/aggregation_rows.oz) on their own, the aggregate
// operator in each layout and across the move from the swiss table, and the
// planning rule that chooses between them.

#include "qumirdb_source_module.h"
#include "test_batch.h"
#include "test_types.h"

#include <qdb/exec/instrumentation/operator.h>
#include <qdb/exec/planner_helpers.h>
#include <qdb/io/rowset.h>
#include <qdb/kernel/aggregate_key.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/gen.h>
#include <qdb/kernel/lib.h>
#include <qdb/kernel/spec.h>
#include <qdb/plan/types/decimal.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/settings/settings.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>

#include <qumir/codegen/llvm/llvm_initializer.h>
#include <qumir/runner/runner_llvm.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

using namespace NQdb;
using namespace NQumir::NAst;

namespace {

// The flags of DISABLED_LayoutMicrobenchmark (main).
size_t BenchTasks = 1;
int64_t BenchMaxGroups = int64_t{16} << 20;

// ---- the row layout's kernels ----

// Mirrors the HashTable of modules/qumirdb.oz with the row layout's structs.
struct TArena {
    uint8_t** Blocks = nullptr;
    int64_t BlockCount = 0;
    int64_t BlockCapacity = 0;
    int64_t BlockRows = 0;
    int64_t RowBytes = 0;
    int64_t Rows = 0;
    int64_t CurRows = 0;
};

struct TTable {
    uint64_t* Entries = nullptr;
    int64_t Capacity = 0;
    uint64_t Mask = 0;
    int64_t Shift = 0;
    int64_t Rows = 0;
    int64_t Keys = 0;
};

struct TScratch {
    uint64_t* Hashes = nullptr;
    uint64_t* Salts = nullptr;
    uint64_t* Offsets = nullptr;
    uint64_t* Entries = nullptr;
    int64_t* Rows = nullptr;
    int64_t* Work = nullptr;
    uint8_t* Keys = nullptr;
    int64_t Capacity = 0;
};

struct THashTable {
    uint8_t* Keys = nullptr;
    uint8_t* Ctrl = nullptr;
    int64_t* SlotId = nullptr;
    uint8_t* GroupKeys = nullptr;
    int64_t** AggBuffers = nullptr;
    uint8_t** OwnedBlocks = nullptr;
    int64_t OwnedBlockCount = 0;
    int64_t OwnedBlockCapacity = 0;
    int64_t Capacity = 0;
    int64_t Size = 0;
    int64_t NumAggs = 0;
    int64_t NumKeys = 0;
    int64_t KeySize = 0;
    int64_t CacheBytes = 0;
    uint64_t* Ahead = nullptr;
    TArena RowArena;
    TTable RowTable;
    TScratch RowScratch;
    int64_t RowSwitchGroups = 0;
    int64_t RowExpectedGroups = 0;
    int64_t RowRebuilds = 0;
    int64_t RowMovedFromSlots = 0;
};

// An i64 key with one state word: rows of [hash, key, state], four rows per
// arena block, so that every test spans several blocks.
constexpr int64_t KeyOffset = 8;
constexpr int64_t StateOffset = 16;

constexpr const char* RowEntries = R"(
(block
  (fun key_owned_bytes ((var key i64)) -> i64 (block (return 0)))
  (fun key_clone_owned ((var key i64) (var storage <ptr u8>)) -> i64 (block (return key)))
  (fun test_rows_init ((var ht <ref HashTable>) (var groups i64)) -> bool
    (block (return (call agr_init ht groups 1 8 24 4))))
  (fun test_rows_reserve ((var ht <ref HashTable>) (var n i64)) -> bool
    (block (return (call rt_scratch_reserve (field ht RowScratch) n 8))))
  (fun test_rows_find ((var ht <ref HashTable>) (var count i64)) -> bool
    (block (return (call agr_find_or_insert ht count 8 8 16 (cast 0 <ptr i64>) (cast 0 <ptr i64>)))))
  (fun test_rows_from_swiss ((var ht <ref HashTable>)) -> bool
    (block (return (call agr_from_swiss ht 8 16 24 4 (cast 0 <ptr i64>)))))
  (fun test_swiss_init ((var ht <ref HashTable>) (var capacity i64)) -> bool
    (block (return (call aht_init ht capacity 1 8))))
  (fun test_swiss_upsert ((var ht <ref HashTable>) (var key i64)
                          (var is_new <ref i64>) (var hash u64)) -> i64
    (block (return (call aht_upsert_aggregate ht key 0 is_new hash)))))
)";

using AggregateTable = NQdb::NTest::TKernelHeapTest;

class RowLayoutKernels : public NQdb::NTest::TKernelHeapTest {
protected:
    void SetUp() override {
        std::vector<TExprPtr> functions;
        auto add = [&](const std::string& source, const std::string& name) {
            auto library = NKernel::ParseFunctionLibrary(TestTypes(), source);
            ASSERT_TRUE(library) << name << ": " << library.error().ToString();
            std::erase_if(*library, [](const auto& stmt) {
                auto fun = NQumir::NAst::TMaybeNode<NQumir::NAst::TFunDecl>(stmt);
                return fun && fun.Cast()->Name == "aht_update";
            });
            functions.insert(functions.end(), library->begin(), library->end());
        };
        for (const char* name : {
                 "key_ops_i64.oz", "swiss_group.oz", "robin_hood_rehash_generic.oz",
                 "owned_arena_lifecycle.oz", "aggregation_hashtable_generic.oz",
                 "owned_blocks.oz", "robin_hood_dual_key.oz"}) {
            add(NKernel::ReadKernel("aggregation", name), name);
        }
        add(NKernel::ReadKernel(".", "row_table.oz"), "row_table.oz");
        add(NKernel::ReadKernel("aggregation", "aggregation_rows.oz"), "aggregation_rows.oz");
        add(RowEntries, "entries");

        auto options = KernelRunnerOptions();
        options.CoreInput = true;
        options.NativeCode = true;
        NTest::ConfigureQumirDbSourceModule(options);
        Runner_ = std::make_unique<NQumir::TLLVMRunner>(options, nullptr, &NQdb::TestTypes());
        auto program = NQumir::MakeIntrusive<TBlockExpr>(NQumir::TLocation{}, std::move(functions));
        NTest::AddQumirDbUse(program);
        std::string error;
        auto kernels = Runner_->CompileKernelAst(program, {
            "test_rows_init", "test_rows_reserve", "test_rows_find", "test_rows_from_swiss",
            "test_swiss_init", "test_swiss_upsert", "rh_hash",
            "swiss_group_width"}, &error);
        ASSERT_EQ(kernels.size(), 8u) << error;
        RowsInit_ = reinterpret_cast<bool(*)(THashTable*, int64_t)>(kernels.at("test_rows_init"));
        Reserve_ = reinterpret_cast<bool(*)(THashTable*, int64_t)>(kernels.at("test_rows_reserve"));
        Find_ = reinterpret_cast<bool(*)(THashTable*, int64_t)>(kernels.at("test_rows_find"));
        FromSwiss_ = reinterpret_cast<bool(*)(THashTable*)>(kernels.at("test_rows_from_swiss"));
        SwissInit_ = reinterpret_cast<bool(*)(THashTable*, int64_t)>(kernels.at("test_swiss_init"));
        SwissUpsert_ = reinterpret_cast<int64_t(*)(THashTable*, int64_t, int64_t*, uint64_t)>(
            kernels.at("test_swiss_upsert"));
        Hash_ = reinterpret_cast<uint64_t(*)(int64_t)>(kernels.at("rh_hash"));
        SwissWidth_ = reinterpret_cast<int64_t(*)()>(kernels.at("swiss_group_width"))();
    }

    // Finds or inserts the groups of `keys` with the given hashes; returns the
    // scratch's Entries for them: the group's row, bit 0 for the inserting row.
    std::vector<uint64_t> FindOrInsert(
        const std::vector<int64_t>& keys, const std::vector<uint64_t>& hashes)
    {
        EXPECT_TRUE(Reserve_(&Table_, static_cast<int64_t>(keys.size())));
        auto* scratchKeys = reinterpret_cast<int64_t*>(Table_.RowScratch.Keys);
        for (size_t j = 0; j < keys.size(); ++j) {
            scratchKeys[j] = keys[j];
            Table_.RowScratch.Hashes[j] = hashes[j];
        }
        EXPECT_TRUE(Find_(&Table_, static_cast<int64_t>(keys.size())));
        return {Table_.RowScratch.Entries, Table_.RowScratch.Entries + keys.size()};
    }

    std::vector<uint64_t> FindOrInsert(const std::vector<int64_t>& keys) {
        std::vector<uint64_t> hashes;
        for (const auto key : keys) {
            hashes.push_back(Hash_(key));
        }
        return FindOrInsert(keys, hashes);
    }

    static uint8_t* RowOf(uint64_t group) {
        return reinterpret_cast<uint8_t*>(group & ~uint64_t{1});
    }

    static bool Inserted(uint64_t group) {
        return (group & 1) != 0;
    }

    static int64_t KeyOf(const uint8_t* row) {
        int64_t key;
        std::memcpy(&key, row + KeyOffset, sizeof(key));
        return key;
    }

    static int64_t& StateOf(uint8_t* row) {
        return *reinterpret_cast<int64_t*>(row + StateOffset);
    }

    // Every arena row in order.
    std::vector<uint8_t*> ArenaRows() const {
        std::vector<uint8_t*> rows;
        const auto& arena = Table_.RowArena;
        for (int64_t b = 0; b < arena.BlockCount; ++b) {
            const int64_t count = b + 1 == arena.BlockCount ? arena.CurRows : arena.BlockRows;
            for (int64_t r = 0; r < count; ++r) {
                rows.push_back(arena.Blocks[b] + r * arena.RowBytes);
            }
        }
        return rows;
    }

    std::unique_ptr<NQumir::TLLVMRunner> Runner_;
    THashTable Table_;
    bool (*RowsInit_)(THashTable*, int64_t) = nullptr;
    bool (*Reserve_)(THashTable*, int64_t) = nullptr;
    bool (*Find_)(THashTable*, int64_t) = nullptr;
    bool (*FromSwiss_)(THashTable*) = nullptr;
    bool (*SwissInit_)(THashTable*, int64_t) = nullptr;
    int64_t (*SwissUpsert_)(THashTable*, int64_t, int64_t*, uint64_t) = nullptr;
    uint64_t (*Hash_)(int64_t) = nullptr;
    int64_t SwissWidth_ = 0;
};

TEST_F(RowLayoutKernels, FirstRowOfANewKeyInsertsItsGroup) {
    ASSERT_TRUE(RowsInit_(&Table_, 1));
    const auto groups = FindOrInsert({5, 5, 7, 5, 7, 9});
    EXPECT_EQ(Table_.Size, 3);
    EXPECT_EQ(Table_.RowArena.Rows, 3);
    EXPECT_TRUE(Inserted(groups[0]));
    EXPECT_FALSE(Inserted(groups[1]));
    EXPECT_TRUE(Inserted(groups[2]));
    EXPECT_FALSE(Inserted(groups[3]));
    EXPECT_FALSE(Inserted(groups[4]));
    EXPECT_TRUE(Inserted(groups[5]));
    EXPECT_EQ(RowOf(groups[1]), RowOf(groups[0]));
    EXPECT_EQ(RowOf(groups[3]), RowOf(groups[0]));
    EXPECT_EQ(RowOf(groups[4]), RowOf(groups[2]));
    EXPECT_EQ(KeyOf(RowOf(groups[0])), 5);
    EXPECT_EQ(KeyOf(RowOf(groups[2])), 7);
    EXPECT_EQ(KeyOf(RowOf(groups[5])), 9);
    // A new group's states are zero and the row keeps its hash for growth.
    EXPECT_EQ(StateOf(RowOf(groups[5])), 0);
    EXPECT_EQ(*reinterpret_cast<uint64_t*>(RowOf(groups[2])), Hash_(7));

    StateOf(RowOf(groups[0])) = 42;
    const auto again = FindOrInsert({7, 5, 11});
    EXPECT_EQ(Table_.Size, 4);
    EXPECT_EQ(again[0], groups[2] & ~uint64_t{1});
    EXPECT_EQ(again[1], groups[0] & ~uint64_t{1});
    EXPECT_TRUE(Inserted(again[2]));
    EXPECT_EQ(StateOf(RowOf(again[1])), 42);
}

TEST_F(RowLayoutKernels, EqualSaltsCompareKeys) {
    ASSERT_TRUE(RowsInit_(&Table_, 1));
    // One hash for every key: one home entry and one salt, so every candidate
    // matches by salt and only the key tells the groups apart.
    std::vector<int64_t> keys;
    for (int64_t i = 0; i < 300; ++i) {
        keys.push_back(i % 120);
    }
    std::vector<uint64_t> hashes(keys.size(), 0x1234'5678'9abc'def0ull);
    const auto groups = FindOrInsert(keys, hashes);
    EXPECT_EQ(Table_.Size, 120);
    std::map<int64_t, uint8_t*> rows;
    for (size_t j = 0; j < keys.size(); ++j) {
        EXPECT_EQ(Inserted(groups[j]), j < 120) << j;
        EXPECT_EQ(KeyOf(RowOf(groups[j])), keys[j]);
        auto [it, inserted] = rows.emplace(keys[j], RowOf(groups[j]));
        EXPECT_EQ(it->second, RowOf(groups[j]));
    }
    // Rows that meet a salt match with another key move on one entry a pass;
    // when they reach the end of the run, they could fill more than half of
    // the entries, so the table grows in that pass and they seek again.
    keys.clear();
    for (int64_t i = 0; i < 600; ++i) {
        keys.push_back(1000 + i);
    }
    hashes.assign(keys.size(), 0x1234'5678'9abc'def0ull);
    const int64_t capacity = Table_.RowTable.Capacity;
    const auto more = FindOrInsert(keys, hashes);
    EXPECT_GT(Table_.RowTable.Capacity, capacity);
    EXPECT_EQ(Table_.Size, 720);
    for (size_t j = 0; j < keys.size(); ++j) {
        EXPECT_TRUE(Inserted(more[j]));
        EXPECT_EQ(KeyOf(RowOf(more[j])), keys[j]);
    }
    keys.clear();
    for (const auto& [key, row] : rows) {
        keys.push_back(key);
    }
    hashes.assign(keys.size(), 0x1234'5678'9abc'def0ull);
    const auto found = FindOrInsert(keys, hashes);
    for (size_t j = 0; j < keys.size(); ++j) {
        EXPECT_EQ(RowOf(found[j]), rows.at(keys[j]));
        EXPECT_FALSE(Inserted(found[j]));
    }
}

TEST_F(RowLayoutKernels, GrowthRewritesEntriesAndKeepsRows) {
    ASSERT_TRUE(RowsInit_(&Table_, 1));
    EXPECT_EQ(Table_.RowTable.Capacity, 1024);
    std::vector<int64_t> first;
    for (int64_t key = 0; key < 1000; ++key) {
        first.push_back(key * 7919);
    }
    const auto firstGroups = FindOrInsert(first);
    for (size_t j = 0; j < first.size(); ++j) {
        StateOf(RowOf(firstGroups[j])) = first[j] + 1;
    }
    for (int64_t chunk = 1; chunk < 20; ++chunk) {
        std::vector<int64_t> keys;
        for (int64_t i = 0; i < 1000; ++i) {
            keys.push_back((chunk * 1000 + i) * 7919);
        }
        FindOrInsert(keys);
    }
    EXPECT_EQ(Table_.Size, 20000);
    EXPECT_GE(Table_.RowTable.Capacity, 2 * Table_.Size);
    EXPECT_EQ(Table_.RowArena.BlockCount, 5000);
    const auto again = FindOrInsert(first);
    for (size_t j = 0; j < first.size(); ++j) {
        EXPECT_EQ(again[j], firstGroups[j] & ~uint64_t{1});
        EXPECT_EQ(StateOf(RowOf(again[j])), first[j] + 1);
    }
    // The arena holds every group once.
    std::set<int64_t> arenaKeys;
    for (const auto* row : ArenaRows()) {
        EXPECT_TRUE(arenaKeys.insert(KeyOf(row)).second);
    }
    ASSERT_EQ(arenaKeys.size(), 20000u);
    for (int64_t i = 0; i < 20000; ++i) {
        EXPECT_TRUE(arenaKeys.contains(i * 7919));
    }
}

TEST_F(RowLayoutKernels, SwissTableMovesItsGroupsInDenseOrder) {
    ASSERT_TRUE(SwissInit_(&Table_, SwissWidth_));
    std::vector<int64_t> keys;
    for (int64_t i = 0; i < 100; ++i) {
        keys.push_back((i * 37) % 101 - 50);
    }
    for (const auto key : keys) {
        int64_t isNew = 0;
        const int64_t slot = SwissUpsert_(&Table_, key, &isNew, Hash_(key));
        ASSERT_GE(slot, 0);
        Table_.AggBuffers[0][slot] = key * 10;
    }
    ASSERT_TRUE(FromSwiss_(&Table_));
    EXPECT_EQ(Table_.Keys, nullptr);
    EXPECT_EQ(Table_.Ctrl, nullptr);
    EXPECT_EQ(Table_.AggBuffers, nullptr);
    EXPECT_NE(Table_.RowTable.Entries, nullptr);
    EXPECT_EQ(Table_.Size, 100);
    EXPECT_EQ(Table_.NumAggs, 1);
    const auto rows = ArenaRows();
    ASSERT_EQ(rows.size(), keys.size());
    for (size_t i = 0; i < keys.size(); ++i) {
        EXPECT_EQ(KeyOf(rows[i]), keys[i]);
        EXPECT_EQ(StateOf(rows[i]), keys[i] * 10);
    }
    const auto groups = FindOrInsert(keys);
    for (size_t i = 0; i < keys.size(); ++i) {
        EXPECT_EQ(RowOf(groups[i]), rows[i]);
        EXPECT_FALSE(Inserted(groups[i]));
    }
    EXPECT_EQ(Table_.Size, 100);
}

TEST_F(RowLayoutKernels, SwissTableAsksToMoveInsteadOfGrowing) {
    ASSERT_TRUE(SwissInit_(&Table_, SwissWidth_));
    Table_.RowSwitchGroups = 2;
    // The table grows before it would cross 7/8 of its slots.
    const int64_t full = SwissWidth_ - SwissWidth_ / 8;
    for (int64_t key = 0; key < full; ++key) {
        int64_t isNew = 0;
        ASSERT_GE(SwissUpsert_(&Table_, key, &isNew, Hash_(key)), 0);
    }
    int64_t isNew = 0;
    EXPECT_GE(SwissUpsert_(&Table_, 0, &isNew, Hash_(0)), 0);
    EXPECT_EQ(SwissUpsert_(&Table_, full, &isNew, Hash_(full)), -2);
    EXPECT_EQ(Table_.Size, full);
    EXPECT_EQ(Table_.Capacity, SwissWidth_);
    // Below its switch, the table grows as before.
    Table_.RowSwitchGroups = full + 1;
    EXPECT_GE(SwissUpsert_(&Table_, full, &isNew, Hash_(full)), 0);
    EXPECT_EQ(Table_.Capacity, 2 * SwissWidth_);
}

// ---- the aggregate in each layout ----

TAggregateSpec Agg(const std::string& name, const std::string& func, const std::string& arg = {}) {
    return {
        .Name = name,
        .Func = func,
        .Arg = arg.empty() ? nullptr : NQumir::MakeIntrusive<TIdentExpr>(NQumir::TLocation{}, arg),
    };
}

// "" for 0, else the decimal index behind a run of 'x' whose length varies
// with the index, so the strings have every length the hash treats differently
// (up to 3, 8 and 16 bytes, and longer) and share long prefixes. Distinct
// indices give distinct strings.
std::string TestString(int64_t index) {
    return index == 0 ? "" : std::string(static_cast<size_t>(index % 23), 'x') + std::to_string(index);
}

// Random numbers, the same in every run.
struct TRandom {
    uint64_t Seed;

    int64_t operator()(int64_t count) {
        Seed = Seed * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<int64_t>(Seed >> 33) % count;
    }
};

// `count` keys from `start` on, each with itself as the value.
TBatch KeysAsValues(int64_t start, int64_t count) {
    return TBatch(I64(Range(start, count)), I64(Range(start, count)));
}

// The instrumentation kernel, compiled once.
std::shared_ptr<TKernelSlot> MeasurementKernel()
{
    static const auto measure =
        TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}).CompileInstrumentation();
    return measure;
}

// The kernels of an aggregate whose table may take the row layout.
NTest::TAggregateKernel CompileWithRows(
    const TStructType& input,
    const std::vector<std::string>& keys,
    const std::vector<TAggregateSpec>& aggs,
    bool hasPrecomputedHash = false)
{
    auto spec = NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), input, keys, aggs);
    spec.AggregateRowLayout = true;
    spec.HasPrecomputedHash[0] = hasPrecomputedHash;
    return NTest::CompileAggregateKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), spec);
}

// The sums of a DECIMAL(18, 0) v over runs of an i32 k.
TGeneratedKernel CompileRunSums() {
    auto& types = TestTypes();
    const auto& input = *types.MakeStruct({
        {"k", types.MakeInteger(TIntegerType::I32)},
        {"v", MakeDecimalType(types, {18, 0})},
    });
    auto spec = NKernel::BuildAggregateKernelSpec(types, TestAnnotation(), input,
        {"k"}, {Agg("s", "sum", "v")});
    return TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()})
        .CompileSumRuns(spec);
}

TEST_F(AggregateTable, RunSumsRespectSelectionAndKeepSeparatedRuns) {
    auto kernel = CompileRunSums();
    // The stage on the kernel ABI, with the widths of the key and the sum as its words.
    NScheduler::TOneToOneConnection batches(3);
    NScheduler::TOneToOneConnection output(3);
    NScheduler::TKernelTask task(
        std::make_shared<NScheduler::TKernelCode>(NScheduler::TKernelCode{
            .Slot = kernel.Slot, .Words = {4, 16}}),
        std::vector{NScheduler::TInputPort{.Connection = &batches}},
        NScheduler::TOutputPort{.Connection = &output});
    TRowSet runs{};

    // The sum of eleven such values does not fit an i64.
    constexpr int64_t value = 999'999'999'999'999'999;
    std::vector<int32_t> keys(11, -2);
    keys.insert(keys.end(), {7, -2, 5, -2});
    std::vector<int64_t> values(11, value);
    values.insert(values.end(), {10, -100, 3, 8});
    TBatch first = TBatch(I32(keys), Dec({18, 0}, values))
        .Select(Each(15, [](int64_t row) -> uint8_t { return row != 11; }));
    ASSERT_TRUE(batches.Push(0, first));
    EXPECT_EQ(task.Execute(), NScheduler::ETaskResult::OK);
    ASSERT_EQ(output.Fetch(0, runs), NScheduler::EFetchResult::OK);
    EXPECT_EQ((Rows<int32_t, __int128>(runs)),
        (TRowsOf<int32_t, __int128>{{-2, static_cast<__int128>(value) * 11 - 100}, {5, 3}, {-2, 8}}));
    Release(&runs);

    TBatch second(I32({-2}), Dec({18, 0}, {-1200}));
    ASSERT_TRUE(batches.Push(0, second));
    batches.Finish(0);
    EXPECT_EQ(task.Execute(), NScheduler::ETaskResult::OK);
    EXPECT_EQ(task.Execute(), NScheduler::ETaskResult::FINISHED);
    ASSERT_EQ(output.Fetch(0, runs), NScheduler::EFetchResult::OK);
    EXPECT_EQ((Rows<int32_t, __int128>(runs)), (TRowsOf<int32_t, __int128>{{-2, -1200}}));
    Release(&runs);
}

// The port contract of #298: the stage keeps no output, so the call without
// input and an empty batch ask for input 0, and a null input ends the stage.
// None of them fills the output.
TEST_F(AggregateTable, RunSumsFollowThePortContract) {
    auto kernel = CompileRunSums();
    TStringArena strings;
    const std::array<int64_t, 2> words{4, 16};
    const TKernelParams params{.Strings = &strings, .Words = words.data()};
    auto* state = kernel.Slot->Call<TKernelCreateFn>(0, &params);
    auto execute = [&](int64_t port, TRowSet* input, TRowSet& output) {
        return kernel.Slot->Call<TKernelExecuteFn>(1, state, port, input, &output);
    };
    TRowSet output{};
    EXPECT_EQ(execute(KernelNoInput, nullptr, output), KernelNeedInput);
    TBatch empty(I32({}), Dec({18, 0}, {}));
    TRowSet emptyRows = empty;
    EXPECT_EQ(execute(0, &emptyRows, output), KernelNeedInput);
    EXPECT_EQ(execute(0, nullptr, output), KernelFinished);
    EXPECT_EQ(output.RowCount, 0);
    EXPECT_EQ(output.Columns, nullptr);
    EXPECT_EQ(output.Private, nullptr);
}

// The groups of a run in the order of their keys.
template <class... T>
struct TRun {
    TRowsOf<T...> Groups;
    bool EndedInRows = false;
};

// Runs the batches through a table that finds itself out of cache from the first row, so that
// every chunk is looked up ahead, while the table grows and new keys repeat inside a chunk.
std::vector<TRowSet> RunLookingAhead(
    TKernelSlot& slot, const std::vector<int64_t>& words, std::vector<TRowSet> batches)
{
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    TStringArena strings;
    const TKernelParams params{.Strings = &strings, .Words = words.data(), .CacheBytes = 0};
    auto* state = slot.Call<TKernelCreateFn>(0, &params);
    TRowSet output = {};
    for (auto& batch : batches) {
        EXPECT_EQ(slot.Call<TKernelExecuteFn>(1, state, int64_t{0}, &batch, &output), KernelNeedInput);
    }
    EXPECT_EQ(slot.Call<TKernelExecuteFn>(
        1, state, int64_t{0}, static_cast<TRowSet*>(nullptr), &output), KernelFinished);
    AdoptKernelOwnedRowSet(output);
    return {output};
}

template <class... T>
TRun<T...> Aggregate(
    const NTest::TAggregateKernel& kernels, const TAggregateTablePlan& plan, std::vector<TBatch>& batches,
    bool lookAhead = false)
{
    TOperatorInstrumentation counters;
    counters.Kernel = MeasurementKernel();
    const auto words = NTest::AggregateWords(kernels, plan);
    auto results = lookAhead
        ? RunLookingAhead(*kernels.Slot, words, Lend(batches))
        : NTest::RunStageKernel(kernels.Slot, words, Lend(batches), &counters);
    EXPECT_EQ(results.size(), 1u);
    return {.Groups = SortedRows<T...>(std::move(results)), .EndedInRows = counters.RowLayout};
}

// Runs the aggregate as a swiss table, as a row table, and as a swiss table
// that moves to rows after a few groups or looks its rows up ahead, and checks
// that all give the swiss table's groups, which it returns.
template <class... T>
TRowsOf<T...> CheckLayoutsAgree(
    const TStructType& input,
    const std::vector<std::string>& keys,
    const std::vector<TAggregateSpec>& aggs,
    std::vector<TBatch>& batches)
{
    const auto kernels = CompileWithRows(input, keys, aggs);
    EXPECT_GT(kernels.RowBytes, 0);
    const auto swiss = Aggregate<T...>(kernels, {}, batches);
    EXPECT_FALSE(swiss.EndedInRows);
    const auto rows = Aggregate<T...>(kernels, {.Layout = EAggregateTableLayout::Row}, batches);
    EXPECT_TRUE(rows.EndedInRows);
    EXPECT_EQ(rows.Groups, swiss.Groups) << "row layout";
    for (const int64_t switchGroups : {1, 13, 200}) {
        const auto moved = Aggregate<T...>(kernels, {.RowSwitchGroups = switchGroups}, batches);
        EXPECT_EQ(moved.EndedInRows, std::ssize(swiss.Groups) >= switchGroups);
        EXPECT_EQ(moved.Groups, swiss.Groups) << "switch at " << switchGroups;
    }
    // Behind a shuffle that sends no hashes, the rows are folded with those of the look-ahead.
    const auto shuffled = CompileWithRows(input, keys, aggs, /*hasPrecomputedHash=*/true);
    for (const auto* ahead : {&kernels, &shuffled}) {
        for (const int64_t switchGroups : {0, 13, 200}) {
            const auto run = Aggregate<T...>(
                *ahead, {.RowSwitchGroups = switchGroups}, batches, /*lookAhead=*/true);
            EXPECT_EQ(run.Groups, swiss.Groups) << "looking ahead, switch at " << switchGroups;
        }
    }
    return swiss.Groups;
}

TEST_F(AggregateTable, EveryFixedWidthStateAgreesAcrossLayouts) {
    constexpr int64_t Count = 700;
    TRandom random{12345};
    std::vector<TBatch> batches;
    for (int b = 0; b < 12; ++b) {
        const auto x = Each(Count, [&](int64_t) { return random(2000) - 1000; });
        auto of = [&](auto f) {
            return Each(Count, [&](int64_t row) { return f(x[row]); });
        };
        // A fifth of the rows.
        auto some = [&] {
            auto rows = Range(0, Count);
            std::erase_if(rows, [&](int64_t) { return random(5) != 0; });
            return rows;
        };
        batches.push_back(TBatch(
            I64(Each(Count, [&](int64_t) { return random(2500) - 1000; })),
            I64(x).Null(some()),
            I32(of([](int64_t v) { return static_cast<int32_t>(v * 3); })),
            F64(of([](int64_t v) { return v * 0.125; })).Null(some()),
            F64(of([](int64_t v) { return v * 0.5 - 0.25; })),
            Dec({28, 2}, of([](int64_t v) { return static_cast<__int128>(v) << 70; })).Null(some()),
            Dec({18, 0}, of([](int64_t v) { return v * 1000003; })),
            Bits(of([](int64_t v) { return v % 3 == 0; })).Null(some()))
            .Select(Each(Count, [&](int64_t) -> uint8_t { return random(7) != 0; })));
    }
    const std::vector<TAggregateSpec> aggs = {
        Agg("c", "count"), Agg("cv", "count", "v"),
        Agg("sv", "sum", "v"), Agg("nv", "min", "v"), Agg("xv", "max", "v"),
        Agg("sw", "sum", "w"), Agg("nw", "min", "w"), Agg("xw", "max", "w"),
        Agg("sf", "sum", "f"), Agg("nf", "min", "f"), Agg("xf", "max", "f"),
        Agg("sg", "sum", "g"), Agg("ng", "min", "g"), Agg("xg", "max", "g"),
        Agg("sd", "sum", "d"), Agg("nd", "min", "d"), Agg("xd", "max", "d"),
        Agg("se", "sum", "e"), Agg("ne", "min", "e"), Agg("xe", "max", "e"),
        Agg("nb", "min", "b"), Agg("xb", "max", "b"),
    };
    // Doubles are compared by their bits: both layouts add a group's values in the same order.
    using I = int64_t;
    using W = __int128;
    const auto groups = CheckLayoutsAgree<I, I, I, I, I, I, I, I, I, I, I, I, I, I, I, W, W, W, W, I, I, bool, bool>(
        batches[0].Type({"k", "v", "w", "f", "g", "d", "e", "b"}), {"k"}, aggs, batches);
    EXPECT_GT(groups.size(), 2000u);
}

TEST_F(AggregateTable, CompositeAndNullKeysAgreeAcrossLayouts) {
    std::vector<TBatch> batches;
    for (int b = 0; b < 6; ++b) {
        const auto rows = Range(b * 900, 900);
        auto of = [&](auto f) {
            return Each(900, [&](int64_t row) { return f(rows[row]); });
        };
        auto multiples = [&](int64_t step) {
            auto nulls = Range(0, 900);
            std::erase_if(nulls, [&](int64_t row) { return rows[row] % step != 0; });
            return nulls;
        };
        // The decimal key comes first: after a nullable flag or a narrower key it
        // is misplaced in the key struct (#163). A NULL key carries a payload that
        // must not split its group, and 0 is a group of its own. +0.0 and -0.0 are
        // one group.
        batches.push_back(TBatch(
            Dec({20, 0}, of([](int64_t i) { return static_cast<__int128>(i % 3) << 66; })),
            I64(of([](int64_t i) { return i % 4; })).Null(multiples(11)),
            I32(of([](int64_t i) { return static_cast<int32_t>(i % 6); })),
            F64(of([](int64_t i) { return i % 10 == 5 ? -0.0 : (i % 5) * 1.5; })),
            Bits(of([](int64_t i) { return i % 2 == 1; })).Null(multiples(13)),
            I64(rows)));
    }
    const auto& input = batches[0].Type({"d", "a", "b", "f", "t", "v"});
    const std::vector<std::string> keys = {"d", "a", "b", "f", "t"};
    // f is compared by its bits.
    const auto groups = CheckLayoutsAgree<__int128, int64_t, int32_t, int64_t, bool, int64_t, int64_t>(
        input, keys, {Agg("c", "count"), Agg("s", "sum", "v")}, batches);
    // 60 keys without a NULL, 30 with a NULL a, 60 with a NULL t and 30 with both.
    EXPECT_EQ(groups.size(), 180u);
    const auto distinct = CheckLayoutsAgree<__int128, int64_t, int32_t, int64_t, bool>(input, keys, {}, batches);
    EXPECT_EQ(distinct.size(), 180u);
}

TEST_F(AggregateTable, MovesToRowsInsideABatch) {
    // One batch of 10,000 rows: more selected rows than one find-or-insert
    // chunk, and a switch long before its end.
    const auto keys = Each(10000, [](int64_t r) { return (r * 7919) % 6007; });
    const auto values = Each(10000, [](int64_t r) { return (r * 31) % 1000 - 500; });
    const auto selection = Each(10000, [](int64_t r) -> uint8_t { return r % 9 != 4; });
    std::vector<TBatch> batches = {TBatch(I64(keys), I64(values)).Select(selection)};
    std::map<int64_t, std::array<int64_t, 4>> states;
    for (size_t r = 0; r < keys.size(); ++r) {
        if (!selection[r]) {
            continue;
        }
        const auto value = values[r];
        auto& state = states.try_emplace(keys[r], std::array<int64_t, 4>{0, 0, value, value}).first->second;
        ++state[0];
        state[1] += value;
        state[2] = std::min(state[2], value);
        state[3] = std::max(state[3], value);
    }
    TRowsOf<int64_t, int64_t, int64_t, int64_t, int64_t> expected;
    for (const auto& [key, state] : states) {
        expected.push_back({key, state[0], state[1], state[2], state[3]});
    }
    const auto kernels = CompileWithRows(batches[0].Type({"k", "v"}), {"k"}, {
        Agg("c", "count"), Agg("s", "sum", "v"), Agg("n", "min", "v"), Agg("x", "max", "v"),
    });
    for (const TAggregateTablePlan plan : {
             TAggregateTablePlan{},
             TAggregateTablePlan{.Layout = EAggregateTableLayout::Row},
             TAggregateTablePlan{.RowSwitchGroups = 100},
         })
    {
        const auto run = Aggregate<int64_t, int64_t, int64_t, int64_t, int64_t>(kernels, plan, batches);
        EXPECT_EQ(run.EndedInRows,
            plan.Layout == EAggregateTableLayout::Row || plan.RowSwitchGroups != 0);
        EXPECT_EQ(run.Groups, expected);
    }
}

TEST_F(AggregateTable, RowLayoutAlignsKeysThatHoldADecimal) {
    auto i64 = TestTypes().MakeInteger();
    auto i32 = TestTypes().MakeInteger(TIntegerType::I32);
    const auto& input = *TestTypes().MakeStruct({
        {"d", MakeDecimalType(TestTypes(), {20, 0})},
        {"b", i32},
        {"k", i64},
    });
    const auto states = NKernel::BuildAggReducerLayout(
        {"count", "sum"}, {NKernel::TAggArg{}, NKernel::TAggArg{.ColumnIndex = 2}});
    // LLVM loads an i128 key field with instructions that need 16-byte
    // alignment on x86-64, so the key's offset in the row, the row stride and
    // the stride of the scratch keys are multiples of 16.
    for (const std::vector<std::string>& keys : std::vector<std::vector<std::string>>{
             {"d"}, {"d", "b"}, {"d", "b", "k"}})
    {
        const auto key = NKernel::BuildAggregateKeyDescriptor(TestTypes(), input, keys);
        const auto rows = NKernel::BuildAggRowLayout(key, states);
        ASSERT_TRUE(rows);
        EXPECT_EQ(rows->KeyAlignment, 16);
        EXPECT_EQ(rows->KeyOffset % 16, 0);
        EXPECT_EQ(rows->KeyStride % 16, 0);
        EXPECT_EQ(rows->RowBytes % 16, 0);
        EXPECT_GE(rows->KeyStride, static_cast<int64_t>(key.Size));
        EXPECT_EQ(rows->StateOffset, rows->KeyOffset + rows->KeyStride);
        EXPECT_GE(rows->RowBytes, rows->StateOffset + 16);
    }
    const auto narrow = NKernel::BuildAggRowLayout(
        NKernel::BuildAggregateKeyDescriptor(TestTypes(), input, {"k", "b"}), states);
    ASSERT_TRUE(narrow);
    EXPECT_EQ(narrow->KeyOffset, 8);
    EXPECT_EQ(narrow->KeyStride, 16);
    EXPECT_EQ(narrow->RowBytes, 40);
}

TEST_F(AggregateTable, RowLayoutReportsItsMemory) {
    auto i64 = TestTypes().MakeInteger();
    const auto& input = *TestTypes().MakeStruct({{"k", i64}, {"v", i64}});
    const auto kernels = CompileWithRows(input, {"k"}, {Agg("c", "count"), Agg("s", "sum", "v")});
    // A hash word, the key and two state words.
    EXPECT_EQ(kernels.RowBytes, 32);
    EXPECT_EQ(kernels.StateWords, 2u);
    TOperatorInstrumentation counters;
    counters.Kernel = MeasurementKernel();
    auto batch = KeysAsValues(0, 3000);
    auto results = NTest::RunStageKernel(kernels.Slot,
        NTest::AggregateWords(kernels, {.Layout = EAggregateTableLayout::Row}),
        {batch}, &counters);
    EXPECT_TRUE(counters.RowLayout);
    EXPECT_EQ(counters.Groups, 3000u);
    // Entries for 3000 groups at most half full.
    EXPECT_EQ(counters.HashCapacity, 8192u);
    // The entries and one arena block of 16,384 rows.
    EXPECT_GE(counters.HashMemoryPeakBytes, 8192u * 8 + 16384u * 32);
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0].RowCount, 3000);
    Release(&results[0]);
}

// The top-level functions of the aggregate program, with or without a row layout.
std::set<std::string> ProgramFunctions(
    const TStructType& input,
    const std::vector<std::string>& keys,
    const std::optional<NKernel::TAggRowLayout>& rows)
{
    const auto key = NKernel::BuildAggregateKeyDescriptor(TestTypes(), input, keys);
    const auto layout = NKernel::BuildAggReducerLayout(
        {"count", "sum"}, {NKernel::TAggArg{}, NKernel::TAggArg{.ColumnIndex = 1}});
    auto named = [](const char* name) { return TestTypes().MakeNamed(name, nullptr); };
    NKernel::TQueryModules modules(TestTypes(), TestModuleBase());
    auto program = NKernel::BuildGenericAggregateFusedProgramAst(modules,
        input, key, layout, named("TColumn"), named("TRowSet"), named("HashTable"),
        false, {}, rows);
    EXPECT_TRUE(program) << program.error().ToString();
    std::set<std::string> names;
    if (program) {
        for (const auto& stmt : TMaybeNode<TBlockExpr>(*program).Cast()->Stmts) {
            if (auto fun = TMaybeNode<TFunDecl>(stmt)) {
                names.insert(fun.Cast()->Name);
            }
        }
    }
    return names;
}

TEST_F(AggregateTable, RowLayoutNeedsTheSpecFlag) {
    auto i64 = TestTypes().MakeInteger();
    const auto& input = *TestTypes().MakeStruct({{"k", i64}, {"v", i64}});
    const std::vector<TAggregateSpec> aggs = {Agg("c", "count"), Agg("s", "sum", "v")};
    auto spec = NKernel::BuildAggregateKernelSpec(TestTypes(), TestAnnotation(), input, {"k"}, aggs);
    ASSERT_FALSE(spec.AggregateRowLayout);
    const auto swiss = NTest::CompileAggregateKernel(TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()}), spec);
    EXPECT_EQ(swiss.RowBytes, 0);
    EXPECT_EQ(CompileWithRows(input, {"k"}, aggs).RowBytes, 32);

    // Without the flag, the program is the swiss table's alone.
    const auto rows = NKernel::BuildAggRowLayout(
        NKernel::BuildAggregateKeyDescriptor(TestTypes(), input, {"k"}),
        NKernel::BuildAggReducerLayout(
            {"count", "sum"}, {NKernel::TAggArg{}, NKernel::TAggArg{.ColumnIndex = 1}}));
    ASSERT_TRUE(rows);
    const auto swissFunctions = ProgramFunctions(input, {"k"}, std::nullopt);
    const auto rowFunctions = ProgramFunctions(input, {"k"}, rows);
    for (const char* name : {"agg_rows_update", "agr_destroy", "agr_from_swiss", "rt_init"}) {
        EXPECT_FALSE(swissFunctions.contains(name)) << name;
        EXPECT_TRUE(rowFunctions.contains(name)) << name;
    }
    EXPECT_TRUE(swissFunctions.contains("aggregate_dispatch"));

    // A table that starts in rows fails on its kernel.
    EXPECT_THROW(NTest::RunStageKernel(swiss.Slot,
        NTest::AggregateWords(swiss, {.Layout = EAggregateTableLayout::Row}), {}),
        std::logic_error);
}

// A string key is a 16-byte handle in the row (pointer and size), whose bytes
// the owned arena holds in both layouts.
TEST_F(AggregateTable, StringKeysAgreeAcrossLayouts) {
    constexpr int64_t Count = 700;
    // More groups than one find-or-insert chunk and than the smallest entry
    // table, so the chunks and the growth see keys of every length; the
    // empty string is a group of its own.
    TRandom random{777};
    std::vector<TBatch> batches;
    std::set<int64_t> expected;
    for (int b = 0; b < 12; ++b) {
        const auto keys = Each(Count, [&](int64_t) { return random(2500); });
        const auto selection = Each(Count, [&](int64_t) -> uint8_t { return random(9) != 0; });
        batches.push_back(TBatch(
            Str(Each(Count, [&](int64_t row) { return TestString(keys[row]); })),
            I64(Each(Count, [&](int64_t) { return random(1000) - 500; })))
            .Select(selection));
        for (int64_t row = 0; row < Count; ++row) {
            if (selection[row]) {
                expected.insert(keys[row]);
            }
        }
    }
    const auto& input = batches[0].Type({"s", "v"});
    EXPECT_EQ(CompileWithRows(input, {"s"}, {Agg("c", "count")}).RowBytes, 32);
    const auto groups = CheckLayoutsAgree<std::string, int64_t, int64_t, int64_t, int64_t>(input, {"s"},
        {Agg("c", "count"), Agg("sv", "sum", "v"), Agg("nv", "min", "v"), Agg("xv", "max", "v")}, batches);
    EXPECT_EQ(groups.size(), expected.size());
    EXPECT_EQ(std::get<0>(groups.front()), "");
}

TEST_F(AggregateTable, CompositeAndNullStringKeysAgreeAcrossLayouts) {
    std::vector<TBatch> batches;
    for (int b = 0; b < 6; ++b) {
        const auto rows = Range(b * 900, 900);
        auto nulls = Range(0, 900);
        std::erase_if(nulls, [&](int64_t row) { return rows[row] % 7 != 0; });
        // A NULL string carries a payload that must not split its group;
        // "" (index 0) and a 20-byte string are groups next to it.
        batches.push_back(TBatch(
            I64(Each(900, [&](int64_t row) { return rows[row] % 5; })),
            Str(Each(900, [&](int64_t row) {
                return TestString(rows[row] % 3 == 0 ? 0 : 20 + rows[row] % 4);
            })).Null(nulls),
            Str(Each(900, [&](int64_t row) { return TestString(rows[row] % 11); })),
            I64(rows)));
    }
    const auto groups = CheckLayoutsAgree<int64_t, std::string, std::string, int64_t, int64_t>(
        batches[0].Type({"k", "s", "t", "v"}), {"k", "s", "t"}, {Agg("c", "count"), Agg("sv", "sum", "v")}, batches);
    // 5 values of k, 5 of s and its NULL, 11 of t.
    EXPECT_EQ(groups.size(), 330u);
    EXPECT_EQ(std::ranges::count_if(groups, [](const auto& row) { return !std::get<1>(row); }), 55);
}

// A string reducer keeps the swiss table.
TEST_F(AggregateTable, StringReducersKeepTheSwissTable) {
    auto i64 = TestTypes().MakeInteger();
    const auto& numbers = *TestTypes().MakeStruct({{"k", i64}, {"s", TestTypes().Make<TStringType>()}});
    EXPECT_EQ(CompileWithRows(numbers, {"k"}, {Agg("m", "min", "s")}).RowBytes, 0);
}

// The move sizes its entries for the groups the caller expects when that is
// more than twice the groups it moves, so that they need not grow again.
TEST_F(AggregateTable, ExpectRowGroupsSizesTheEntriesOfTheMove) {
    auto i64 = TestTypes().MakeInteger();
    const auto& input = *TestTypes().MakeStruct({{"k", i64}, {"v", i64}});
    const auto kernels = CompileWithRows(input, {"k"}, {Agg("c", "count"), Agg("s", "sum", "v")});
    // The swiss table of 512 slots must grow at 448 groups and moves then.
    // Entries for 896 groups are 2048, for 500 groups 1024.
    struct TCase {
        int64_t ExpectedGroups;
        // Entries after the move and after 3000 groups.
        int64_t MovedCapacity;
        int64_t FinalCapacity;
    };
    for (const auto& [expected, moved, final] : {
             TCase{0, 2048, 8192},
             TCase{500, 2048, 8192},
             TCase{50000, 131072, 131072},
         })
    {
        TOperatorInstrumentation counters;
        counters.Kernel = MeasurementKernel();
        NTest::TStageKernelRun run(kernels.Slot, NTest::AggregateWords(kernels, {
            .InitialCapacity = 512, .RowSwitchGroups = 100, .RowExpectedGroups = expected}), &counters);
        auto first = KeysAsValues(0, 600);
        run.Add(first);
        ASSERT_TRUE(counters.RowLayout) << expected;
        EXPECT_EQ(counters.HashCapacity, static_cast<uint64_t>(moved)) << expected;
        auto second = KeysAsValues(600, 2400);
        run.Add(second);
        EXPECT_EQ(counters.Groups, 3000u);
        EXPECT_EQ(counters.HashCapacity, static_cast<uint64_t>(final)) << expected;
        auto results = run.Finish();
        ASSERT_EQ(results.size(), 1u);
        EXPECT_EQ(results[0].RowCount, 3000);
        Release(&results[0]);
    }
}

// ---- the choice of the layout ----

TEST_F(AggregateTable, PlanFollowsTheSettingAndTheEstimate) {
    TAggregateKernelMeta rows{.StateWords = 4, .RowBytes = 56};
    TAggregateKernelMeta swissOnly{.StateWords = 4};
    const int64_t minGroups = AggregateRowLayoutMinGroups(56, 4);
    ASSERT_GT(minGroups, 1);
    const TAggregateTaskEstimate small{.InitialCapacity = 64, .Groups = 40};
    const TAggregateTaskEstimate large{
        .InitialCapacity = 1 << 20, .Groups = static_cast<uint64_t>(4 * minGroups)};
    const TAggregateTaskEstimate unknown{};
    using enum NScheduler::EAggregateTableKind;

    for (const auto& estimate : {small, large, unknown}) {
        for (const auto kind : {Auto, Swiss, Row}) {
            const auto plan = PlanAggregateTable(estimate, swissOnly, kind);
            EXPECT_EQ(plan.Layout, EAggregateTableLayout::Swiss);
            EXPECT_EQ(plan.RowSwitchGroups, 0);
            EXPECT_EQ(plan.RowExpectedGroups, 0);
            EXPECT_EQ(plan.InitialCapacity, estimate.InitialCapacity);
        }
        const auto swiss = PlanAggregateTable(estimate, rows, Swiss);
        EXPECT_EQ(swiss.Layout, EAggregateTableLayout::Swiss);
        EXPECT_EQ(swiss.RowSwitchGroups, 0);
        EXPECT_EQ(swiss.RowExpectedGroups, 0);
        EXPECT_EQ(swiss.InitialCapacity, estimate.InitialCapacity);
        const auto row = PlanAggregateTable(estimate, rows, Row);
        EXPECT_EQ(row.Layout, EAggregateTableLayout::Row);
        EXPECT_EQ(row.InitialCapacity, estimate.InitialCapacity);
        // Under Auto every task starts swiss and moves at the same bound.
        const auto automatic = PlanAggregateTable(estimate, rows, Auto);
        EXPECT_EQ(automatic.Layout, EAggregateTableLayout::Swiss);
        EXPECT_EQ(automatic.RowSwitchGroups, minGroups);
    }
    // A row table has entries for the estimated groups, as many as the swiss
    // table's capacity holds at most.
    EXPECT_EQ(PlanAggregateTable(small, rows, Row).InitialGroups, 40);
    EXPECT_EQ(PlanAggregateTable(unknown, rows, Row).InitialGroups, 0);
    const TAggregateTaskEstimate capped{.InitialCapacity = 1024, .Groups = 1u << 30};
    EXPECT_EQ(PlanAggregateTable(capped, rows, Row).InitialGroups, 896);
}

TEST_F(AggregateTable, MoreStateWordsMoveToRowsEarlier) {
    for (const int64_t rowBytes : {24, 56, 120}) {
        for (size_t states = 1; states < 8; ++states) {
            EXPECT_GE(AggregateRowLayoutMinGroups(rowBytes, states),
                AggregateRowLayoutMinGroups(rowBytes, states + 1));
        }
    }
}

// An estimate cannot start a task in rows: the swiss slots stop where the
// table must grow, and so move, at the bound. An overestimate then costs
// nothing until the table really holds that many groups.
TEST_F(AggregateTable, OverestimateStartsSwiss) {
    const TAggregateKernelMeta rows{.StateWords = 4, .RowBytes = 56};
    const int64_t minGroups = AggregateRowLayoutMinGroups(56, 4);
    using enum NScheduler::EAggregateTableKind;
    const auto plan = PlanAggregateTable({
        .InitialCapacity = 1 << 22,
        .Groups = static_cast<uint64_t>(100 * minGroups),
    }, rows, Auto);
    EXPECT_EQ(plan.Layout, EAggregateTableLayout::Swiss);
    EXPECT_EQ(plan.RowSwitchGroups, minGroups);
    // The fewest slots whose 7/8 hold the bound.
    const int64_t capacity = plan.InitialCapacity;
    EXPECT_TRUE(std::has_single_bit(static_cast<uint64_t>(capacity)));
    EXPECT_GE(capacity - capacity / 8, minGroups);
    EXPECT_LT(capacity / 2 - capacity / 16, minGroups);
    // A smaller estimate keeps its smaller table.
    const auto small = PlanAggregateTable({.InitialCapacity = 64, .Groups = 40}, rows, Auto);
    EXPECT_EQ(small.InitialCapacity, 64);
    EXPECT_EQ(small.RowSwitchGroups, minGroups);
}

// The move sizes the row entries for the task's estimated groups, capped as
// the swiss slots are and by the task's input rows.
TEST_F(AggregateTable, MoveIsSizedFromTheEstimate) {
    auto i64 = TestTypes().MakeInteger();
    const auto& input = *TestTypes().MakeStruct({{"k", i64}, {"v", i64}});
    const auto kernels = CompileWithRows(input, {"k"}, {Agg("c", "count"), Agg("s", "sum", "v")});
    using enum NScheduler::EAggregateTableKind;
    auto autoPlan = [&](const TAggregateTaskEstimate& estimate) {
        return PlanAggregateTable(estimate, kernels, Auto);
    };
    EXPECT_EQ(autoPlan({.InitialCapacity = 1 << 20, .Groups = 300000}).RowExpectedGroups, 300000);
    EXPECT_EQ(autoPlan({.InitialCapacity = 1 << 20}).RowExpectedGroups, 0);
    // The groups the slots of the byte budget hold.
    EXPECT_EQ(autoPlan({.InitialCapacity = 1 << 16, .Groups = 1u << 30}).RowExpectedGroups, 57344);

    // 300,000 groups in batches of 16,384 rows; the swiss table of the plan
    // moves at the start of the eighth batch, with 114,688 groups.
    constexpr int64_t Groups = 300000;
    constexpr int64_t BatchRows = 16384;
    std::vector<TBatch> batches;
    for (int64_t begin = 0; begin < Groups; begin += BatchRows) {
        const auto keys = Each(std::min(BatchRows, Groups - begin), [&](int64_t i) {
            return static_cast<int64_t>(static_cast<uint64_t>(begin + i) * 0x5851f42d4c957f2dull);
        });
        batches.push_back(TBatch(I64(keys), I64(keys)));
    }
    // The entries right after the move.
    auto movedCapacity = [&](const TAggregateTablePlan& plan) -> uint64_t {
        TOperatorInstrumentation counters;
        counters.Kernel = MeasurementKernel();
        NTest::TStageKernelRun run(
            kernels.Slot, NTest::AggregateWords(kernels, plan), &counters);
        uint64_t moved = 0;
        for (auto& batch : batches) {
            run.Add(batch);
            if (counters.RowLayout && moved == 0) {
                moved = counters.HashCapacity;
            }
        }
        auto results = run.Finish();
        EXPECT_EQ(results.size(), 1u);
        EXPECT_EQ(results.at(0).RowCount, Groups);
        Release(&results.at(0));
        return moved;
    };
    const auto exact = autoPlan({.InitialCapacity = 1 << 20, .Groups = Groups});
    ASSERT_EQ(exact.InitialCapacity - exact.InitialCapacity / 8, 114688);
    // Entries for 300,000 groups at most half full.
    EXPECT_EQ(movedCapacity(exact), 1u << 20);
    // A tenfold overestimate (#342) with slots that the byte budget capped
    // at 2^19: entries for the 458,752 groups those slots hold.
    EXPECT_EQ(movedCapacity(autoPlan({.InitialCapacity = 1 << 19, .Groups = 10 * Groups})), 1u << 20);
    // Without an estimate, for twice the moved groups.
    EXPECT_EQ(movedCapacity(autoPlan({})), 1u << 19);
}

// A grouping without aggregates has no state words, so the row layout saves
// no reads: auto keeps its table swiss, as sized on master, and row still
// forces it into rows.
TEST_F(AggregateTable, KeyOnlyAggregatesStaySwissUnderAuto) {
    auto i64 = TestTypes().MakeInteger();
    const auto& input = *TestTypes().MakeStruct({{"k", i64}});
    const auto kernels = CompileWithRows(input, {"k"}, {});
    ASSERT_EQ(kernels.StateWords, 0u);
    ASSERT_EQ(kernels.RowBytes, 16);
    using enum NScheduler::EAggregateTableKind;
    const TAggregateTaskEstimate estimate{.InitialCapacity = 1 << 22, .Groups = 1u << 22};
    const auto automatic = PlanAggregateTable(estimate, kernels, Auto);
    EXPECT_EQ(automatic.Layout, EAggregateTableLayout::Swiss);
    EXPECT_EQ(automatic.InitialCapacity, 1 << 22);
    EXPECT_EQ(automatic.RowSwitchGroups, 0);
    EXPECT_EQ(automatic.RowExpectedGroups, 0);
    const auto rows = PlanAggregateTable({.InitialCapacity = 64, .Groups = 40}, kernels, Row);
    EXPECT_EQ(rows.Layout, EAggregateTableLayout::Row);
    EXPECT_EQ(rows.InitialGroups, 40);

    std::vector<TBatch> batches = {TBatch(I64(Each(5000, [](int64_t r) { return (r * 7919) % 3001; })))};
    const auto swiss = Aggregate<int64_t>(kernels, PlanAggregateTable({}, kernels, Auto), batches);
    EXPECT_FALSE(swiss.EndedInRows);
    EXPECT_EQ(swiss.Groups.size(), 3001u);
    const auto forced = Aggregate<int64_t>(kernels, rows, batches);
    EXPECT_TRUE(forced.EndedInRows);
    EXPECT_EQ(forced.Groups, swiss.Groups);
}

// The instrumentation counts the rehashes of the swiss table, the move once,
// and each growth of the row entries after it, as the kernels counted them in
// the table.
TEST_F(AggregateTable, InstrumentationCountsTheMoveOnce) {
    auto i64 = TestTypes().MakeInteger();
    const auto& input = *TestTypes().MakeStruct({{"k", i64}, {"v", i64}});
    const auto kernels = CompileWithRows(input, {"k"}, {Agg("c", "count"), Agg("s", "sum", "v")});
    TOperatorInstrumentation counters;
    counters.Kernel = MeasurementKernel();
    // 64 slots, at least a swiss group on every target, so the table doubles
    // once and moves at 128 slots, with 112 groups, to entries for 224 groups.
    NTest::TStageKernelRun run(kernels.Slot,
        NTest::AggregateWords(kernels, {.InitialCapacity = 64, .RowSwitchGroups = 100}),
        &counters);
    auto first = KeysAsValues(0, 600);
    run.Add(first);
    ASSERT_TRUE(counters.RowLayout);
    // The doubling, the move, then one growth for the 600 groups the chunk may reach.
    EXPECT_EQ(counters.HashCapacity, 2048u);
    EXPECT_EQ(counters.HashGrowthEvents, 3u);
    EXPECT_EQ(counters.Rehashes, counters.HashGrowthEvents);
    auto second = KeysAsValues(600, 2400);
    run.Add(second);
    // One growth for the batch's first chunk of 2,048 rows; the rest fits.
    EXPECT_EQ(counters.HashCapacity, 8192u);
    EXPECT_EQ(counters.HashGrowthEvents, 4u);
    EXPECT_EQ(counters.Rehashes, counters.HashGrowthEvents);
    EXPECT_EQ(counters.Groups, 3000u);
    for (auto& result : run.Finish()) {
        Release(&result);
    }
}

// ---- the measurement behind AggregateRowLayoutMinGroups ----

// The update cost of the two layouts by groups per task and state words, for
// tasks that run alone or side by side. Not run by ctest:
//   build/test/test_aggregate_table --gtest_also_run_disabled_tests \
//     --gtest_filter='*LayoutMicrobenchmark*'
// --bench-tasks=N runs N independent tasks at once (default 1), and
// --bench-max-groups=N stops at N groups per task (default 16 Mi). The
// columns:
// - sw_grow, row_grow: a swiss and a row table that start small and grow;
// - sw_pre, row_pre: both sized for the groups up front;
// - auto: the plan of EAggregateTableKind::Auto with the exact estimate,
//   which starts swiss and moves to rows at AggregateRowLayoutMinGroups;
// - x: the ratio of the swiss time to the other;
// - fin: finalization per group, B: table bytes per group.
TEST_F(AggregateTable, DISABLED_LayoutMicrobenchmark) {
#ifndef NDEBUG
    GTEST_SKIP() << "the microbenchmark measures a Release build";
#endif
    const size_t tasks = BenchTasks;
    const int64_t maxGroups = BenchMaxGroups;
    constexpr int64_t BatchRows = 16384;
    auto i64 = TestTypes().MakeInteger();
    auto i32 = TestTypes().MakeInteger(TIntegerType::I32);
    const auto& input = *TestTypes().MakeStruct({{"k", i64}, {"j", i32}, {"v", i64}, {"w", i64}});
    const std::map<int, std::vector<TAggregateSpec>> aggregates = {
        {1, {Agg("c", "count")}},
        {2, {Agg("c", "count"), Agg("s", "sum", "v")}},
        {4, {Agg("c", "count"), Agg("s", "sum", "v"), Agg("n", "min", "v"), Agg("x", "max", "v")}},
        {8, {Agg("c", "count"), Agg("s", "sum", "v"), Agg("n", "min", "v"), Agg("x", "max", "v"),
             Agg("cw", "count", "w"), Agg("sw", "sum", "w"), Agg("nw", "min", "w"),
             Agg("xw", "max", "w")}},
    };
    std::cout << "tasks=" << tasks << " batch_rows=" << BatchRows << "\n";
    std::cout << "  key st   groups     rows rowB  sw_grow row_grow     x   sw_pre  row_pre     x"
                 "     auto     x  sw_fin row_fin   sw_B  row_B\n";
    struct TTask {
        std::vector<int64_t> Keys;
        std::vector<int32_t> Pairs;
        std::vector<int64_t> Values;
    };
    for (const bool pair : {false, true}) {
        for (const auto& [states, aggs] : aggregates) {
            std::vector<std::string> keys = {"k"};
            if (pair) {
                keys.push_back("j");
            }
            const auto kernels = CompileWithRows(input, keys, aggs);
            for (int64_t groups = 1024; groups <= maxGroups; groups *= 2) {
                const int64_t rows = std::max<int64_t>(4 * groups, int64_t{1} << 22);
                std::vector<TTask> data(tasks);
                for (size_t t = 0; t < tasks; ++t) {
                    uint64_t seed = 0x9e3779b97f4a7c15ull * (t + 1) + static_cast<uint64_t>(groups);
                    auto next = [&] {
                        seed ^= seed << 13;
                        seed ^= seed >> 7;
                        seed ^= seed << 17;
                        return seed;
                    };
                    data[t].Keys.resize(rows);
                    data[t].Pairs.resize(rows);
                    data[t].Values.resize(rows);
                    for (int64_t r = 0; r < rows; ++r) {
                        // Distinct groups, spread over the i64 range.
                        const auto group = static_cast<int64_t>(next() % static_cast<uint64_t>(groups));
                        data[t].Keys[r] = static_cast<int64_t>(
                            static_cast<uint64_t>(group) * 0x5851f42d4c957f2dull);
                        data[t].Pairs[r] = static_cast<int32_t>(group % 1000);
                        data[t].Values[r] = static_cast<int64_t>(next() % 1000);
                    }
                }
                struct TResult {
                    double UpdateNs = 0;
                    double FinishNs = 0;
                    double Bytes = 0;
                };
                auto runTask = [&](const TTask& task, const TAggregateTablePlan& plan) {
                    TOperatorInstrumentation counters;
                    counters.Kernel = MeasurementKernel();
                    NTest::TStageKernelRun stage(
                        kernels.Slot, NTest::AggregateWords(kernels, plan), &counters);
                    std::array<TColumn, 4> columns{};
                    const auto start = std::chrono::steady_clock::now();
                    for (int64_t begin = 0; begin < rows; begin += BatchRows) {
                        columns[0].Data = reinterpret_cast<char*>(
                            const_cast<int64_t*>(task.Keys.data() + begin));
                        columns[1].Data = reinterpret_cast<char*>(
                            const_cast<int32_t*>(task.Pairs.data() + begin));
                        columns[2].Data = reinterpret_cast<char*>(
                            const_cast<int64_t*>(task.Values.data() + begin));
                        columns[3].Data = columns[2].Data;
                        TRowSet batch{
                            .ColumnCount = 4,
                            .RowCount = std::min(BatchRows, rows - begin),
                            .Columns = columns.data(),
                            .RefCount = 1,
                        };
                        stage.Add(batch);
                    }
                    const auto updated = std::chrono::steady_clock::now();
                    auto outputs = stage.Finish();
                    const auto finished = std::chrono::steady_clock::now();
                    const auto groupsOut = outputs.at(0).RowCount;
                    Release(&outputs.at(0));
                    return TResult{
                        .UpdateNs = std::chrono::duration<double, std::nano>(updated - start).count() / rows,
                        .FinishNs = std::chrono::duration<double, std::nano>(finished - updated).count()
                            / static_cast<double>(std::max<int64_t>(groupsOut, 1)),
                        .Bytes = static_cast<double>(counters.HashMemoryPeakBytes)
                            / static_cast<double>(std::max<int64_t>(groupsOut, 1)),
                    };
                };
                // The median task of the better of two runs, as one task of a
                // query among its neighbours.
                auto run = [&](const TAggregateTablePlan& plan) {
                    TResult best{.UpdateNs = std::numeric_limits<double>::max()};
                    for (int attempt = 0; attempt < 2; ++attempt) {
                        std::vector<TResult> results(tasks);
                        std::vector<std::thread> threads;
                        for (size_t t = 0; t < tasks; ++t) {
                            threads.emplace_back([&, t] { results[t] = runTask(data[t], plan); });
                        }
                        for (auto& thread : threads) {
                            thread.join();
                        }
                        std::ranges::sort(results, {}, &TResult::UpdateNs);
                        const auto median = results[tasks / 2];
                        if (median.UpdateNs < best.UpdateNs) {
                            best = median;
                        }
                    }
                    return best;
                };
                const int64_t presized = static_cast<int64_t>(
                    std::bit_ceil(static_cast<uint64_t>((groups * 8 + 6) / 7)));
                const auto swGrow = run({});
                const auto rowGrow = run({.Layout = EAggregateTableLayout::Row});
                const auto swPre = run({.InitialCapacity = presized});
                const auto rowPre = run({.Layout = EAggregateTableLayout::Row, .InitialGroups = groups});
                const auto automatic = run(PlanAggregateTable({
                    .InitialCapacity = presized,
                    .Groups = static_cast<uint64_t>(groups),
                }, kernels, NScheduler::EAggregateTableKind::Auto));
                std::cout << std::format(
                    "{:>5} {:>2} {:>8} {:>8} {:>4} {:>8.2f} {:>8.2f} {:>5.2f} {:>8.2f} {:>8.2f} {:>5.2f}"
                    " {:>8.2f} {:>5.2f} {:>7.2f} {:>7.2f} {:>6.1f} {:>6.1f}\n",
                    pair ? "pair" : "i64", states, groups, rows, kernels.RowBytes,
                    swGrow.UpdateNs, rowGrow.UpdateNs, swGrow.UpdateNs / rowGrow.UpdateNs,
                    swPre.UpdateNs, rowPre.UpdateNs, swPre.UpdateNs / rowPre.UpdateNs,
                    automatic.UpdateNs, swPre.UpdateNs / automatic.UpdateNs,
                    swPre.FinishNs, rowPre.FinishNs, swPre.Bytes, rowPre.Bytes) << std::flush;
            }
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    // The microbenchmark's own flags, which gtest leaves in argv.
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg.starts_with("--bench-tasks=")) {
            BenchTasks = std::stoul(std::string(arg.substr(arg.find('=') + 1)));
        } else if (arg.starts_with("--bench-max-groups=")) {
            BenchMaxGroups = std::stoll(std::string(arg.substr(arg.find('=') + 1)));
        } else {
            std::cerr << "unknown argument " << arg << "\n";
            return 1;
        }
    }
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    return RUN_ALL_TESTS();
}
