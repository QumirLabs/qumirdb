#include <gtest/gtest.h>
#include "test_types.h"

#include "runtime_filter_test_util.h"

#include <qdb/exec/runtime_filter.h>
#include <qdb/exec/runtime_context.h>
#include <qdb/io/rowset.h>
#include <qdb/kernel/compiler.h>
#include <qdb/kernel/execution_context.h>
#include <qdb/kernel/finalize.h>

#include <qumir/codegen/llvm/llvm_initializer.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <random>
#include <set>
#include <span>
#include <stdexcept>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace NQdb;
using NQdb::NTest::ProbeRuntimeFilter;
using NQdb::NTest::RuntimeFilterMayContain;
using NQdb::NTest::TakeBatch;
using NQdb::NTest::UnknownL2CacheBytes;

namespace {

std::vector<uint64_t> Hashes(size_t count, uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::vector<uint64_t> out;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        out.push_back(rng());
    }
    return out;
}

size_t Kept(std::span<const uint8_t> output) {
    return static_cast<size_t>(std::count_if(
        output.begin(), output.end(), [](uint8_t value) { return value != 0; }));
}

// Any nonzero byte means true, so masks compare by truth value.
std::vector<bool> Flags(std::span<const uint8_t> output) {
    std::vector<bool> flags;
    flags.reserve(output.size());
    for (uint8_t value : output) {
        flags.push_back(value != 0);
    }
    return flags;
}

// Every row selected, none, every third, and a random half marked with 1
// rather than 0xff: any nonzero byte selects a row.
std::vector<std::vector<uint8_t>> Selections(size_t rows) {
    std::vector<std::vector<uint8_t>> out(4, std::vector<uint8_t>(rows, 0));
    std::mt19937_64 rng(rows);
    for (size_t i = 0; i < rows; ++i) {
        out[0][i] = 0xff;
        out[2][i] = i % 3 == 0 ? 0xff : 0;
        out[3][i] = rng() & 1;
    }
    return out;
}

std::vector<uint64_t> Selected(
    std::span<const uint64_t> hashes, std::span<const uint8_t> selection)
{
    std::vector<uint64_t> out;
    for (size_t i = 0; i < hashes.size(); ++i) {
        if (selection[i]) {
            out.push_back(hashes[i]);
        }
    }
    return out;
}

void PublishKeys(TRuntimeFilter& filter, std::span<const uint64_t> keys) {
    auto builder = filter.MakeBuilder();
    builder.Add(keys);
    filter.FinishProducer(std::move(builder).TakePartial());
}

size_t ProbeBatch(IRuntimeFilterProbe& filter, TRuntimeFilterProbeState& state,
    std::span<const uint64_t> hashes, std::span<uint8_t> output,
    std::span<const uint8_t> selection = {})
{
    const size_t rows = selection.empty() ? hashes.size() : Kept(selection);
    if (TakeBatch(filter, state, rows)) {
        return filter.MayContainBatch(hashes, output, state, rows, selection);
    }
    for (size_t i = 0; i < output.size(); ++i) {
        output[i] = selection.empty() || selection[i] ? 0xff : 0;
    }
    return rows;
}

void ExpectContainsAll(IRuntimeFilterProbe& filter, std::span<const uint64_t> keys) {
    EXPECT_EQ(Kept(ProbeRuntimeFilter(filter, keys)), keys.size());
}

std::vector<uint64_t> BloomWords(const TRuntimeFilterPartial& partial) {
    return partial.Bloom ? partial.Bloom->Copy() : std::vector<uint64_t>{};
}

void ExpectSamePartial(const TRuntimeFilterPartial& actual, const TRuntimeFilterPartial& expected) {
    EXPECT_EQ(actual.Hashes, expected.Hashes);
    EXPECT_EQ(BloomWords(actual), BloomWords(expected));
    EXPECT_EQ(actual.ExactSetOverflowed, expected.ExactSetOverflowed);
    EXPECT_EQ(actual.BuildRows, expected.BuildRows);
}

// The hash the join gives a NOT NULL BIGINT key 0. The struct hash of the key
// adds 0x9e3779b97f4a7c15 to the field hash, so it is not 0.
uint64_t JoinHashOfKeyZero() {
    TKernelHeap heap;
    TKernelHeapScope scope(heap);
    auto& types = TestTypes();
    const auto& leftType = *types.MakeStruct({{"lk", types.MakeInteger(NQumir::NAst::TIntegerType::I64)}});
    const auto& rightType = *types.MakeStruct({{"rk", types.MakeInteger(NQumir::NAst::TIntegerType::I64)}});
    auto kernels = TKernelCompiler({.Types = SharedTestTypes(), .Annotation = TestAnnotation()})
        .CompileJoinHash(NKernel::BuildJoinKernelSpec(types, leftType, rightType, {{"lk", "rk"}}, EJoinType::Inner));
    int64_t key = 0;
    TColumn column{.Data = reinterpret_cast<char*>(&key)};
    TRowSet batch{.ColumnCount = 1, .RowCount = 1, .Columns = &column, .RefCount = 1};
    uint64_t hash = 0;
    EXPECT_TRUE(kernels.Right(&batch, &hash));
    return hash;
}

class RuntimeFilter : public NTest::TRuntimeFilterTest {
protected:
    // A lane with a Bloom filter of its own.
    TRuntimeFilterPartial BuildPartial(size_t maxKeys, size_t bloomBytes,
        std::span<const uint64_t> hashes, size_t batchRows,
        std::span<const uint8_t> selection = {})
    {
        TRuntimeFilterBuilder builder(
            Context_, maxKeys, std::make_shared<TRuntimeFilterBloom>(Context_, bloomBytes));
        for (size_t row = 0; row < hashes.size(); row += batchRows) {
            const size_t rows = std::min(batchRows, hashes.size() - row);
            builder.Add(hashes.subspan(row, rows),
                selection.empty() ? selection : selection.subspan(row, rows));
        }
        return std::move(builder).TakePartial();
    }
};

} // namespace

TEST(RuntimeFilterKernel, BindsWhenTheQueryIsFinalized) {
    auto context = std::make_shared<TRuntimeContext>();
    std::vector<TGeneratedKernel> kernels;
    TKernelCompiler compiler(TKernelCompilerOptions{
        .Types = SharedTestTypes(), .Annotation = TestAnnotation(), .Sink = &kernels,
        .BindNow = false,
        .RuntimeContext = context,
    });
    context->RuntimeFilterKernels = compiler.CompileRuntimeFilter().Slot;
    ASSERT_EQ(kernels.size(), 1u);
    EXPECT_EQ(kernels.front().Entrypoints, (std::vector<std::string>(
        RuntimeFilterKernelEntrypoints.begin(), RuntimeFilterKernelEntrypoints.end())));
    EXPECT_FALSE(kernels.front().Slot->Runner);
    FinalizeKernels(
        kernels, SharedTestTypes(), TestAnnotation(), EKernelBackend::Llvm);

    TRuntimeFilter filter(context, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/512);
    auto keys = Hashes(200, 23);
    PublishKeys(filter, keys);
    ASSERT_TRUE(filter.UsesBloom());
    ExpectContainsAll(filter, keys);
}

TEST_F(RuntimeFilter, RequiresTheKernel) {
    EXPECT_THROW(TRuntimeFilter(nullptr, UnknownL2CacheBytes), std::logic_error);
    EXPECT_THROW(TRuntimeFilter(std::make_shared<TRuntimeContext>(), UnknownL2CacheBytes), std::logic_error);
    EXPECT_THROW(TRuntimeFilterBuilder(nullptr, 8, nullptr), std::logic_error);
    EXPECT_THROW(TRuntimeFilterBuilder(Context_, 8, nullptr), std::logic_error);
}

TEST_F(RuntimeFilter, NeverRejectsAKeyItWasGiven) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes);
    auto keys = Hashes(5000, 1);
    PublishKeys(filter, keys);

    ASSERT_TRUE(filter.Ready());
    EXPECT_FALSE(filter.UsesBloom());
    ExpectContainsAll(filter, keys);
}

TEST_F(RuntimeFilter, HandlesZeroHash) {
    // Hash 0 mixes to 0, whose six bits are all bit 0 of word 0.
    for (const auto& keys : {std::vector<uint64_t>{0, 7}, std::vector<uint64_t>{8, 0}}) {
        TRuntimeFilter filter(Context_, UnknownL2CacheBytes);
        PublishKeys(filter, keys);

        const std::vector<uint64_t> probes = {keys[0], keys[1], 9, 16};
        EXPECT_EQ(Flags(ProbeRuntimeFilter(filter, probes)),
            (std::vector<bool>{true, true, false, false}));
    }
}

// Key 0 takes six bits like any key, so filters without it reject it about as
// often as a random hash.
TEST_F(RuntimeFilter, RejectsKeyZeroLikeAnyKey) {
    const uint64_t zero = JoinHashOfKeyZero();
    size_t distinctPassed = 0;
    size_t bloomPassed = 0;
    for (uint64_t build = 0; build < 300; ++build) {
        const auto keys = Hashes(1000, build + 1000);
        TRuntimeFilter distinct(Context_, UnknownL2CacheBytes);
        PublishKeys(distinct, keys);
        distinctPassed += RuntimeFilterMayContain(distinct, zero);
        TRuntimeFilter bloom(Context_, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/2048);
        PublishKeys(bloom, keys);
        ASSERT_TRUE(bloom.UsesBloom());
        bloomPassed += RuntimeFilterMayContain(bloom, zero);
    }
    // A random hash passes about 0.04% and 0.4% of these filters.
    EXPECT_LE(distinctPassed, 2u);
    EXPECT_LE(bloomPassed, 6u);
}

TEST_F(RuntimeFilter, RegistersProbeStatesFromConcurrentLanes) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes);
    constexpr size_t Lanes = 16;
    constexpr size_t StatesPerLane = 64;
    std::atomic<bool> start{false};
    std::vector<std::thread> lanes;
    lanes.reserve(Lanes);
    for (size_t lane = 0; lane < Lanes; ++lane) {
        lanes.emplace_back([&] {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (size_t i = 0; i < StatesPerLane; ++i) {
                auto state = filter.CreateProbeState();
                TakeBatch(filter, *state, 1);
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& lane : lanes) {
        lane.join();
    }
    EXPECT_EQ(filter.StatsSnapshot().ProbeRows, Lanes * StatesPerLane);
}

// The filter of the distinct hashes keeps every key and, at 32 to 64 bits a
// key, about 0.04% of the other hashes at most.
TEST_F(RuntimeFilter, DistinctKeyFilterKeepsTheKeySet) {
    for (size_t count : {size_t{0}, size_t{1}, size_t{8}, size_t{200}, size_t{4096}, size_t{5000}}) {
        auto keys = Hashes(count, count + 21);
        const std::unordered_set<uint64_t> expected(keys.begin(), keys.end());
        auto probes = Hashes(100000, count + 22);
        probes.insert(probes.end(), keys.begin(), keys.end());
        probes.push_back(0);

        TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/8192, /*bloomBytes=*/512);
        EXPECT_EQ(Kept(ProbeRuntimeFilter(filter, probes)), probes.size());
        PublishKeys(filter, keys);
        ASSERT_FALSE(filter.UsesBloom());
        EXPECT_EQ(filter.StatsSnapshot().ExactKeys, keys.size());

        auto selections = Selections(probes.size());
        selections.emplace_back();
        for (const auto& selection : selections) {
            std::vector<uint8_t> output(probes.size(), 7);
            auto state = filter.CreateProbeState();
            const size_t kept = ProbeBatch(filter, *state, probes, output, selection);
            EXPECT_EQ(Kept(output), kept);
            size_t others = 0;
            size_t falsePositives = 0;
            for (size_t i = 0; i < probes.size(); ++i) {
                const bool selected = selection.empty() || selection[i];
                if (!selected) {
                    ASSERT_EQ(output[i], 0) << count << " " << i;
                } else if (expected.contains(probes[i])) {
                    ASSERT_NE(output[i], 0) << count << " " << i;
                } else {
                    ++others;
                    falsePositives += output[i] != 0;
                }
            }
            EXPECT_LE(falsePositives * 1000, others) << count;
        }
    }
}

// A batch gets the answers of its rows whatever the batch boundaries, with and
// without a selection.
TEST_F(RuntimeFilter, BloomAnswersDoNotDependOnBatchSize) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/2048);
    auto keys = Hashes(2000, 24);
    PublishKeys(filter, keys);
    ASSERT_TRUE(filter.UsesBloom());

    for (size_t rows : {size_t{30000}, size_t{30001}, size_t{30002}, size_t{30003}}) {
        auto probes = Hashes(rows, rows);
        for (size_t i = 0; i < probes.size(); i += 1000) {
            probes[i] = keys[i % keys.size()];
        }
        auto selections = Selections(probes.size());
        selections.emplace_back();
        for (const auto& selection : selections) {
            std::vector<uint8_t> whole(probes.size(), 7);
            std::vector<uint8_t> pieces(probes.size(), 7);
            const std::span<const uint64_t> hashes(probes);
            const std::span<const uint8_t> mask(selection);
            const size_t kept = ProbeBatch(
                filter, *filter.CreateProbeState(), hashes, whole, mask);
            for (size_t row = 0; row < probes.size(); row += 1000) {
                const size_t count = std::min<size_t>(1000, probes.size() - row);
                ProbeBatch(filter, *filter.CreateProbeState(), hashes.subspan(row, count),
                    std::span(pieces).subspan(row, count),
                    mask.empty() ? mask : mask.subspan(row, count));
            }
            ASSERT_EQ(Flags(whole), Flags(pieces)) << rows;
            ASSERT_EQ(Kept(whole), kept) << rows;
            for (size_t i = 0; i < probes.size(); ++i) {
                const bool selected = selection.empty() || selection[i] != 0;
                if (!selected) {
                    ASSERT_EQ(whole[i], 0) << i;
                } else if (i % 1000 == 0) {
                    ASSERT_NE(whole[i], 0) << i;
                }
            }
        }
    }
}

TEST_F(RuntimeFilter, BatchRespectsSelectionAndCountsOnlySelectedRows) {
    for (size_t cap : {size_t{8}, size_t{256}}) {
        TRuntimeFilter filter(Context_, UnknownL2CacheBytes, cap, /*bloomBytes=*/512);
        auto state = filter.CreateProbeState();
        auto keys = Hashes(200, 26);
        PublishKeys(filter, keys);

        auto probes = Hashes(1000, 27);
        std::vector<uint8_t> selection(probes.size(), 0);
        size_t selected = 0;
        for (size_t i = 0; i < probes.size(); i += 3) {
            selection[i] = 0xff;
            ++selected;
            if (i % 2 == 0) {
                probes[i] = keys[i % keys.size()];
            }
        }
        const auto unmasked = ProbeRuntimeFilter(filter, probes);
        std::vector<uint8_t> output(probes.size(), 7);
        const size_t accepted = ProbeBatch(filter, *state, probes, output, selection);
        EXPECT_EQ(Kept(output), accepted);
        for (size_t i = 0; i < probes.size(); ++i) {
            EXPECT_EQ(output[i] != 0, selection[i] && unmasked[i]) << i;
            if (i % 6 == 0) {
                EXPECT_NE(output[i], 0) << i;
            }
        }
        // ProbeRuntimeFilter used a state of its own for all the rows.
        const auto stats = filter.StatsSnapshot();
        EXPECT_EQ(stats.ProbeRows, probes.size() + selected);
        EXPECT_EQ(state->ProbeRows, selected);
        EXPECT_EQ(state->RejectedRows, selected - accepted);
    }
}

// The hash buffers of the runtime filter tasks are not zeroed, so the slot of
// an unselected row holds whatever the allocator left there.
TEST_F(RuntimeFilter, UnselectedHashSlotsDoNotChangeBuildOrProbe) {
    const auto keys = Hashes(3000, 31);
    // Below and above the 8192 selected rows where the Bloom probe vectorizes.
    for (size_t rows : {size_t{3000}, size_t{40000}}) {
        auto clean = Hashes(rows, rows);
        std::vector<uint8_t> selection(rows, 0);
        for (size_t i = 0; i < rows; ++i) {
            selection[i] = i % 4 == 1 ? 0 : 0xff;
            // The build keeps the keys at multiples of 6 only.
            if (i % 5 == 0) {
                clean[i] = keys[i * 6 % keys.size()];
            }
        }
        auto dirty = clean;
        std::mt19937_64 rng(rows);
        for (size_t i = 0; i < rows; ++i) {
            if (!selection[i]) {
                dirty[i] = i % 2 ? 0xDEADBEEFDEADBEEF : rng();
            }
        }
        // Dropped rows carry keys the filter must not learn.
        auto dirtyBuild = Hashes(rows, rows + 1);
        auto cleanBuild = dirtyBuild;
        for (size_t i = 0; i < rows; ++i) {
            if (i % 3 == 0) {
                dirtyBuild[i] = keys[i % keys.size()];
                cleanBuild[i] = keys[i % keys.size()];
            }
        }
        std::vector<uint8_t> buildSelection(rows, 0xff);
        for (size_t i = 1; i < rows; i += 2) {
            buildSelection[i] = 0;
            dirtyBuild[i] = 0xDEADBEEFDEADBEEF;
            cleanBuild[i] = 0;
        }

        for (size_t cap : {size_t{1} << 20, size_t{8}}) {
            auto publish = [&](std::span<const uint64_t> hashes) {
                auto filter = std::make_unique<TRuntimeFilter>(
                    Context_, UnknownL2CacheBytes, cap, /*bloomBytes=*/1 << 16);
                auto builder = filter->MakeBuilder();
                builder.Add(hashes, buildSelection);
                filter->FinishProducer(std::move(builder).TakePartial());
                return filter;
            };
            auto cleanFilter = publish(cleanBuild);
            auto dirtyFilter = publish(dirtyBuild);
            ASSERT_EQ(cleanFilter->UsesBloom(), cap == 8) << cap;
            ASSERT_EQ(dirtyFilter->UsesBloom(), cap == 8) << cap;

            std::vector<uint8_t> expected(rows, 7);
            std::vector<uint8_t> actual(rows, 7);
            const size_t kept = ProbeBatch(
                *cleanFilter, *cleanFilter->CreateProbeState(), clean, expected, selection);
            ASSERT_EQ(ProbeBatch(*dirtyFilter, *dirtyFilter->CreateProbeState(), dirty,
                actual, selection), kept) << cap << " " << rows;
            ASSERT_EQ(Flags(actual), Flags(expected)) << cap << " " << rows;
            ASSERT_GT(kept, 0u);
        }
    }
}

TEST_F(RuntimeFilter, WeakBloomPausesAndRechecks) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/512);
    auto keys = Hashes(200, 31);
    PublishKeys(filter, keys);

    ASSERT_TRUE(filter.UsesBloom());

    // Windows of a scan batch: the policy samples six batches of rows and pauses four.
    std::vector<uint64_t> matching(8192, keys[0]);
    const size_t windows = TRuntimeFilterProbeState::PolicyBatchRows / matching.size();
    std::vector<uint8_t> output(matching.size());
    auto state = filter.CreateProbeState();
    auto otherLane = filter.CreateProbeState();
    for (size_t window = 0; window < 6 * windows; ++window) {
        ProbeBatch(filter, *state, matching, output);
    }
    // A weak sample on one lane must not pause another lane's probe.
    EXPECT_TRUE(TakeBatch(filter, *otherLane, matching.size()));
    filter.MayContainBatch(matching, output, *otherLane, matching.size());
    for (size_t window = 0; window < 4 * windows; ++window) {
        EXPECT_FALSE(TakeBatch(filter, *state, matching.size()));
    }
    auto stats = filter.StatsSnapshot();
    EXPECT_EQ(stats.BuildRows, keys.size());
    EXPECT_EQ(stats.ProbeRows, matching.size() * (10 * windows + 1));
    EXPECT_EQ(stats.SkippedProbeRows, matching.size() * 4 * windows);
    EXPECT_EQ(stats.PausedProbeRows, matching.size() * 4 * windows);
    EXPECT_EQ(stats.RejectedRows, 0u);
    EXPECT_EQ(stats.BloomBytes, 512u);
    EXPECT_GT(stats.BloomSetBits, 0u);

    auto random = Hashes(8192, 32);
    ProbeBatch(filter, *state, random, output);
    EXPECT_GT(state->RejectedRows, 0u);
    EXPECT_EQ(state->RejectedRows, random.size() - Kept(output));
}

TEST_F(RuntimeFilter, RejectsKeysItWasNotGiven) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes);
    PublishKeys(filter, Hashes(1000, 2));

    EXPECT_LT(Kept(ProbeRuntimeFilter(filter, Hashes(10000, 99))), 10u);
}

TEST_F(RuntimeFilter, PassesEverythingWhenItCannotAnswer) {
    TRuntimeFilter unpublished(Context_, UnknownL2CacheBytes);
    EXPECT_FALSE(unpublished.Ready());
    EXPECT_TRUE(RuntimeFilterMayContain(unpublished, 12345));

    TRuntimeFilter overflowed(Context_, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/0);
    auto builder = overflowed.MakeBuilder();
    builder.Add(Hashes(64, 3));
    EXPECT_TRUE(builder.Overflowed());
    overflowed.FinishProducer(std::move(builder).TakePartial());
    EXPECT_TRUE(overflowed.Ready());
    EXPECT_TRUE(overflowed.StatsSnapshot().BloomDisabled);
    EXPECT_TRUE(RuntimeFilterMayContain(overflowed, 12345));

    // Too many keys for the exact set appear only at publication.
    TRuntimeFilter merged(Context_, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/0);
    PublishKeys(merged, Hashes(9, 4));
    EXPECT_TRUE(merged.StatsSnapshot().BloomDisabled);
    EXPECT_TRUE(RuntimeFilterMayContain(merged, 12345));
}

TEST_F(RuntimeFilter, MergedOverflowUsesBloom) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/16, /*bloomBytes=*/512);
    filter.SetProducerCount(4);
    std::vector<uint64_t> allKeys;
    for (uint64_t seed = 0; seed < 4; ++seed) {
        auto keys = Hashes(8, seed + 10);
        allKeys.insert(allKeys.end(), keys.begin(), keys.end());
        auto builder = filter.MakeBuilder();
        builder.Add(keys);
        EXPECT_FALSE(builder.Overflowed());
        filter.FinishProducer(std::move(builder).TakePartial());
    }

    EXPECT_TRUE(filter.UsesBloom());
    ExpectContainsAll(filter, allKeys);
}

TEST_F(RuntimeFilter, RepeatsAtTheCapStayExact) {
    constexpr size_t Cap = 4096;
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, Cap);
    auto keys = Hashes(Cap, 11);
    auto builder = filter.MakeBuilder();
    for (int repeat = 0; repeat < 201; ++repeat) {
        builder.Add(keys);
    }
    EXPECT_FALSE(builder.Overflowed());
    filter.FinishProducer(std::move(builder).TakePartial());

    ASSERT_FALSE(filter.UsesBloom());
    EXPECT_EQ(filter.StatsSnapshot().ExactKeys, Cap);
    ExpectContainsAll(filter, keys);
}

// The first compaction leaves the distinct hashes sorted. Afterwards new
// hashes are appended as they come and repeats are dropped.
TEST_F(RuntimeFilter, CompactionSortsAndLaterKeysKeepTheirOrder) {
    constexpr size_t Cap = 64;
    auto early = Hashes(38, 51);
    early.push_back(0);
    early.push_back(~uint64_t{0});
    // Exactly the rows that trigger the compaction, with every early hash.
    std::vector<uint64_t> input;
    for (int repeat = 0; repeat < 3; ++repeat) {
        input.insert(input.end(), early.begin(), early.end());
    }
    input.insert(input.end(), early.begin(), early.begin() + 8);
    std::ranges::shuffle(input, std::mt19937_64(52));
    ASSERT_EQ(input.size(), Cap * 2);
    const auto late = Hashes(10, 53);
    for (uint64_t key : late) {
        input.push_back(key);
        input.push_back(early[key % early.size()]);
        input.push_back(key);
    }

    const std::set<uint64_t> sorted(early.begin(), early.end());
    std::vector<uint64_t> expected(sorted.begin(), sorted.end());
    expected.insert(expected.end(), late.begin(), late.end());
    const auto partial = BuildPartial(Cap, 512, input, input.size());
    EXPECT_FALSE(partial.ExactSetOverflowed);
    EXPECT_EQ(partial.Hashes, expected);
    EXPECT_EQ(partial.BuildRows, input.size());
}

// A batch far bigger than the cap reserves room only for the hashes that a lane can keep.
TEST_F(RuntimeFilter, KeyRoomDependsOnTheCapNotOnTheBatch) {
    for (size_t cap : {0, 1, 8, 64}) {
        const auto keys = Hashes(cap + 1, 55);
        std::vector<uint64_t> input;
        while (input.size() < 100 * cap) {
            input.insert(input.end(), keys.begin(), keys.end() - 1);
        }
        const auto exact = BuildPartial(cap, 512, input, input.size());
        EXPECT_FALSE(exact.ExactSetOverflowed);
        EXPECT_EQ(exact.Hashes.size(), cap);
        // Cut to the kept hashes, the vector still has the room the kernel got.
        EXPECT_GE(exact.Hashes.capacity(), 2 * cap);
        EXPECT_LE(exact.Hashes.capacity(), 10 * cap);

        // The last row is the first hash over the cap.
        input.push_back(keys.back());
        TRuntimeFilter filter(Context_, UnknownL2CacheBytes, cap, /*bloomBytes=*/512);
        PublishKeys(filter, input);
        EXPECT_TRUE(filter.UsesBloom());
        ExpectContainsAll(filter, keys);
    }
}

TEST_F(RuntimeFilter, PromotesAfterDuplicateHeavyExactBuildGetsNewKey) {
    constexpr size_t Cap = 64;
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, Cap, /*bloomBytes=*/512);
    auto keys = Hashes(Cap, 21);
    auto builder = filter.MakeBuilder();
    for (int repeat = 0; repeat < 100; ++repeat) {
        builder.Add(keys);
    }
    EXPECT_FALSE(builder.Overflowed());
    // The new key overflows the exact set in the middle of a batch; the rows
    // after it must still reach the Bloom filter.
    auto tail = Hashes(50, 22);
    std::vector<uint64_t> batch(keys.begin(), keys.begin() + 10);
    batch.push_back(0xfedcba9876543210ULL);
    batch.insert(batch.end(), tail.begin(), tail.end());
    builder.Add(batch);
    EXPECT_TRUE(builder.Overflowed());
    filter.FinishProducer(std::move(builder).TakePartial());
    EXPECT_TRUE(filter.UsesBloom());
    ExpectContainsAll(filter, keys);
    ExpectContainsAll(filter, batch);
}

TEST_F(RuntimeFilter, BuilderResultDoesNotDependOnBatchBoundaries) {
    constexpr size_t Cap = 64;
    const auto late = Hashes(30, 41);
    auto repeated = [](size_t distinct, int times, std::span<const uint64_t> tail) {
        const auto keys = Hashes(distinct, distinct);
        std::vector<uint64_t> out;
        for (int i = 0; i < times; ++i) {
            out.insert(out.end(), keys.begin(), keys.end());
        }
        out.insert(out.end(), tail.begin(), tail.end());
        return out;
    };
    const std::vector<std::vector<uint64_t>> inputs = {
        Hashes(100, 42),                            // stays raw
        Hashes(Cap * 2, 43),                        // fills up exactly, then overflows
        repeated(40, 4, std::span(late).first(10)), // deduplicates and stays exact
        repeated(Cap, 10, late),                    // deduplicates, then overflows
        Hashes(1000, 44),                           // overflows at the first compaction
    };
    EXPECT_FALSE(BuildPartial(Cap, 512, inputs[0], 1).ExactSetOverflowed);
    EXPECT_TRUE(BuildPartial(Cap, 512, inputs[1], 1).ExactSetOverflowed);
    EXPECT_FALSE(BuildPartial(Cap, 512, inputs[2], 1).ExactSetOverflowed);
    EXPECT_EQ(BuildPartial(Cap, 512, inputs[2], 1).Hashes.size(), 50u);
    EXPECT_TRUE(BuildPartial(Cap, 512, inputs[3], 1).ExactSetOverflowed);

    for (const auto& hashes : inputs) {
        const auto rowByRow = BuildPartial(Cap, 512, hashes, 1);
        for (size_t batchRows : {size_t{7}, size_t{128}, size_t{129}, hashes.size()}) {
            ExpectSamePartial(BuildPartial(Cap, 512, hashes, batchRows), rowByRow);
        }
        for (const auto& selection : Selections(hashes.size())) {
            const auto selected = Selected(hashes, selection);
            ExpectSamePartial(BuildPartial(Cap, 512, hashes, 129, selection),
                BuildPartial(Cap, 512, selected, 1));
        }
    }
}

// Fragments from different producers merge by OR, so the bit positions are
// part of the partial's format. Hash 0 mixes to 0 and sets bit 0 of word 0.
TEST_F(RuntimeFilter, BloomLayoutIsStable) {
    const std::vector<uint64_t> keys = {0, 1, 2, 0xfedcba9876543210ULL};
    const auto partial = BuildPartial(/*maxKeys=*/0, /*bloomBytes=*/128, keys, keys.size());
    EXPECT_TRUE(partial.ExactSetOverflowed);
    EXPECT_EQ(BloomWords(partial), (std::vector<uint64_t>{
        0x0000000000000001ULL, 0x0000000000000000ULL,
        0x0000000000000000ULL, 0x0000000000000000ULL,
        0x0000000000000000ULL, 0x0011002000810004ULL,
        0x0000000000000000ULL, 0x0000000000000000ULL,
        0x0000000000000000ULL, 0x0000000000000000ULL,
        0x0000000000000000ULL, 0x0000000000000000ULL,
        0x0000000000000000ULL, 0x0402000010040400ULL,
        0x0200800200004900ULL, 0x0000000000000000ULL,
    }));
}

TEST_F(RuntimeFilter, CapIsEnforcedAtPublication) {
    constexpr size_t Cap = 8;
    for (size_t distinct : {Cap, Cap + 1}) {
        TRuntimeFilter filter(Context_, UnknownL2CacheBytes, Cap, /*bloomBytes=*/512);
        auto keys = Hashes(distinct, 13);
        auto builder = filter.MakeBuilder();
        builder.Add(keys);
        EXPECT_FALSE(builder.Overflowed()) << distinct;
        filter.FinishProducer(std::move(builder).TakePartial());

        EXPECT_EQ(filter.UsesBloom(), distinct > Cap) << distinct;
        EXPECT_EQ(filter.StatsSnapshot().ExactKeys, distinct > Cap ? 0 : Cap) << distinct;
        ExpectContainsAll(filter, keys);
    }
}

TEST_F(RuntimeFilter, CapIsEnforcedAcrossBuildersAtPublication) {
    constexpr size_t Cap = 8;
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, Cap, /*bloomBytes=*/512);
    filter.SetProducerCount(3);
    std::vector<uint64_t> allKeys;
    for (uint64_t producer = 0; producer < 3; ++producer) {
        auto keys = Hashes(3, producer + 30);
        allKeys.insert(allKeys.end(), keys.begin(), keys.end());
        auto builder = filter.MakeBuilder();
        builder.Add(keys);
        EXPECT_FALSE(builder.Overflowed());
        filter.FinishProducer(std::move(builder).TakePartial());
    }

    EXPECT_TRUE(filter.UsesBloom());
    EXPECT_EQ(filter.StatsSnapshot().ExactKeys, 0u);
    ExpectContainsAll(filter, allKeys);
}

// The merge stops counting distinct keys at the first one over the cap and
// still publishes the exact set, or the Bloom one producer builds from the keys.
TEST_F(RuntimeFilter, CappedCountAtPublicationKeepsTheFilter) {
    constexpr size_t Cap = 8;
    const auto k = Hashes(Cap + 1, 60);
    struct TCase {
        // Raw partials, below 2 * Cap rows each, so no lane compacts.
        std::vector<std::vector<uint64_t>> Partials;
        bool Bloom;
    };
    const std::vector<TCase> cases = {
        {{Hashes(Cap + 4, 61), Hashes(Cap + 4, 62), Hashes(Cap + 4, 63)}, true},
        {{{k[0], k[1], k[2], k[0]}, {k[1], k[3], k[4], k[5]}, {k[6], k[7], k[2], k[7]}}, false},
        {{{k[0], k[1], k[2], k[3]}, {k[4], k[5], k[6], k[7], k[0]}, {k[3], k[Cap]}}, true},
    };
    const auto probes = Hashes(2000, 64);
    for (const auto& test : cases) {
        TRuntimeFilter filter(Context_, UnknownL2CacheBytes, Cap, /*bloomBytes=*/4096);
        filter.SetProducerCount(test.Partials.size());
        std::vector<uint64_t> all;
        for (const auto& keys : test.Partials) {
            all.insert(all.end(), keys.begin(), keys.end());
            PublishKeys(filter, keys);
        }

        ASSERT_EQ(filter.UsesBloom(), test.Bloom);
        ExpectContainsAll(filter, all);
        if (!test.Bloom) {
            EXPECT_EQ(filter.StatsSnapshot().ExactKeys, Cap);
            continue;
        }
        TRuntimeFilter direct(Context_, UnknownL2CacheBytes, /*maxKeys=*/0, /*bloomBytes=*/4096);
        PublishKeys(direct, all);
        EXPECT_EQ(filter.StatsSnapshot().BloomSetBits, direct.StatsSnapshot().BloomSetBits);
        EXPECT_EQ(Flags(ProbeRuntimeFilter(filter, probes)), Flags(ProbeRuntimeFilter(direct, probes)));
    }
}

TEST_F(RuntimeFilter, BloomFragmentsMergeFromSeveralProducers) {
    constexpr size_t Producers = 4;
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/32, /*bloomBytes=*/4096);
    TRuntimeFilter single(Context_, UnknownL2CacheBytes, /*maxKeys=*/32, /*bloomBytes=*/4096);
    filter.SetProducerCount(Producers);
    std::vector<uint64_t> allKeys;
    for (size_t i = 0; i < Producers; ++i) {
        const auto part = Hashes(100, i + 70);
        allKeys.insert(allKeys.end(), part.begin(), part.end());
        auto builder = filter.MakeBuilder();
        builder.Add(part);
        auto partial = std::move(builder).TakePartial();
        ASSERT_TRUE(partial.ExactSetOverflowed);
        ASSERT_TRUE(partial.Bloom);
        filter.FinishProducer(std::move(partial));
        if (i + 1 < Producers) {
            EXPECT_FALSE(filter.Ready());
        }
    }
    // One producer with every key builds the same filter.
    auto builder = single.MakeBuilder();
    builder.Add(allKeys);
    auto whole = std::move(builder).TakePartial();
    size_t setBits = 0;
    for (uint64_t word : BloomWords(whole)) {
        setBits += std::popcount(word);
    }
    single.FinishProducer(std::move(whole));

    ASSERT_TRUE(filter.UsesBloom());
    EXPECT_EQ(filter.StatsSnapshot().BuildRows, Producers * 100);
    EXPECT_EQ(filter.StatsSnapshot().BloomBytes, 4096u);
    EXPECT_EQ(filter.StatsSnapshot().BloomSetBits, setBits);
    EXPECT_EQ(single.StatsSnapshot().BloomSetBits, setBits);
    ExpectContainsAll(filter, allKeys);
    const auto probes = Hashes(20000, 99);
    const auto answers = ProbeRuntimeFilter(filter, probes);
    EXPECT_EQ(Flags(answers), Flags(ProbeRuntimeFilter(single, probes)));
    EXPECT_LT(Kept(answers), 2000u);
}

// Publication halves a Bloom sized from the estimate while it is larger than the
// cache and at most 3/8 of the half's bits are set. Words 2j and 2j + 1 fold into
// word j, where the same keys go at half the size, so the result is the filter
// built at that size.
TEST_F(RuntimeFilter, PublicationFoldsTheBloomToItsKeys) {
    const auto keys = Hashes(2000, 80);
    // With no cache bound only the density stops the fold.
    TRuntimeFilter large(Context_, /*cacheBytes=*/0, /*maxKeys=*/8, /*bloomBytes=*/1u << 20);
    PublishKeys(large, keys);
    // At 16 bits a key 30% of the bits are set, at 8 bits half of them.
    ASSERT_TRUE(large.UsesBloom());
    EXPECT_EQ(large.StatsSnapshot().BloomBytes, 4096u);
    ExpectContainsAll(large, keys);

    TRuntimeFilter direct(Context_, /*cacheBytes=*/0, /*maxKeys=*/8, /*bloomBytes=*/4096);
    PublishKeys(direct, keys);
    EXPECT_EQ(direct.StatsSnapshot().BloomBytes, 4096u);
    EXPECT_EQ(large.StatsSnapshot().BloomSetBits, direct.StatsSnapshot().BloomSetBits);
    const auto probes = Hashes(20000, 81);
    EXPECT_EQ(Flags(ProbeRuntimeFilter(large, probes)), Flags(ProbeRuntimeFilter(direct, probes)));

    // A filter folds until it fits the cache, here an M5 core's L2 share, and one
    // that fits it does not fold.
    constexpr size_t M5CacheBytes = 2796202;
    for (size_t bytes : {4u << 20, 2u << 20}) {
        TRuntimeFilter cached(Context_, M5CacheBytes, /*maxKeys=*/8, bytes);
        PublishKeys(cached, keys);
        EXPECT_EQ(cached.StatsSnapshot().BloomBytes, 2u << 20);
        ExpectContainsAll(cached, keys);
    }

    // A filter keeps at least 8 words.
    const auto few = Hashes(3, 82);
    TRuntimeFilter tiny(Context_, /*cacheBytes=*/0, /*maxKeys=*/2, /*bloomBytes=*/4096);
    PublishKeys(tiny, few);
    ASSERT_TRUE(tiny.UsesBloom());
    EXPECT_EQ(tiny.StatsSnapshot().BloomBytes, 64u);
    ExpectContainsAll(tiny, few);
}

// Lanes on several threads queue their keys into the filter's one Bloom, also
// while they move their exact keys there, and it matches the Bloom that
// publication builds from the same keys given exactly.
TEST_F(RuntimeFilter, ConcurrentLanesBuildOneSharedBloom) {
    constexpr size_t Lanes = 8;
    constexpr size_t KeysPerLane = 60000;
    constexpr size_t BloomBytes = 1u << 20;
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/20000, BloomBytes);
    filter.SetProducerCount(Lanes);
    std::vector<std::thread> workers;
    for (size_t lane = 0; lane < Lanes; ++lane) {
        workers.emplace_back([&filter, lane] {
            const auto keys = Hashes(KeysPerLane, lane + 90);
            auto builder = filter.MakeBuilder();
            for (size_t row = 0; row < keys.size(); row += 1000) {
                builder.Add(std::span(keys).subspan(row, 1000));
            }
            filter.FinishProducer(std::move(builder).TakePartial());
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    TRuntimeFilter exact(Context_, UnknownL2CacheBytes, /*maxKeys=*/KeysPerLane, BloomBytes);
    exact.SetProducerCount(Lanes);
    std::vector<uint64_t> keys;
    for (size_t lane = 0; lane < Lanes; ++lane) {
        const auto part = Hashes(KeysPerLane, lane + 90);
        keys.insert(keys.end(), part.begin(), part.end());
        PublishKeys(exact, part);
    }

    ASSERT_TRUE(filter.UsesBloom());
    ASSERT_TRUE(exact.UsesBloom());
    EXPECT_EQ(filter.StatsSnapshot().BuildRows, keys.size());
    EXPECT_EQ(filter.StatsSnapshot().BloomSetBits, exact.StatsSnapshot().BloomSetBits);
    ExpectContainsAll(filter, keys);
    const auto probes = Hashes(20000, 99);
    EXPECT_EQ(Flags(ProbeRuntimeFilter(filter, probes)), Flags(ProbeRuntimeFilter(exact, probes)));
}

TEST_F(RuntimeFilter, MergesExactEmptyAndBloomContributionsWithoutLosingZeroHash) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/1000);
    filter.SetProducerCount(3);
    PublishKeys(filter, std::vector<uint64_t>{0, 1});
    filter.FinishProducer(filter.MakeBuilder().TakePartial());

    auto keys = Hashes(200, 71);
    PublishKeys(filter, keys);

    ASSERT_TRUE(filter.UsesBloom());
    EXPECT_EQ(filter.StatsSnapshot().BloomBytes, 512u);
    EXPECT_EQ(filter.StatsSnapshot().BuildRows, keys.size() + 2);
    EXPECT_TRUE(RuntimeFilterMayContain(filter, 0));
    EXPECT_TRUE(RuntimeFilterMayContain(filter, 1));
    ExpectContainsAll(filter, keys);
}

// Words of another size, or the shared Bloom of another filter.
TEST_F(RuntimeFilter, IncompatibleBloomContributionPassesEverything) {
    TRuntimeFilter other(Context_, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/512);
    for (bool shared : {false, true}) {
        TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/512);
        auto builder = shared ? other.MakeBuilder()
            : TRuntimeFilterBuilder(Context_, 8, std::make_shared<TRuntimeFilterBloom>(Context_, 64));
        builder.Add(Hashes(64, 72));
        auto partial = std::move(builder).TakePartial();
        if (!shared) {
            partial.BloomWords = BloomWords(partial);
            partial.Bloom.reset();
        }
        filter.FinishProducer(std::move(partial));

        ASSERT_TRUE(filter.Ready());
        EXPECT_TRUE(filter.StatsSnapshot().BloomDisabled);
        EXPECT_TRUE(RuntimeFilterMayContain(filter, 0));
        EXPECT_TRUE(RuntimeFilterMayContain(filter, 1234567));
    }
}

TEST_F(RuntimeFilter, SaturatedBloomPassesEverything) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/64);
    PublishKeys(filter, Hashes(10000, 88));

    EXPECT_TRUE(filter.StatsSnapshot().BloomDisabled);
    EXPECT_FALSE(filter.UsesBloom());
    EXPECT_TRUE(RuntimeFilterMayContain(filter, 1234567));
}

TEST_F(RuntimeFilter, RepeatedKeysDoNotConsumeTheCap) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/64);
    auto keys = Hashes(50, 7);
    auto builder = filter.MakeBuilder();
    for (int repeat = 0; repeat < 1000; ++repeat) {
        builder.Add(keys);
    }
    EXPECT_FALSE(builder.Overflowed());
    filter.FinishProducer(std::move(builder).TakePartial());

    ASSERT_FALSE(filter.UsesBloom());
    EXPECT_EQ(filter.StatsSnapshot().ExactKeys, keys.size());
    ExpectContainsAll(filter, keys);
}

TEST_F(RuntimeFilter, RepeatedKeysAcrossBuildersDoNotConsumeTheCap) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/64);
    filter.SetProducerCount(20);
    auto keys = Hashes(50, 8);
    for (int producer = 0; producer < 20; ++producer) {
        PublishKeys(filter, keys);
    }

    ASSERT_FALSE(filter.UsesBloom());
    EXPECT_EQ(filter.StatsSnapshot().ExactKeys, keys.size());
    ExpectContainsAll(filter, keys);
    EXPECT_LT(Kept(ProbeRuntimeFilter(filter, Hashes(1000, 9))), 2u);
}

TEST_F(RuntimeFilter, PublishesWhenTheLastProducerFinishes) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes);
    filter.SetProducerCount(3);

    std::vector<std::vector<uint64_t>> parts;
    for (uint64_t producer = 0; producer < 3; ++producer) {
        parts.push_back(Hashes(50, producer + 40));
        EXPECT_FALSE(filter.Ready()) << "published before the last producer";
        PublishKeys(filter, parts.back());
    }

    ASSERT_TRUE(filter.Ready());
    for (const auto& part : parts) {
        ExpectContainsAll(filter, part);
    }
    EXPECT_FALSE(RuntimeFilterMayContain(filter, ~parts[0][0]));
}

TEST_F(RuntimeFilter, PublishesOnceUnderContention) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes);
    constexpr size_t Producers = 8;
    constexpr size_t KeysPerProducer = 500;
    filter.SetProducerCount(Producers);

    std::vector<std::thread> workers;
    for (size_t t = 0; t < Producers; ++t) {
        workers.emplace_back([&filter, t] {
            PublishKeys(filter, Hashes(KeysPerProducer, t + 50));
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    ASSERT_TRUE(filter.Ready());
    ASSERT_FALSE(filter.UsesBloom());
    EXPECT_EQ(filter.StatsSnapshot().ExactKeys, Producers * KeysPerProducer);
    for (size_t t = 0; t < Producers; ++t) {
        ExpectContainsAll(filter, Hashes(KeysPerProducer, t + 50));
    }
}

TEST_F(RuntimeFilter, PartialCanBeMergedAfterLeavingTheProducer) {
    TRuntimeFilter filter(Context_, UnknownL2CacheBytes, /*maxKeys=*/8);
    filter.SetProducerCount(2);

    auto first = filter.MakeBuilder();
    first.Add(std::vector<uint64_t>{10});
    auto firstPartial = std::move(first).TakePartial();
    ASSERT_EQ(firstPartial.Hashes, (std::vector<uint64_t>{10}));
    filter.FinishProducer(std::move(firstPartial));
    EXPECT_FALSE(filter.Ready());

    PublishKeys(filter, std::vector<uint64_t>{20});

    ASSERT_TRUE(filter.Ready());
    EXPECT_TRUE(RuntimeFilterMayContain(filter, 10));
    EXPECT_TRUE(RuntimeFilterMayContain(filter, 20));
    EXPECT_FALSE(RuntimeFilterMayContain(filter, 30));
}

// Two fragments with two build lanes each, both probing: each forwards its
// lanes to its own filter and sends their merge to the other, which then
// publishes what one filter of all four lanes does: with no build rows, exact,
// exact lanes over the cap only together, and Bloom lanes.
TEST_F(RuntimeFilter, MergedLanesOfAnotherFragmentPublishLikeTheLanes) {
    constexpr size_t Lanes = 4;
    for (const size_t keysPerLane : {0, 3, 20, 100}) {
        SCOPED_TRACE(keysPerLane);
        auto filter = [&] {
            auto made = std::make_shared<TRuntimeFilter>(
                Context_, UnknownL2CacheBytes, /*maxKeys=*/32, /*bloomBytes=*/4096);
            made->SetProducerCount(Lanes);
            return made;
        };
        const auto whole = filter();
        const auto first = filter();
        const auto second = filter();
        TRuntimeFilterExport firstLanes(first, /*forward=*/true, /*producers=*/2);
        TRuntimeFilterExport secondLanes(second, /*forward=*/true, /*producers=*/2);
        std::vector<uint64_t> keys;
        for (size_t lane = 0; lane < Lanes; ++lane) {
            const auto part = Hashes(keysPerLane, lane + 80);
            keys.insert(keys.end(), part.begin(), part.end());
            auto& lanes = lane < 2 ? firstLanes : secondLanes;
            for (IRuntimeFilterProducer* producer : {static_cast<IRuntimeFilterProducer*>(whole.get()),
                     static_cast<IRuntimeFilterProducer*>(&lanes)}) {
                auto builder = producer->MakeBuilder();
                builder.Add(part);
                builder.KeyRanges() = {{.Min = static_cast<int64_t>(lane), .Max = static_cast<int64_t>(lane * keysPerLane)}};
                auto partial = std::move(builder).TakePartial();
                EXPECT_EQ(partial.ExactSetOverflowed, keysPerLane == 100);
                producer->FinishProducer(std::move(partial));
            }
        }
        EXPECT_TRUE(firstLanes.Complete());
        EXPECT_EQ(firstLanes.Merged().Producers, 2u);
        EXPECT_FALSE(first->Ready());
        first->FinishProducer(secondLanes.Merged());
        second->FinishProducer(firstLanes.Merged());

        const auto probes = Hashes(20000, 99);
        for (const auto& merged : {first, second}) {
            ASSERT_TRUE(merged->Ready());
            EXPECT_EQ(merged->UsesBloom(), keysPerLane >= 20);
            const auto stats = merged->StatsSnapshot();
            EXPECT_EQ(stats.BuildRows, keys.size());
            EXPECT_EQ(stats.ExactKeys, whole->StatsSnapshot().ExactKeys);
            EXPECT_EQ(stats.BloomSetBits, whole->StatsSnapshot().BloomSetBits);
            ExpectContainsAll(*merged, keys);
            EXPECT_EQ(Flags(ProbeRuntimeFilter(*merged, probes)), Flags(ProbeRuntimeFilter(*whole, probes)));
            ASSERT_EQ(merged->KeyRanges().size(), 1u);
            EXPECT_EQ(merged->KeyRanges()[0].Min, 0);
            EXPECT_EQ(merged->KeyRanges()[0].Max, static_cast<int64_t>(3 * keysPerLane));
        }
    }
}

// The published range of a key covers those of every producer, a producer that
// saw no key included; one producer without ranges leaves the filter none.
TEST_F(RuntimeFilter, KeyRangesCoverEveryProducer) {
    for (const bool everyLaneTracks : {true, false}) {
        SCOPED_TRACE(everyLaneTracks);
        TRuntimeFilter filter(Context_, UnknownL2CacheBytes);
        filter.SetProducerCount(3);
        for (int64_t lane = 0; lane < 3; ++lane) {
            EXPECT_TRUE(filter.KeyRanges().empty());
            auto builder = filter.MakeBuilder();
            if (everyLaneTracks || lane != 1) {
                builder.KeyRanges().resize(2);
            }
            if (lane != 2 && !builder.KeyRanges().empty()) {
                builder.KeyRanges()[0] = {.Min = lane * 10 - 5, .Max = lane * 10};
            }
            filter.FinishProducer(std::move(builder).TakePartial());
        }
        ASSERT_TRUE(filter.Ready());
        if (!everyLaneTracks) {
            EXPECT_TRUE(filter.KeyRanges().empty());
            continue;
        }
        ASSERT_EQ(filter.KeyRanges().size(), 2u);
        EXPECT_EQ(filter.KeyRanges()[0].Min, -5);
        EXPECT_EQ(filter.KeyRanges()[0].Max, 10);
        EXPECT_GT(filter.KeyRanges()[1].Min, filter.KeyRanges()[1].Max);
    }
}

// Without forwarding, the export only merges: the fragment does not probe.
TEST_F(RuntimeFilter, ExportKeepsTheMergeWithoutForwarding) {
    auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes, /*maxKeys=*/8);
    TRuntimeFilterExport lanes(filter, /*forward=*/false, /*producers=*/2);
    for (uint64_t key : {11, 22}) {
        EXPECT_FALSE(lanes.Complete());
        auto builder = lanes.MakeBuilder();
        builder.Add({&key, 1});
        lanes.FinishProducer(std::move(builder).TakePartial());
    }
    EXPECT_TRUE(lanes.Complete());
    EXPECT_FALSE(filter->Ready());
    const auto merged = lanes.Merged();
    EXPECT_EQ(merged.Hashes, (std::vector<uint64_t>{11, 22}));
    EXPECT_EQ(merged.BuildRows, 2u);
    EXPECT_EQ(merged.Producers, 2u);
}

// An overflowed lane leaves its keys in the shared Bloom of the filter, which a
// non-probing fragment does not publish: the merge takes those words, the Bloom
// one builder makes of the lane's keys.
TEST_F(RuntimeFilter, ExportWithoutForwardingTakesTheSharedBloom) {
    auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/4096);
    TRuntimeFilterExport lanes(filter, /*forward=*/false, /*producers=*/2);
    const auto overflowing = Hashes(300, 110);
    const auto exact = Hashes(3, 111);
    for (const auto* keys : {&overflowing, &exact}) {
        auto builder = lanes.MakeBuilder();
        builder.Add(*keys);
        lanes.FinishProducer(std::move(builder).TakePartial());
    }
    ASSERT_TRUE(lanes.Complete());
    EXPECT_FALSE(filter->Ready());

    const auto merged = lanes.Merged();
    EXPECT_FALSE(merged.Bloom);
    EXPECT_TRUE(merged.ExactSetOverflowed);
    EXPECT_EQ(merged.Hashes, exact);
    EXPECT_EQ(merged.BuildRows, overflowing.size() + exact.size());
    EXPECT_EQ(merged.BloomWords,
        BloomWords(BuildPartial(/*maxKeys=*/8, /*bloomBytes=*/4096, overflowing, overflowing.size())));

    // A probing fragment publishes every key from it.
    TRuntimeFilter remote(Context_, UnknownL2CacheBytes, /*maxKeys=*/8, /*bloomBytes=*/4096);
    remote.SetProducerCount(2);
    remote.FinishProducer(TRuntimeFilterPartial(merged));
    ASSERT_TRUE(remote.UsesBloom());
    ExpectContainsAll(remote, overflowing);
    ExpectContainsAll(remote, exact);
}

TEST_F(RuntimeFilter, LocalBindingKeepsProducerAndProbeInSync) {
    TLocalRuntimeFilterBindingFactory factory;
    auto binding = factory.Create(/*id=*/7, /*producerCount=*/2,
        TRuntimeFilter::DefaultBloomBytes, Context_);
    ASSERT_TRUE(binding.Producer);
    ASSERT_TRUE(binding.Probe);

    for (uint64_t key : {11, 22}) {
        auto builder = binding.Producer->MakeBuilder();
        builder.Add({&key, 1});
        binding.Producer->FinishProducer(std::move(builder).TakePartial());
        if (key == 11) {
            EXPECT_TRUE(RuntimeFilterMayContain(*binding.Probe, 33));
        }
    }
    EXPECT_TRUE(RuntimeFilterMayContain(*binding.Probe, 11));
    EXPECT_TRUE(RuntimeFilterMayContain(*binding.Probe, 22));
    EXPECT_FALSE(RuntimeFilterMayContain(*binding.Probe, 33));
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer llvmInit;
    return RUN_ALL_TESTS();
}
