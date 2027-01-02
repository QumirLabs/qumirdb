#include <gtest/gtest.h>

#include "runtime_filter_test_util.h"
#include "test_types.h"
#include "expected_result.h"
#include "test_util.h"
#include "test_worker_pool.h"

#include <qdb/scheduler/channel.h>
#include <qdb/scheduler/connection.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/port.h>
#include <qdb/scheduler/tasks/cte_spool.h>
#include <qdb/scheduler/tasks/runtime_adapter.h>
#include <qdb/scheduler/impl/single_threaded_scheduler.h>
#include <qdb/scheduler/impl/threaded_scheduler.h>

#include <qumir/codegen/llvm/llvm_initializer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace NQdb;
using namespace NQdb::NScheduler;
using NQdb::NTest::UnknownL2CacheBytes;

namespace {

class SchedulerRuntimeFilter : public NTest::TRuntimeFilterTest {};

// Gives `consumer` a dependency edge from each producer.
void AddDependencies(TTaskNode& consumer, std::vector<TTaskEdge>& edges, std::initializer_list<TTaskNode*> producers) {
    edges.reserve(producers.size());
    for (auto* producer : producers) {
        consumer.Inbound.push_back(&edges.emplace_back(TTaskEdge{
            .Src = producer, .Dst = &consumer, .Kind = ETaskEdgeKind::Dependency}));
    }
}

TEST_F(SchedulerRuntimeFilter, AuxInputWaitsForAllProducers) {
    auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes, 16, 1024);
    filter->SetProducerCount(2);
    TTaskNode first;
    TTaskNode second;
    TTaskNode consumer;
    std::vector<TTaskEdge> edges;
    AddDependencies(consumer, edges, {&first, &second});
    TAuxInput input;
    input.AddFilter(filter);
    input.SetConsumer(consumer);

    EXPECT_EQ(input.Poll(), EAuxInputStatus::NeedProducer);
    first.State.store(ETaskState::Queued);
    EXPECT_EQ(input.Poll(), EAuxInputStatus::NeedProducer);
    second.State.store(ETaskState::Queued);
    EXPECT_EQ(input.Poll(), EAuxInputStatus::Waiting);

    filter->FinishProducer(std::move(filter->MakeBuilder()).TakePartial());
    first.State.store(ETaskState::Finished);
    EXPECT_EQ(input.Poll(), EAuxInputStatus::Waiting);
    filter->FinishProducer(std::move(filter->MakeBuilder()).TakePartial());
    second.State.store(ETaskState::Finished);
    EXPECT_EQ(input.Poll(), EAuxInputStatus::Ready);
}

TEST_F(SchedulerRuntimeFilter, FilterDependencyNotifiesOnlyOnPublication) {
    auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes, 16, 1024);
    TTaskNode producer;
    TTaskNode node;
    std::vector<TTaskEdge> edges;
    AddDependencies(node, edges, {&producer});
    TRuntimeFilterTask consumer({}, {});
    consumer.Filter().Bind(0, {.Probe = filter}, node);
    TTaskEdge dependency{.Kind = ETaskEdgeKind::Dependency};

    EXPECT_FALSE(consumer.TryNotifyDependency());
    EXPECT_TRUE(consumer.WantsInput(dependency));
    producer.State.store(ETaskState::Queued);
    EXPECT_FALSE(consumer.WantsInput(dependency));
    filter->FinishProducer(std::move(filter->MakeBuilder()).TakePartial());
    producer.State.store(ETaskState::Finished);
    EXPECT_TRUE(consumer.TryNotifyDependency());
    EXPECT_FALSE(consumer.TryNotifyDependency());
}

TEST_F(SchedulerRuntimeFilter, MissingFilterPublicationFailsInExecute) {
    auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes, 16, 1024);
    TTaskNode producer;
    producer.State.store(ETaskState::Finished);
    TTaskNode node;
    std::vector<TTaskEdge> edges;
    AddDependencies(node, edges, {&producer});
    TRuntimeFilterTask consumer({}, {});
    consumer.Filter().Bind(0, {.Probe = filter}, node);
    TTaskEdge dependency{.Kind = ETaskEdgeKind::Dependency};

    EXPECT_EQ(consumer.Filter().AuxInput().Poll(), EAuxInputStatus::Failed);
    EXPECT_FALSE(consumer.WantsInput(dependency));
    EXPECT_TRUE(consumer.TryNotifyDependency());
    EXPECT_THROW(consumer.Execute(), std::logic_error);
}

uint64_t MixKey(int64_t key) {
    return static_cast<uint64_t>(key) * 0x9e3779b97f4a7c15ull + 1;
}

// A published filter of the mixed keys.
std::shared_ptr<TRuntimeFilter> KeyFilter(const std::shared_ptr<TRuntimeContext>& context, std::span<const int64_t> keys) {
    auto filter = std::make_shared<TRuntimeFilter>(context, UnknownL2CacheBytes);
    std::vector<uint64_t> hashes;
    for (const auto key : keys) {
        hashes.push_back(MixKey(key));
    }
    auto builder = filter->MakeBuilder();
    builder.Add(hashes);
    filter->FinishProducer(std::move(builder).TakePartial());
    return filter;
}

// The stage of a scan filter that probes `filter` with the mixed keys of column `column`.
TScanFilter::TStage KeyStage(std::shared_ptr<TRuntimeFilter> filter, int64_t column, bool keepHash = false) {
    return {
        .Hash = [column](TRowSet* rows, uint64_t* hashes) {
            const auto* keys = reinterpret_cast<const int64_t*>(rows->Columns[column].Data);
            for (int64_t i = 0; i < rows->RowCount; ++i) {
                hashes[i] = MixKey(keys[i]);
            }
            return true;
        },
        .KeyColumns = {column},
        .Probe = std::move(filter),
        .KeepHash = keepHash,
    };
}

// Runs `filter` over a batch of the two key columns; the selection and hashes of the
// batch, or none when the filter passes it.
struct TFilteredBatch {
    bool Filtered = false;
    size_t Kept = 0;
    std::vector<uint8_t> Selection;
    std::vector<uint64_t> Hashes;
};

TFilteredBatch FilterKeys(TScanFilter& filter, std::vector<int64_t> first, std::vector<int64_t> second,
    const uint8_t* selection = nullptr)
{
    const auto rows = static_cast<int64_t>(first.size());
    TFilteredBatch result;
    result.Filtered = filter.Begin(static_cast<size_t>(rows), selection);
    if (!result.Filtered) {
        return result;
    }
    TColumn columns[2] = {
        {.Data = reinterpret_cast<char*>(first.data())},
        {.Data = reinterpret_cast<char*>(second.data())},
    };
    TRowSet rowSet{
        .ColumnCount = 2,
        .RowCount = rows,
        .Columns = columns,
        .Selection = const_cast<uint8_t*>(selection),
    };
    result.Kept = filter.Filter(rowSet);
    if (!result.Kept) {
        return result;
    }
    // A scan decodes its other columns for this selection before it attaches it.
    const uint8_t* kept = filter.Selection();
    result.Selection.assign(kept, kept + rows);
    TRowSet batch{.RowCount = rows, .RefCount = 1};
    filter.Attach(batch);
    EXPECT_EQ(batch.Selection, kept);
    if (batch.Hash) {
        result.Hashes.assign(batch.Hash, batch.Hash + rows);
    }
    Release(&batch);
    return result;
}

// A scan's filters chain over its batch: a stage probes only the rows the stages before it
// kept and counts only those, and the rows go on with the hashes of the KeepHash stage. When
// it is paused, they go on without hashes, and a batch no row passes is dropped
// without reaching the stages after, which spend no pause on it.
TEST_F(SchedulerRuntimeFilter, ScanFilterChainsItsStages) {
    constexpr int64_t rows = 40000;
    std::vector<int64_t> quarter;
    std::vector<int64_t> all;
    for (int64_t key = 0; key < rows; ++key) {
        all.push_back(key);
        if (key % 4 == 0) {
            quarter.push_back(key);
        }
    }
    // The first stage keeps a quarter of the keys of column 0, the second every key of
    // column 1: a weak filter, which its pause policy stops probing after a sample.
    auto strong = KeyFilter(Context_, quarter);
    auto every = KeyFilter(Context_, all);
    TTaskNode consumer;
    TScanFilter filter(2);
    filter.Bind(0, KeyStage(strong, 0), consumer);
    filter.Bind(1, KeyStage(every, 1, true), consumer);
    EXPECT_EQ(std::vector<int64_t>(filter.Columns().begin(), filter.Columns().end()), (std::vector<int64_t>{0, 1}));

    std::vector<int64_t> first(all);
    std::vector<int64_t> second(all.rbegin(), all.rend());
    std::vector<uint8_t> expected(rows);
    std::vector<uint64_t> firstHashes;
    for (const auto key : first) {
        firstHashes.push_back(MixKey(key));
    }
    // A state of its own: the masks the test expects are not counted.
    TRuntimeFilterProbeState scratch;
    strong->MayContainBatch(firstHashes, expected, scratch, firstHashes.size());
    const auto kept = static_cast<size_t>(std::ranges::count_if(expected, [](uint8_t v) { return v != 0; }));
    ASSERT_GE(kept, static_cast<size_t>(rows / 4));
    // Keys the first stage rejects, for a batch that drops there.
    std::vector<int64_t> rejected;
    {
        std::vector<uint64_t> hashes;
        for (int64_t i = 0; i < rows; ++i) {
            hashes.push_back(MixKey(4 * rows + 4 * i + 1));
        }
        std::vector<uint8_t> mask(rows);
        strong->MayContainBatch(hashes, mask, scratch, hashes.size());
        for (int64_t i = 0; i < rows; ++i) {
            if (!mask[static_cast<size_t>(i)]) {
                rejected.push_back(4 * rows + 4 * i + 1);
            }
        }
    }
    ASSERT_FALSE(rejected.empty());
    const std::vector<int64_t> rejectedSecond(second.begin(), second.begin() + static_cast<ptrdiff_t>(rejected.size()));

    // The second stage sees the kept rows of each batch; its policy counts them, a sample of
    // six scan batches of rows and a pause of four.
    const auto policyBatches = [&](size_t count) {
        return (count * TRuntimeFilterProbeState::PolicyBatchRows + kept - 1) / kept;
    };
    const size_t sampleBatches = policyBatches(6);
    const size_t batches = sampleBatches + policyBatches(4) + 1;
    size_t pausedBatches = 0;
    for (size_t batch = 0; batch < batches; ++batch) {
        SCOPED_TRACE(batch);
        if (batch == sampleBatches + 1) {
            // While the second stage pauses.
            const auto before = every->StatsSnapshot();
            const auto dropped = FilterKeys(filter, rejected, rejectedSecond);
            ASSERT_TRUE(dropped.Filtered);
            EXPECT_EQ(dropped.Kept, 0u);
            EXPECT_TRUE(dropped.Selection.empty());
            EXPECT_EQ(every->StatsSnapshot().ProbeRows, before.ProbeRows);
        }
        const auto result = FilterKeys(filter, first, second);
        ASSERT_TRUE(result.Filtered);
        ASSERT_EQ(result.Kept, kept);
        for (int64_t i = 0; i < rows; ++i) {
            ASSERT_EQ(result.Selection[static_cast<size_t>(i)] != 0, expected[static_cast<size_t>(i)] != 0) << i;
        }
        if (result.Hashes.empty()) {
            ++pausedBatches;
            continue;
        }
        for (int64_t i = 0; i < rows; ++i) {
            if (result.Selection[static_cast<size_t>(i)]) {
                ASSERT_EQ(result.Hashes[static_cast<size_t>(i)], MixKey(second[static_cast<size_t>(i)])) << i;
            }
        }
    }
    // The weak sample pauses the batches after it, the dropped batch aside.
    EXPECT_EQ(pausedBatches, policyBatches(4));
    const auto strongStats = strong->StatsSnapshot();
    const auto everyStats = every->StatsSnapshot();
    EXPECT_EQ(strongStats.ProbeRows, batches * rows + rejected.size());
    EXPECT_EQ(strongStats.RejectedRows, batches * (rows - kept) + rejected.size());
    // The second stage sees only the rows the first kept, probed or paused.
    EXPECT_EQ(everyStats.ProbeRows, batches * kept);
    EXPECT_EQ(everyStats.PausedProbeRows, pausedBatches * kept);
    EXPECT_EQ(everyStats.SkippedProbeRows, pausedBatches * kept);
    EXPECT_EQ(everyStats.RejectedRows, 0u);

    // A batch selected on the way in counts its selected rows.
    std::vector<uint8_t> half(rows, 0);
    std::fill(half.begin(), half.begin() + rows / 2, 1);
    const auto before = strong->StatsSnapshot().ProbeRows;
    const auto selected = FilterKeys(filter, first, second, half.data());
    ASSERT_TRUE(selected.Filtered);
    EXPECT_EQ(strong->StatsSnapshot().ProbeRows - before, static_cast<uint64_t>(rows / 2));
    for (int64_t i = rows / 2; i < rows; ++i) {
        ASSERT_EQ(selected.Selection[static_cast<size_t>(i)], 0) << i;
    }

    // The hashes of an earlier stage hold for the rows that the stages after it leave.
    TScanFilter keepsFirst(2);
    keepsFirst.Bind(0, KeyStage(every, 0, true), consumer);
    keepsFirst.Bind(1, KeyStage(strong, 1), consumer);
    const auto early = FilterKeys(keepsFirst, second, first);
    ASSERT_EQ(early.Kept, kept);
    ASSERT_FALSE(early.Hashes.empty());
    for (int64_t i = 0; i < rows; ++i) {
        ASSERT_EQ(early.Selection[static_cast<size_t>(i)] != 0, expected[static_cast<size_t>(i)] != 0) << i;
        if (early.Selection[static_cast<size_t>(i)]) {
            ASSERT_EQ(early.Hashes[static_cast<size_t>(i)], MixKey(second[static_cast<size_t>(i)])) << i;
        }
    }

    // A filter not published yet passes a batch on and counts its selected rows.
    auto unpublished = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes);
    TScanFilter passing(1);
    passing.Bind(0, KeyStage(unpublished, 0), consumer);
    EXPECT_FALSE(FilterKeys(passing, first, second, half.data()).Filtered);
    EXPECT_EQ(unpublished->StatsSnapshot().ProbeRows, static_cast<uint64_t>(rows / 2));
    EXPECT_EQ(unpublished->StatsSnapshot().SkippedProbeRows, static_cast<uint64_t>(rows / 2));
}

// A scan that probes the filters of two joins waits on the build lanes of both, which finish
// at different times: it reads nothing until the last filter publishes, and wakes once.
TEST_F(SchedulerRuntimeFilter, ScanWaitsForTheLastOfItsFilters) {
    auto first = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes, 16, 1024);
    auto second = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes, 16, 1024);
    TTaskNode firstBuild;
    TTaskNode secondBuild;
    TTaskNode node;
    std::vector<TTaskEdge> edges;
    AddDependencies(node, edges, {&firstBuild, &secondBuild});
    auto filter = std::make_shared<TScanFilter>(2);
    filter->Bind(0, KeyStage(first, 0), node);
    filter->Bind(1, KeyStage(second, 1), node);
    auto read = std::make_shared<bool>(false);
    TSourceTask scan(std::make_shared<TSourceCode>([](void* state, TRowSet&) {
        *static_cast<bool*>(state) = true;
        return ETaskResult::FINISHED;
    }), read, TOutputPort{}, filter);
    TTaskEdge dependency{.Kind = ETaskEdgeKind::Dependency};

    EXPECT_TRUE(scan.WantsInput(dependency));
    firstBuild.State.store(ETaskState::Queued);
    secondBuild.State.store(ETaskState::Queued);
    EXPECT_FALSE(scan.WantsInput(dependency));
    EXPECT_FALSE(scan.TryNotifyDependency());
    EXPECT_EQ(scan.Execute(), ETaskResult::NEED_DATA);

    first->FinishProducer(std::move(first->MakeBuilder()).TakePartial());
    firstBuild.State.store(ETaskState::Finished);
    EXPECT_FALSE(scan.TryNotifyDependency());
    EXPECT_EQ(scan.Execute(), ETaskResult::NEED_DATA);
    EXPECT_FALSE(*read);

    second->FinishProducer(std::move(second->MakeBuilder()).TakePartial());
    secondBuild.State.store(ETaskState::Finished);
    EXPECT_TRUE(scan.TryNotifyDependency());
    EXPECT_FALSE(scan.TryNotifyDependency());
    EXPECT_EQ(filter->AuxInput().Poll(), EAuxInputStatus::Ready);
    EXPECT_FALSE(*read);
}

// The batches a scan's filters drop whole come to the source task empty: none reaches its
// output, a run answers OK only when it pushes a batch, and the task still ends.
TEST(SchedulerRuntimeAdapter, SourceTaskReadsOnPastDroppedBatches) {
    // Dropped, kept, dropped, then the end.
    auto calls = std::make_shared<int>(0);
    auto code = std::make_shared<TSourceCode>([](void* state, TRowSet& rowSet) {
        const int call = (*static_cast<int*>(state))++;
        if (call == 3) {
            return ETaskResult::FINISHED;
        }
        rowSet = TRowSet{.RowCount = call == 1 ? 1 : 0, .RefCount = 1};
        return ETaskResult::OK;
    });
    TOneToOneConnection connection;
    connection.Resize(1, 1);
    TSourceTask source(code, calls, TOutputPort{.Connection = &connection});
    TRowSet rowSet{};

    EXPECT_EQ(source.Execute(), ETaskResult::OK);
    EXPECT_EQ(*calls, 2);
    ASSERT_EQ(connection.Fetch(0, rowSet), EFetchResult::OK);
    EXPECT_EQ(rowSet.RowCount, 1);
    EXPECT_EQ(connection.Fetch(0, rowSet), EFetchResult::NO_DATA);
    EXPECT_EQ(source.Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(*calls, 4);
    EXPECT_EQ(connection.Fetch(0, rowSet), EFetchResult::FINISHED);
}

TEST(SchedulerRuntimeAdapter, SourceTaskWaitsAfterADroppedBatch) {
    // Dropped, then waiting, then kept, then the end.
    auto calls = std::make_shared<int>(0);
    auto code = std::make_shared<TSourceCode>([](void* state, TRowSet& rowSet) {
        const int call = (*static_cast<int*>(state))++;
        if (call == 1) {
            return ETaskResult::WAITING;
        }
        if (call == 3) {
            return ETaskResult::FINISHED;
        }
        rowSet = TRowSet{.RowCount = call == 2 ? 1 : 0, .RefCount = 1};
        return ETaskResult::OK;
    });
    TOneToOneConnection connection;
    connection.Resize(1, 1);
    TSourceTask source(code, calls, TOutputPort{.Connection = &connection});
    TRowSet rowSet{};

    EXPECT_EQ(source.Execute(), ETaskResult::WAITING);
    EXPECT_EQ(*calls, 2);
    EXPECT_EQ(connection.Fetch(0, rowSet), EFetchResult::NO_DATA);
    EXPECT_EQ(source.Execute(), ETaskResult::OK);
    EXPECT_EQ(*calls, 3);
    ASSERT_EQ(connection.Fetch(0, rowSet), EFetchResult::OK);
    EXPECT_EQ(rowSet.RowCount, 1);
    EXPECT_EQ(source.Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(connection.Fetch(0, rowSet), EFetchResult::FINISHED);
}

// A stream source: each call hands out a batch of `Rows` rows, or waits for none, and
// then vouches for the times below `Watermark`, idle or not.
struct TStreamCall {
    int64_t Rows = 0;
    uint64_t Watermark = 0;
    bool Idle = false;
};

struct TStreamState {
    std::vector<TStreamCall> Calls;
    size_t Next = 0;
    uint64_t Watermark = 0;
    bool Idle = false;
};

std::shared_ptr<TSourceCode> StreamCode() {
    auto code = std::make_shared<TSourceCode>([](void* raw, TRowSet& rowSet) {
        auto& stream = *static_cast<TStreamState*>(raw);
        if (stream.Next == stream.Calls.size()) {
            return ETaskResult::FINISHED;
        }
        const auto call = stream.Calls[stream.Next++];
        stream.Watermark = call.Watermark;
        stream.Idle = call.Idle;
        if (!call.Rows) {
            return ETaskResult::WAITING;
        }
        rowSet = TRowSet{.RowCount = call.Rows, .RefCount = 1};
        return ETaskResult::OK;
    });
    code->Watermark = [](void* raw) {
        const auto& stream = *static_cast<TStreamState*>(raw);
        return TWatermark{.Tag = stream.Idle ? TWatermark::IdleTag : TWatermark::ActiveTag, .Time = stream.Watermark};
    };
    return code;
}

// The watermark of a batch follows it, and one that rises while the source waits goes
// out before the wait: a run that sent one answers OK, which wakes the consumer.
TEST(SchedulerRuntimeAdapter, SourceTaskSendsItsWatermarkAfterTheRowsAndBeforeAWait) {
    auto stream = std::make_shared<TStreamState>(TStreamState{
        .Calls = {{.Rows = 2, .Watermark = 10}, {.Watermark = 20}, {.Watermark = 20}, {.Rows = 3, .Watermark = 30}},
    });
    TOneToOneConnection connection(8);
    TSourceTask source(StreamCode(), stream, TOutputPort{.Connection = &connection});

    EXPECT_EQ(source.Execute(), ETaskResult::OK);
    EXPECT_EQ(source.Execute(), ETaskResult::OK);
    EXPECT_EQ(source.Execute(), ETaskResult::WAITING);
    EXPECT_EQ(source.Execute(), ETaskResult::OK);
    EXPECT_EQ(source.Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(LaneItems(connection), (std::vector<std::string>{"r2", "w10", "w20", "r3", "w30"}));
}

// Rows end an idle mark at the consumer, so the source sends the next one though its time has
// not moved: the source went idle again before its next run.
TEST(SchedulerRuntimeAdapter, SourceTaskSendsAnIdleMarkAgainAfterRows) {
    auto stream = std::make_shared<TStreamState>(TStreamState{
        .Calls = {{.Watermark = 10, .Idle = true}, {.Rows = 1, .Watermark = 10, .Idle = true},
            {.Watermark = 10, .Idle = true}},
    });
    TOneToOneConnection connection(8);
    TSourceTask source(StreamCode(), stream, TOutputPort{.Connection = &connection});

    EXPECT_EQ(source.Execute(), ETaskResult::OK);
    EXPECT_EQ(source.Execute(), ETaskResult::OK);
    EXPECT_EQ(source.Execute(), ETaskResult::OK);
    EXPECT_EQ(source.Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(LaneItems(connection), (std::vector<std::string>{"i10", "r1", "i10"}));
}

// A blocked source sends the watermark it vouches for when the lane frees, not the ones
// it passed while blocked.
TEST(SchedulerRuntimeAdapter, SourceTaskSendsTheLatestWatermarkAfterABlock) {
    auto stream = std::make_shared<TStreamState>(TStreamState{
        .Calls = {{.Rows = 2, .Watermark = 10}, {.Rows = 3, .Watermark = 20}},
    });
    TOneToOneConnection connection(1);
    TSourceTask source(StreamCode(), stream, TOutputPort{.Connection = &connection});

    EXPECT_EQ(source.Execute(), ETaskResult::OK);
    EXPECT_EQ(source.Execute(), ETaskResult::BLOCKED_OUTPUT);
    stream->Watermark = 15;
    EXPECT_EQ(LaneItems(connection), (std::vector<std::string>{"r2"}));
    EXPECT_EQ(source.Execute(), ETaskResult::BLOCKED_OUTPUT);
    EXPECT_EQ(LaneItems(connection), (std::vector<std::string>{"w15"}));
    EXPECT_EQ(source.Execute(), ETaskResult::OK);
    EXPECT_EQ(LaneItems(connection), (std::vector<std::string>{"r3"}));
    EXPECT_EQ(source.Execute(), ETaskResult::BLOCKED_OUTPUT);
    EXPECT_EQ(LaneItems(connection), (std::vector<std::string>{"w20"}));
    EXPECT_EQ(source.Execute(), ETaskResult::FINISHED);
}

TRuntimeFilterPartial KeyPartial(const IRuntimeFilterProducer& producer, uint64_t key) {
    auto builder = producer.MakeBuilder();
    builder.Add({&key, 1});
    return std::move(builder).TakePartial();
}

TEST_F(SchedulerRuntimeFilter, FilterSinkSendsTheMergeOnceEveryProducerDelivered) {
    auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes, 16, 1024);
    filter->SetProducerCount(3);
    auto lanes = std::make_shared<TRuntimeFilterExport>(filter, /*forward=*/false, /*producers=*/2);
    TTaskNode first;
    TTaskNode second;
    TTaskNode node;
    std::vector<TTaskEdge> edges;
    AddDependencies(node, edges, {&first, &second});
    TRuntimeFilterSinkTask sink(lanes);
    sink.BindNode(node);
    std::vector<TRuntimeFilterPartial> sent;
    sink.BindCode(std::make_shared<TRuntimeFilterSinkCode>([](void* state, TRuntimeFilterPartial&& partial) {
        static_cast<std::vector<TRuntimeFilterPartial>*>(state)->push_back(std::move(partial));
    }), std::shared_ptr<void>(std::shared_ptr<void>{}, &sent));
    TTaskEdge dependency{.Kind = ETaskEdgeKind::Dependency};

    // It pulls idle producers, then waits for their partials, not for them to finish.
    EXPECT_TRUE(sink.WantsInput(dependency));
    EXPECT_EQ(sink.Execute(), ETaskResult::NEED_DATA);
    first.State.store(ETaskState::Queued);
    second.State.store(ETaskState::Running);
    EXPECT_FALSE(sink.WantsInput(dependency));
    EXPECT_EQ(sink.Execute(), ETaskResult::NEED_DATA);
    lanes->FinishProducer(KeyPartial(*lanes, 11));
    first.State.store(ETaskState::Finished);
    EXPECT_FALSE(sink.TryNotifyDependency());
    EXPECT_EQ(sink.Execute(), ETaskResult::NEED_DATA);
    lanes->FinishProducer(KeyPartial(*lanes, 22));
    EXPECT_TRUE(sink.TryNotifyDependency());
    EXPECT_FALSE(sink.TryNotifyDependency());
    EXPECT_TRUE(sent.empty());

    EXPECT_EQ(sink.Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(sink.Execute(), ETaskResult::FINISHED);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].Hashes, (std::vector<uint64_t>{11, 22}));
    EXPECT_EQ(sent[0].Producers, 2u);
    EXPECT_FALSE(filter->Ready());
}

// A worker abandons a lane while another one runs it, and the lane still delivers
// and finishes before the sink runs. The sink's one wake went to the abandonment;
// if this run waited, the wake of the second lane's later abandonment would be lost.
TEST_F(SchedulerRuntimeFilter, FilterSinkPassesAllAfterAnAbandonedLaneFinishes) {
    auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes);
    filter->SetProducerCount(2);
    auto lanes = std::make_shared<TRuntimeFilterExport>(filter, /*forward=*/false, /*producers=*/2);
    TTaskNode first;
    TTaskNode second;
    TTaskNode node;
    std::vector<TTaskEdge> edges;
    AddDependencies(node, edges, {&first, &second});
    TRuntimeFilterSinkTask sink(lanes);
    sink.BindNode(node);
    std::vector<TRuntimeFilterPartial> sent;
    sink.BindCode(std::make_shared<TRuntimeFilterSinkCode>([](void* state, TRuntimeFilterPartial&& partial) {
        static_cast<std::vector<TRuntimeFilterPartial>*>(state)->push_back(std::move(partial));
    }), std::shared_ptr<void>(std::shared_ptr<void>{}, &sent));

    first.State.store(ETaskState::Running);
    first.Retired.store(true);
    EXPECT_TRUE(sink.TryNotifyDependency());
    lanes->FinishProducer(KeyPartial(*lanes, 11));
    first.State.store(ETaskState::Finished);
    EXPECT_FALSE(sink.TryNotifyDependency());

    EXPECT_EQ(sink.Execute(), ETaskResult::FINISHED);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].Producers, 2u);
    filter->FinishProducer(std::move(sent[0]));
    ASSERT_TRUE(filter->Ready());
    for (uint64_t key : {11, 22}) {
        EXPECT_TRUE(NTest::RuntimeFilterMayContain(*filter, key)) << key;
    }
}

TEST_F(SchedulerRuntimeFilter, FilterSourceHandsTheArrivedPartialToItsFilter) {
    auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes, 16, 1024);
    filter->SetProducerCount(3);
    TRuntimeFilterSourceTask source(filter);
    std::optional<TRuntimeFilterPartial> inbox;
    source.BindCode(std::make_shared<TRuntimeFilterSourceCode>([](void* state, TRuntimeFilterPartial& partial) {
        auto& arrived = *static_cast<std::optional<TRuntimeFilterPartial>*>(state);
        if (!arrived) {
            return false;
        }
        partial = std::move(*arrived);
        arrived.reset();
        return true;
    }), std::shared_ptr<void>(std::shared_ptr<void>{}, &inbox));

    EXPECT_EQ(source.Execute(), ETaskResult::WAITING);
    filter->FinishProducer(KeyPartial(*filter, 11));
    // The other fragment's two lanes arrive as one partial.
    TRuntimeFilterExport remote(filter, /*forward=*/false, /*producers=*/2);
    remote.FinishProducer(KeyPartial(*filter, 22));
    remote.FinishProducer(KeyPartial(*filter, 33));
    inbox = remote.Merged();
    EXPECT_FALSE(filter->Ready());
    EXPECT_EQ(source.Execute(), ETaskResult::FINISHED);
    ASSERT_TRUE(filter->Ready());
    EXPECT_EQ(source.Execute(), ETaskResult::FINISHED);
    for (uint64_t key : {11, 22, 33}) {
        EXPECT_TRUE(NTest::RuntimeFilterMayContain(*filter, key)) << key;
    }
    EXPECT_FALSE(NTest::RuntimeFilterMayContain(*filter, 44));
}

struct TSourceState {
    int Next = 0;
    int End = 0;
};

struct TCallsState : ITaskState {
    int Calls = 0;
};

struct TSinkState {
    int Rows = 0;
    int Batches = 0;
};

struct TLeftOnlyState : ITaskState {
    bool LeftDone = false;
};

struct TInt64RowSetData {
    std::vector<int64_t> Values;
    std::vector<TColumn> Columns;
    std::atomic<int>* DestroyCount = nullptr;
};

void DestroyInt64RowSet(TRowSet* rowSet) {
    auto* data = static_cast<TInt64RowSetData*>(rowSet->Private);
    data->DestroyCount->fetch_add(1, std::memory_order_relaxed);
    delete data;
}

TRowSet MakeInt64RowSet(std::vector<int64_t> values,
    std::atomic<int>* destroyCount)
{
    auto* data = new TInt64RowSetData;
    data->Values = std::move(values);
    data->Columns.push_back(TColumn{
        .Data = reinterpret_cast<char*>(data->Values.data()),
        .Mask = nullptr,
        .Offsets = nullptr,
        .OffsetWidth = 0,
    });
    data->DestroyCount = destroyCount;
    return TRowSet{
        .ColumnCount = 1,
        .RowCount = static_cast<int64_t>(data->Values.size()),
        .Columns = data->Columns.data(),
        .Selection = nullptr,
        .Destroy = DestroyInt64RowSet,
        .Private = data,
        .RefCount = 1,
    };
}

struct TWaitingStream {
    std::atomic<bool> Release = false;
    int Calls = 0;
    uint64_t Watermark = 0;
};

// Stops at its first watermark. It sleeps before it takes the first batch, so that the task
// before it finds its output full when it takes the watermark behind that batch.
class TWatermarkProbe final : public ITask {
public:
    TWatermarkProbe(TInputPort input, std::atomic<uint64_t>& seen)
        : Input_(input)
        , Seen_(seen)
    {}

    ETaskResult Execute() override
    {
        // The first run starts the tasks before it, and the first batch brings the second.
        if (++Runs_ == 2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        TRowSet rowSet{};
        TWatermark watermark;
        const auto fetch = Input_.Fetch(rowSet, watermark);
        if (fetch == EFetchResult::OK) {
            Release(&rowSet);
            return ETaskResult::OK;
        }
        if (fetch == EFetchResult::WATERMARK) {
            Seen_.store(watermark.Time, std::memory_order_release);
            return ETaskResult::FINISHED;
        }
        return fetch == EFetchResult::FINISHED ? ETaskResult::FINISHED : ETaskResult::NEED_DATA;
    }

private:
    TInputPort Input_;
    std::atomic<uint64_t>& Seen_;
    int Runs_ = 0;
};

// What reads the source in ExpectWatermarkWhileTheSourceWaits.
enum class EWatermarkHead {
    Kernel,
    // The kernel task reads the scan itself (TSourceTask::ReadWindowed).
    ScanLane,
};

// Source (one batch, then waits with W = 10) -> head -> probe on the threaded scheduler: the
// watermark reaches the probe while the source waits. `kernel` is the code of the head.
void ExpectWatermarkWhileTheSourceWaits(EWatermarkHead head, std::shared_ptr<const TKernelCode> kernel) {
    std::atomic<int> destroyCount = 0;
    auto stream = std::make_shared<TWaitingStream>();
    const auto next = [&destroyCount](void* raw, TRowSet& rowSet) {
        auto& waiting = *static_cast<TWaitingStream*>(raw);
        if (waiting.Calls++ == 0) {
            rowSet = MakeRowSet(1, &destroyCount);
            waiting.Watermark = 10;
            return ETaskResult::OK;
        }
        return waiting.Release.load(std::memory_order_acquire) ? ETaskResult::FINISHED : ETaskResult::WAITING;
    };
    auto sourceCode = std::make_shared<TSourceCode>(next, next);
    sourceCode->Watermark = [](void* raw) {
        return TWatermark{.Time = static_cast<TWaitingStream*>(raw)->Watermark};
    };

    TTaskGraph graph;
    auto sourceToHead = std::make_unique<TOneToOneConnection>(1);
    auto headToProbe = std::make_unique<TOneToOneConnection>(1);
    auto* first = sourceToHead.get();
    auto* second = headToProbe.get();
    std::atomic<uint64_t> seen = 0;
    TTaskNode* source = nullptr;
    TTaskNode* headNode = nullptr;
    if (head == EWatermarkHead::ScanLane) {
        headNode = &graph.AddOwnedNode(std::make_unique<TKernelTask>(kernel,
            std::make_unique<TSourceTask>(sourceCode, stream, TOutputPort{}), TOutputPort{.Connection = second}));
        source = headNode;
    } else {
        source = &graph.AddOwnedNode(
            std::make_unique<TSourceTask>(sourceCode, stream, TOutputPort{.Connection = first}));
        headNode = &graph.AddOwnedNode(std::make_unique<TKernelTask>(kernel,
            std::vector{TInputPort{.Connection = first}}, TOutputPort{.Connection = second}));
        graph.AddOwnedEdge(*source, *headNode, std::move(sourceToHead));
    }
    auto& probe = graph.AddOwnedNode(std::make_unique<TWatermarkProbe>(TInputPort{.Connection = second}, seen));
    graph.AddOwnedEdge(*headNode, probe, std::move(headToProbe));
    const auto sealed = Unwrap(graph.Seal());

    TThreadedScheduler scheduler(sealed, TestWorkerPool(), 2);
    TSchedulerChannel channel(scheduler);
    std::atomic<bool> stalled = false;
    std::thread waker([&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!seen.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (!seen.load(std::memory_order_acquire)) {
            // Ends the source, and with it the run.
            stalled = true;
            stream->Release.store(true, std::memory_order_release);
            channel.Notify(source);
        }
    });
    const auto run = scheduler.Run();
    waker.join();
    ASSERT_TRUE(Succeeded(run));
    EXPECT_FALSE(stalled.load()) << "w10 sat in the lane to the probe for 3 s while the source waited";
    EXPECT_EQ(seen.load(), 10u);
}

struct TPipeline {
    std::unique_ptr<TTaskGraph> Graph;
    std::shared_ptr<TSourceState> SourceState;
    std::shared_ptr<TCallsState> FilterState;
    std::shared_ptr<TCallsState> ProjectState;
    std::shared_ptr<TSinkState> SinkState;
    std::shared_ptr<TSourceCode> SourceCode;
    std::shared_ptr<TSinkCode> SinkCode;
    std::shared_ptr<std::atomic<int>> DestroyCount;
};

// Adds `add` rows to every batch and counts the batches.
std::shared_ptr<const TProcessorCode> AddRowsCode(int add) {
    return std::make_shared<TProcessorCode>(
        [add](ITaskState& state, std::span<TInputPort> inputs, TProcessorCode::TEmit& emit) {
            const auto fetch = inputs[0].Fetch(emit.RowSet);
            if (fetch != EFetchResult::OK) {
                return fetch == EFetchResult::FINISHED ? ETaskResult::FINISHED : ETaskResult::NEED_DATA;
            }
            ++static_cast<TCallsState&>(state).Calls;
            emit.RowSet.RowCount += add;
            return ETaskResult::OK;
        });
}

TPipeline MakePipeline() {
    TPipeline out;
    out.Graph = std::make_unique<TTaskGraph>();
    out.SourceState = std::make_shared<TSourceState>(TSourceState{
        .Next = 1,
        .End = 4,
    });
    out.FilterState = std::make_shared<TCallsState>();
    out.ProjectState = std::make_shared<TCallsState>();
    out.SinkState = std::make_shared<TSinkState>();
    out.DestroyCount = std::make_shared<std::atomic<int>>(0);

    out.SourceCode = std::make_shared<TSourceCode>(
        [destroyCount = out.DestroyCount](void* state, TRowSet& rowSet) {
            auto* source = static_cast<TSourceState*>(state);
            if (source->Next > source->End) {
                return ETaskResult::FINISHED;
            }
            rowSet = MakeRowSet(source->Next, destroyCount.get());
            ++source->Next;
            return ETaskResult::OK;
        });
    out.SinkCode = std::make_shared<TSinkCode>(
        [](void* state, const TRowSet& rowSet) {
            auto* sink = static_cast<TSinkState*>(state);
            sink->Rows += static_cast<int>(rowSet.RowCount);
            ++sink->Batches;
            return ETaskResult::OK;
        });

    auto sourceToFilter = std::make_unique<TOneToOneConnection>();
    auto* sourceToFilterPtr = sourceToFilter.get();
    auto filterToProject = std::make_unique<TOneToOneConnection>();
    auto* filterToProjectPtr = filterToProject.get();
    auto projectToSink = std::make_unique<TOneToOneConnection>();
    auto* projectToSinkPtr = projectToSink.get();

    auto& source = out.Graph->AddOwnedNode(std::make_unique<TSourceTask>(
        out.SourceCode,
        out.SourceState,
        TOutputPort{.Connection = sourceToFilterPtr}));
    auto& filter = out.Graph->AddOwnedNode(std::make_unique<TProcessorTask>(
        AddRowsCode(10),
        out.FilterState,
        std::vector{TInputPort{.Connection = sourceToFilterPtr}},
        std::vector{TOutputPort{.Connection = filterToProjectPtr}}));
    auto& project = out.Graph->AddOwnedNode(std::make_unique<TProcessorTask>(
        AddRowsCode(100),
        out.ProjectState,
        std::vector{TInputPort{.Connection = filterToProjectPtr}},
        std::vector{TOutputPort{.Connection = projectToSinkPtr}}));
    auto& sink = out.Graph->AddOwnedNode(std::make_unique<TSinkTask>(
        out.SinkCode,
        out.SinkState,
        TInputPort{.Connection = projectToSinkPtr}));

    out.Graph->AddOwnedEdge(source, filter, std::move(sourceToFilter));
    out.Graph->AddOwnedEdge(filter, project, std::move(filterToProject));
    out.Graph->AddOwnedEdge(project, sink, std::move(projectToSink));
    EXPECT_TRUE(out.Graph->Seal());
    return out;
}

namespace {

void ExpectPipelineRan(const TPipeline& pipeline)
{
    EXPECT_EQ(pipeline.FilterState->Calls, 4);
    EXPECT_EQ(pipeline.ProjectState->Calls, 4);
    EXPECT_EQ(pipeline.SinkState->Batches, 4);
    EXPECT_EQ(pipeline.SinkState->Rows, 450);
    EXPECT_EQ(pipeline.DestroyCount->load(std::memory_order_relaxed), 4);
}

// One mode of RunsSourceFilterProjectSink; the scheduler lives through the checks.
void RunPipeline(bool threaded)
{
    SCOPED_TRACE(threaded ? "threaded" : "single");
    auto pipeline = MakePipeline();
    const auto sealed = Unwrap(pipeline.Graph->Seal());
    if (threaded) {
        TThreadedScheduler scheduler(sealed, TestWorkerPool(), 4);
        ASSERT_TRUE(Succeeded(scheduler.Run()));
        ExpectPipelineRan(pipeline);
    } else {
        TSingleThreadedScheduler scheduler(sealed);
        ASSERT_TRUE(Succeeded(scheduler.Run()));
        ExpectPipelineRan(pipeline);
    }
}

} // namespace

TEST(SchedulerRuntimeAdapter, RunsSourceFilterProjectSink) {
    RunPipeline(false);
    RunPipeline(true);
}

namespace {

struct TWaitingState {
    int Calls = 0;
    int Rows = 0;
    int Batches = 0;
    std::atomic<bool> Waited = false;
};

// Runs source -> sink under the threaded scheduler; `wakeNode` selects which
// task a helper thread schedules once the code reports WAITING.
void RunWaitingGraph(
    std::shared_ptr<TSourceCode> sourceCode,
    std::shared_ptr<TSinkCode> sinkCode,
    std::shared_ptr<TWaitingState> state,
    bool wakeSink,
    TSchedulerRunStats* stats,
    bool wakeByExternalId = false)
{
    TTaskGraph graph;
    auto connection = std::make_unique<TOneToOneConnection>();
    auto* connectionPtr = connection.get();
    auto& source = graph.AddOwnedNode(std::make_unique<TSourceTask>(
        sourceCode, state, TOutputPort{.Connection = connectionPtr}));
    auto& sink = graph.AddOwnedNode(std::make_unique<TSinkTask>(
        sinkCode, state, TInputPort{.Connection = connectionPtr}));
    graph.AddOwnedEdge(source, sink, std::move(connection));
    constexpr uint64_t externalId = 42;
    if (wakeByExternalId) {
        graph.MarkExternal(wakeSink ? sink : source, externalId);
    }
    const auto sealed = Unwrap(graph.Seal());

    TThreadedScheduler scheduler(sealed, TestWorkerPool(), 2);
    TSchedulerChannel channel(scheduler);
    TTaskNode* wake = wakeByExternalId ? sealed.ExternalNode(externalId)
        : wakeSink ? &sink : &source;
    ASSERT_NE(wake, nullptr);
    std::thread waker([&] {
        while (!state->Waited.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        channel.Notify(wake);
    });
    const auto run = scheduler.Run();
    waker.join();
    ASSERT_TRUE(Succeeded(run));
    *stats = scheduler.Stats();
}

// A source that waits once, then gives one row set of 5 rows.
std::shared_ptr<TSourceCode> WaitsThenOneRowSetSource(const std::shared_ptr<std::atomic<int>>& destroyCount)
{
    return std::make_shared<TSourceCode>(
        [destroyCount](void* raw, TRowSet& rowSet) {
            auto* s = static_cast<TWaitingState*>(raw);
            switch (s->Calls++) {
                case 0:
                    s->Waited.store(true, std::memory_order_release);
                    return ETaskResult::WAITING;
                case 1:
                    rowSet = MakeRowSet(5, destroyCount.get());
                    return ETaskResult::OK;
                default:
                    return ETaskResult::FINISHED;
            }
        });
}

// A source of two row sets, of 1 and 2 rows.
std::shared_ptr<TSourceCode> TwoRowSetsSource(const std::shared_ptr<std::atomic<int>>& destroyCount)
{
    return std::make_shared<TSourceCode>(
        [destroyCount](void* raw, TRowSet& rowSet) {
            auto* s = static_cast<TWaitingState*>(raw);
            if (s->Calls >= 2) {
                return ETaskResult::FINISHED;
            }
            rowSet = MakeRowSet(++s->Calls, destroyCount.get());
            return ETaskResult::OK;
        });
}

} // namespace

TEST(SchedulerRuntimeAdapter, SourceWaitsForExternalSchedule) {
    auto destroyCount = std::make_shared<std::atomic<int>>(0);
    auto state = std::make_shared<TWaitingState>();
    auto sourceCode = WaitsThenOneRowSetSource(destroyCount);
    auto sinkCode = std::make_shared<TSinkCode>(
        [](void* raw, const TRowSet& rowSet) {
            auto* s = static_cast<TWaitingState*>(raw);
            s->Rows += static_cast<int>(rowSet.RowCount);
            ++s->Batches;
            return ETaskResult::OK;
        });

    TSchedulerRunStats stats;
    RunWaitingGraph(sourceCode, sinkCode, state, false, &stats);
    EXPECT_EQ(state->Calls, 3);
    EXPECT_EQ(state->Batches, 1);
    EXPECT_EQ(state->Rows, 5);
    EXPECT_EQ(stats.Waiting, 1u);
    EXPECT_EQ(destroyCount->load(std::memory_order_relaxed), 1);
}

TEST(SchedulerRuntimeAdapter, SourceWokenByExternalIdThroughChannel) {
    auto destroyCount = std::make_shared<std::atomic<int>>(0);
    auto state = std::make_shared<TWaitingState>();
    auto sourceCode = WaitsThenOneRowSetSource(destroyCount);
    auto sinkCode = std::make_shared<TSinkCode>(
        [](void* raw, const TRowSet& rowSet) {
            auto* s = static_cast<TWaitingState*>(raw);
            s->Rows += static_cast<int>(rowSet.RowCount);
            ++s->Batches;
            return ETaskResult::OK;
        });

    TSchedulerRunStats stats;
    RunWaitingGraph(sourceCode, sinkCode, state, false, &stats, true);
    EXPECT_EQ(state->Calls, 3);
    EXPECT_EQ(state->Rows, 5);
    EXPECT_EQ(stats.Waiting, 1u);
}

TEST(SchedulerRuntimeAdapter, SinkRetriesPendingRowSetAfterWaiting) {
    auto destroyCount = std::make_shared<std::atomic<int>>(0);
    auto state = std::make_shared<TWaitingState>();
    auto sourceCode = TwoRowSetsSource(destroyCount);
    // Rejects the first row set once; destroyCount stays 0 until it is written.
    auto attempts = std::make_shared<int>(0);
    auto sinkCode = std::make_shared<TSinkCode>(
        [attempts, destroyCount](void* raw, const TRowSet& rowSet) {
            auto* s = static_cast<TWaitingState*>(raw);
            if ((*attempts)++ == 0) {
                EXPECT_EQ(rowSet.RowCount, 1);
                s->Waited.store(true, std::memory_order_release);
                return ETaskResult::WAITING;
            }
            if (*attempts == 2) {
                EXPECT_EQ(rowSet.RowCount, 1);
                EXPECT_EQ(destroyCount->load(std::memory_order_relaxed), 0);
            }
            s->Rows += static_cast<int>(rowSet.RowCount);
            ++s->Batches;
            return ETaskResult::OK;
        });

    TSchedulerRunStats stats;
    RunWaitingGraph(sourceCode, sinkCode, state, true, &stats);
    EXPECT_EQ(*attempts, 3);
    EXPECT_EQ(state->Batches, 2);
    EXPECT_EQ(state->Rows, 3);
    EXPECT_EQ(stats.Waiting, 1u);
    EXPECT_EQ(destroyCount->load(std::memory_order_relaxed), 2);
}

TEST(SchedulerRuntimeAdapter, SinkRetriesFinishAfterWaiting) {
    auto destroyCount = std::make_shared<std::atomic<int>>(0);
    auto state = std::make_shared<TWaitingState>();
    auto sourceCode = TwoRowSetsSource(destroyCount);
    auto finishes = std::make_shared<int>(0);
    auto sinkCode = std::make_shared<TSinkCode>(
        [](void* raw, const TRowSet& rowSet) {
            static_cast<TWaitingState*>(raw)->Rows += static_cast<int>(rowSet.RowCount);
            return ETaskResult::OK;
        },
        [finishes](void* raw) {
            auto* s = static_cast<TWaitingState*>(raw);
            EXPECT_EQ(s->Rows, 3);
            if ((*finishes)++ == 0) {
                s->Waited.store(true, std::memory_order_release);
                return ETaskResult::WAITING;
            }
            return ETaskResult::OK;
        });

    TSchedulerRunStats stats;
    RunWaitingGraph(sourceCode, sinkCode, state, true, &stats);
    EXPECT_EQ(*finishes, 2);
    EXPECT_EQ(stats.Waiting, 1u);
    EXPECT_EQ(destroyCount->load(std::memory_order_relaxed), 2);
}

TEST(SchedulerRuntimeAdapter, ThreadedRunCompletesWithAbandonedWaitingBranch) {
    auto destroyCount = std::make_shared<std::atomic<int>>(0);
    auto waitState = std::make_shared<TWaitingState>();
    auto leftState = std::make_shared<TSourceState>(TSourceState{.Next = 1, .End = 1});
    auto binaryState = std::make_shared<TLeftOnlyState>();
    auto sinkState = std::make_shared<TSinkState>();

    // The left source holds its batch until the right one has reported WAITING,
    // so the abandoned branch is really waiting when the root finishes.
    auto leftCode = std::make_shared<TSourceCode>(
        [waitState, destroyCount](void* raw, TRowSet& rowSet) {
            auto* source = static_cast<TSourceState*>(raw);
            if (source->Next > source->End) {
                return ETaskResult::FINISHED;
            }
            while (!waitState->Waited.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            rowSet = MakeRowSet(source->Next++, destroyCount.get());
            return ETaskResult::OK;
        });
    auto rightCode = std::make_shared<TSourceCode>(
        [](void* raw, TRowSet&) {
            static_cast<TWaitingState*>(raw)->Waited.store(true, std::memory_order_release);
            return ETaskResult::WAITING;
        });
    // Emits one row set after the left input and finishes without reading the right.
    auto binaryCode = std::make_shared<TProcessorCode>(
        [](ITaskState& state, std::span<TInputPort> inputs, TProcessorCode::TEmit& emit) {
            auto& binary = static_cast<TLeftOnlyState&>(state);
            if (binary.LeftDone) {
                return ETaskResult::FINISHED;
            }
            TRowSet rowSet{};
            const auto fetch = inputs[0].Fetch(rowSet);
            if (fetch == EFetchResult::NO_DATA) {
                return ETaskResult::NEED_DATA;
            }
            binary.LeftDone = true;
            if (fetch == EFetchResult::FINISHED) {
                return ETaskResult::FINISHED;
            }
            emit.RowSet = rowSet;
            return ETaskResult::OK;
        });
    auto sinkCode = std::make_shared<TSinkCode>(
        [](void* raw, const TRowSet& rowSet) {
            auto* sink = static_cast<TSinkState*>(raw);
            sink->Rows += static_cast<int>(rowSet.RowCount);
            ++sink->Batches;
            return ETaskResult::OK;
        });

    TTaskGraph graph;
    auto leftToBinary = std::make_unique<TOneToOneConnection>();
    auto* leftToBinaryPtr = leftToBinary.get();
    auto rightToBinary = std::make_unique<TOneToOneConnection>();
    auto* rightToBinaryPtr = rightToBinary.get();
    auto binaryToSink = std::make_unique<TOneToOneConnection>();
    auto* binaryToSinkPtr = binaryToSink.get();
    auto& left = graph.AddOwnedNode(std::make_unique<TSourceTask>(
        leftCode, leftState, TOutputPort{.Connection = leftToBinaryPtr}));
    auto& right = graph.AddOwnedNode(std::make_unique<TSourceTask>(
        rightCode, waitState, TOutputPort{.Connection = rightToBinaryPtr}));
    auto& binary = graph.AddOwnedNode(std::make_unique<TProcessorTask>(
        binaryCode,
        binaryState,
        std::vector{TInputPort{.Connection = leftToBinaryPtr}, TInputPort{.Connection = rightToBinaryPtr}},
        std::vector{TOutputPort{.Connection = binaryToSinkPtr}}));
    auto& sink = graph.AddOwnedNode(std::make_unique<TSinkTask>(
        sinkCode, sinkState, TInputPort{.Connection = binaryToSinkPtr}));
    graph.AddOwnedEdge(left, binary, std::move(leftToBinary));
    graph.AddOwnedEdge(right, binary, std::move(rightToBinary));
    graph.AddOwnedEdge(binary, sink, std::move(binaryToSink));
    const auto sealed = Unwrap(graph.Seal());

    // A regression would hang Run(); the watchdog turns the hang into a failure.
    std::atomic<bool> finished = false;
    std::thread watchdog([&] {
        for (int i = 0; i < 300 && !finished.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!finished.load()) {
            ADD_FAILURE() << "Run() hung with an abandoned waiting branch";
            std::abort();
        }
    });
    TThreadedScheduler scheduler(sealed, TestWorkerPool(), 2);
    const auto run = scheduler.Run();
    finished.store(true);
    watchdog.join();
    ASSERT_TRUE(Succeeded(run));
    EXPECT_TRUE(waitState->Waited.load());
    EXPECT_EQ(sinkState->Batches, 1);
    EXPECT_EQ(scheduler.Stats().Waiting, 1u);
}

namespace {

// One graph with several roots built from counting sources and sinks.
struct TMultiRootGraph {
    // Outlives Graph: its connections release queued row sets at teardown.
    std::shared_ptr<std::atomic<int>> DestroyCount = std::make_shared<std::atomic<int>>(0);
    std::unique_ptr<TTaskGraph> Graph = std::make_unique<TTaskGraph>();

    IConnection& Connect(std::unique_ptr<IConnection> connection) {
        return Graph->AddConnection(std::move(connection));
    }

    // Batch i has i rows; a negative count never finishes.
    TTaskNode& AddSource(IConnection& output, int batches, bool throws = false) {
        auto code = std::make_shared<TSourceCode>(
            [destroyCount = DestroyCount, throws](void* raw, TRowSet& rowSet) {
                if (throws) {
                    throw std::runtime_error("expected task failure");
                }
                auto* source = static_cast<TSourceState*>(raw);
                if (source->End >= 0 && source->Next > source->End) {
                    return ETaskResult::FINISHED;
                }
                rowSet = MakeRowSet(source->Next++, destroyCount.get());
                return ETaskResult::OK;
            });
        return Graph->AddOwnedNode(std::make_unique<TSourceTask>(
            code,
            std::make_shared<TSourceState>(TSourceState{.Next = 1, .End = batches}),
            TOutputPort{.Connection = &output}));
    }

    // Passes the first `limit` batches through, then finishes.
    TTaskNode& AddLimit(TTaskNode& producer, IConnection& input, size_t lane, IConnection& output, int limit) {
        struct TLimitState : ITaskState {
            int Batches = 0;
        };
        auto code = std::make_shared<TProcessorCode>(
            [limit](ITaskState& raw, std::span<TInputPort> inputs, TProcessorCode::TEmit& emit) {
                auto& state = static_cast<TLimitState&>(raw);
                if (state.Batches == limit) {
                    return ETaskResult::FINISHED;
                }
                const auto fetch = inputs[0].Fetch(emit.RowSet);
                if (fetch == EFetchResult::NO_DATA) {
                    return ETaskResult::NEED_DATA;
                }
                if (fetch == EFetchResult::FINISHED) {
                    return ETaskResult::FINISHED;
                }
                ++state.Batches;
                return ETaskResult::OK;
            });
        auto& node = Graph->AddOwnedNode(std::make_unique<TProcessorTask>(
            code,
            std::make_shared<TLimitState>(),
            std::vector{TInputPort{.Connection = &input, .Lane = lane}},
            std::vector{TOutputPort{.Connection = &output}}));
        Graph->AddEdge(producer, node, input, 0, lane);
        return node;
    }

    std::shared_ptr<TSinkState> AddSink(TTaskNode& producer, IConnection& input, size_t lane = 0) {
        auto state = std::make_shared<TSinkState>();
        auto code = std::make_shared<TSinkCode>(
            [](void* raw, const TRowSet& rowSet) {
                auto* sink = static_cast<TSinkState*>(raw);
                sink->Rows += static_cast<int>(rowSet.RowCount);
                ++sink->Batches;
                return ETaskResult::OK;
            });
        auto& node = Graph->AddOwnedNode(std::make_unique<TSinkTask>(
            code, state, TInputPort{.Connection = &input, .Lane = lane}));
        Graph->AddEdge(producer, node, input, 0, lane);
        return state;
    }

    // No workers selects the single-threaded scheduler.
    std::expected<void, NQumir::TError> Run(size_t workers) {
        const auto sealed = Graph->Seal();
        if (!sealed) {
            return std::unexpected(sealed.error());
        }
        if (workers == 0) {
            return TSingleThreadedScheduler(*sealed).Run();
        }
        return TThreadedScheduler(*sealed, TestWorkerPool(), workers).Run();
    }
};

constexpr size_t SchedulerWorkers[] = {0, 1, 2, 4};

} // namespace

TEST(SchedulerMultiRoot, RunsTwoIndependentChains) {
    for (size_t workers : SchedulerWorkers) {
        SCOPED_TRACE(workers);
        TMultiRootGraph graph;
        auto& first = graph.Connect(std::make_unique<TOneToOneConnection>());
        auto& second = graph.Connect(std::make_unique<TOneToOneConnection>());
        const auto firstSink = graph.AddSink(graph.AddSource(first, 3), first);
        const auto secondSink = graph.AddSink(graph.AddSource(second, 5), second);
        ASSERT_TRUE(Succeeded(graph.Run(workers)));
        EXPECT_EQ(firstSink->Rows, 6);
        EXPECT_EQ(secondSink->Rows, 15);
        EXPECT_EQ(graph.DestroyCount->load(), 8);
    }
}

TEST(SchedulerMultiRoot, RootsSharingAnUpstreamGetEveryRow) {
    for (size_t workers : SchedulerWorkers) {
        SCOPED_TRACE(workers);
        TMultiRootGraph graph;
        auto& broadcast = graph.Connect(std::make_unique<TBroadcastConnection>());
        broadcast.Resize(1, 2);
        auto& source = graph.AddSource(broadcast, 5);
        const auto left = graph.AddSink(source, broadcast, 0);
        const auto right = graph.AddSink(source, broadcast, 1);
        ASSERT_TRUE(Succeeded(graph.Run(workers)));
        EXPECT_EQ(left->Rows, 15);
        EXPECT_EQ(right->Rows, 15);
        EXPECT_EQ(graph.DestroyCount->load(), 5);
    }
}

// Two LIMIT 2 roots finish first. One shares its source with a root that still
// reads every batch; the other leaves its endless source blocked for good.
TEST(SchedulerMultiRoot, LimitRootsFinishWhileAnotherRootKeepsReading) {
    constexpr int batches = 20;
    for (size_t workers : SchedulerWorkers) {
        SCOPED_TRACE(workers);
        TMultiRootGraph graph;
        // Holds every batch: a finished consumer cannot block the shared source.
        auto& broadcast = graph.Connect(std::make_unique<TBroadcastConnection>(batches));
        broadcast.Resize(1, 2);
        auto& sharedLimited = graph.Connect(std::make_unique<TOneToOneConnection>());
        auto& endless = graph.Connect(std::make_unique<TOneToOneConnection>());
        auto& endlessLimited = graph.Connect(std::make_unique<TOneToOneConnection>());

        auto& shared = graph.AddSource(broadcast, batches);
        const auto sharedLimit = graph.AddSink(
            graph.AddLimit(shared, broadcast, 0, sharedLimited, 2), sharedLimited);
        const auto full = graph.AddSink(shared, broadcast, 1);
        auto& endlessSource = graph.AddSource(endless, -1);
        const auto endlessLimit = graph.AddSink(
            graph.AddLimit(endlessSource, endless, 0, endlessLimited, 2), endlessLimited);

        ASSERT_TRUE(Succeeded(graph.Run(workers)));
        EXPECT_EQ(sharedLimit->Rows, 3);
        EXPECT_EQ(full->Rows, batches * (batches + 1) / 2);
        EXPECT_EQ(endlessLimit->Rows, 3);
        EXPECT_NE(endlessSource.State.load(), ETaskState::Finished);
    }
}

// Root A is LIMIT 1 over a gather of a one-batch source and a task that reads an
// endless source to the end, like an aggregation. Once the LIMIT finished, that
// branch feeds nothing, so it must stop while root B still runs.
TEST(SchedulerMultiRoot, BranchFeedingOnlyAFinishedRootStops) {
    constexpr int batchesAfterA = 2000;
    for (size_t workers : SchedulerWorkers) {
        SCOPED_TRACE(workers);
        TMultiRootGraph graph;
        auto rootAFinished = std::make_shared<std::atomic<bool>>(false);
        auto abandonedBatches = std::make_shared<std::atomic<int>>(0);
        auto& gather = graph.Connect(std::make_unique<TGatherConnection>());
        gather.Resize(2, 1);
        auto& endless = graph.Connect(std::make_unique<TOneToOneConnection>());
        auto& limited = graph.Connect(std::make_unique<TOneToOneConnection>());
        auto& chain = graph.Connect(std::make_unique<TOneToOneConnection>());

        // Counts the batches it makes after root A finished.
        auto endlessCode = std::make_shared<TSourceCode>(
            [destroyCount = graph.DestroyCount, rootAFinished, abandonedBatches](void*, TRowSet& rowSet) {
                if (rootAFinished->load()) {
                    abandonedBatches->fetch_add(1);
                }
                rowSet = MakeRowSet(1, destroyCount.get());
                return ETaskResult::OK;
            });
        auto drainCode = std::make_shared<TProcessorCode>(
            [](ITaskState&, std::span<TInputPort> inputs, TProcessorCode::TEmit&) {
                TRowSet rowSet{};
                for (;;) {
                    const auto fetch = inputs[0].Fetch(rowSet);
                    if (fetch == EFetchResult::NO_DATA) {
                        return ETaskResult::NEED_DATA;
                    }
                    if (fetch == EFetchResult::FINISHED) {
                        return ETaskResult::FINISHED;
                    }
                    Release(&rowSet);
                }
            });
        auto& endlessSource = graph.Graph->AddOwnedNode(std::make_unique<TSourceTask>(
            endlessCode, nullptr, TOutputPort{.Connection = &endless}));
        auto& drain = graph.Graph->AddOwnedNode(std::make_unique<TProcessorTask>(
            drainCode,
            std::make_shared<ITaskState>(),
            std::vector{TInputPort{.Connection = &endless}},
            std::vector{TOutputPort{.Connection = &gather, .Lane = 1}}));
        graph.Graph->AddEdge(endlessSource, drain, endless);
        auto& limit = graph.AddLimit(graph.AddSource(gather, 1), gather, 0, limited, 1);
        graph.Graph->AddEdge(drain, limit, gather, 1, 0);

        auto rootA = std::make_shared<TSinkState>();
        auto rootACode = std::make_shared<TSinkCode>(
            [](void* raw, const TRowSet& rowSet) {
                auto* sink = static_cast<TSinkState*>(raw);
                sink->Rows += static_cast<int>(rowSet.RowCount);
                ++sink->Batches;
                return ETaskResult::OK;
            },
            [rootAFinished](void*) {
                rootAFinished->store(true);
                return ETaskResult::OK;
            });
        auto& rootANode = graph.Graph->AddOwnedNode(std::make_unique<TSinkTask>(
            rootACode, rootA, TInputPort{.Connection = &limited}));
        graph.Graph->AddEdge(limit, rootANode, limited);

        // Root B runs on for `batchesAfterA` batches after root A finished.
        auto chainCode = std::make_shared<TSourceCode>(
            [destroyCount = graph.DestroyCount, rootAFinished](void* raw, TRowSet& rowSet) {
                auto* source = static_cast<TSourceState*>(raw);
                if (rootAFinished->load() && ++source->Next > batchesAfterA) {
                    return ETaskResult::FINISHED;
                }
                rowSet = MakeRowSet(1, destroyCount.get());
                return ETaskResult::OK;
            });
        auto& chainSource = graph.Graph->AddOwnedNode(std::make_unique<TSourceTask>(
            chainCode, std::make_shared<TSourceState>(), TOutputPort{.Connection = &chain}));
        const auto rootB = graph.AddSink(chainSource, chain);

        ASSERT_TRUE(Succeeded(graph.Run(workers)));
        EXPECT_EQ(rootA->Batches, 1);
        EXPECT_EQ(rootA->Rows, 1);
        EXPECT_GE(rootB->Batches, batchesAfterA);
        // Root A can finish before the LIMIT's worker retires it, so a few batches may
        // slip through; without abandonment there are thousands.
        EXPECT_LT(abandonedBatches->load(), 100);
    }
}

TEST(SchedulerMultiRoot, ErrorInOneBranchFailsTheRun) {
    for (size_t workers : SchedulerWorkers) {
        SCOPED_TRACE(workers);
        TMultiRootGraph graph;
        auto& endless = graph.Connect(std::make_unique<TOneToOneConnection>());
        auto& failing = graph.Connect(std::make_unique<TOneToOneConnection>());
        graph.AddSink(graph.AddSource(endless, -1), endless);
        graph.AddSink(graph.AddSource(failing, 1, true), failing);
        EXPECT_EQ(ErrorOf(graph.Run(workers)), "expected task failure");
    }
}

// source -> broadcast -> {LIMIT 2, pass-through} -> gather -> sink, and the same
// with a forward task in front of the LIMIT. Once the LIMIT finished, a full lane
// blocked the source, and the source and the pass-through woke each other forever;
// the call bound turns that into a failure.
TEST(SchedulerRuntimeAdapter, BroadcastFeedsTheLiveLaneAfterALimitFinishes) {
    constexpr int batches = 20;
    struct TForwardState : ITaskState {
        int Calls = 0;
        int Batches = 0;
    };
    auto forward = [](int limit) {
        return std::make_shared<TProcessorCode>(
            [limit](ITaskState& raw, std::span<TInputPort> inputs, TProcessorCode::TEmit& emit) {
                auto& state = static_cast<TForwardState&>(raw);
                if (++state.Calls > 100000) {
                    throw std::runtime_error("the source and the live branch livelocked");
                }
                if (state.Batches == limit) {
                    return ETaskResult::FINISHED;
                }
                const auto fetch = inputs[0].Fetch(emit.RowSet);
                if (fetch == EFetchResult::NO_DATA) {
                    return ETaskResult::NEED_DATA;
                }
                if (fetch == EFetchResult::FINISHED) {
                    return ETaskResult::FINISHED;
                }
                ++state.Batches;
                return ETaskResult::OK;
            });
    };
    for (bool behindForward : {false, true}) {
        for (size_t workers : {size_t{0}, size_t{1}, size_t{4}}) {
            SCOPED_TRACE(testing::Message() << "behind a forward " << behindForward << ", workers " << workers);
            auto destroyCount = std::make_shared<std::atomic<int>>(0);
            auto sinkState = std::make_shared<TSinkState>();
            {
                TTaskGraph graph;
                auto& broadcast = graph.AddConnection(std::make_unique<TBroadcastConnection>(1));
                broadcast.Resize(1, 2);
                auto& gather = graph.AddConnection(std::make_unique<TGatherConnection>(1));
                gather.Resize(2, 1);
                auto& forwarded = graph.AddConnection(std::make_unique<TOneToOneConnection>(1));
                auto sourceCode = std::make_shared<TSourceCode>(
                    [destroyCount](void* raw, TRowSet& rowSet) {
                        auto* source = static_cast<TSourceState*>(raw);
                        if (source->Next > source->End) {
                            return ETaskResult::FINISHED;
                        }
                        rowSet = MakeRowSet(source->Next++, destroyCount.get());
                        return ETaskResult::OK;
                    });
                auto sinkCode = std::make_shared<TSinkCode>(
                    [](void* raw, const TRowSet& rowSet) {
                        auto* sink = static_cast<TSinkState*>(raw);
                        sink->Rows += static_cast<int>(rowSet.RowCount);
                        ++sink->Batches;
                        return ETaskResult::OK;
                    });
                auto& source = graph.AddOwnedNode(std::make_unique<TSourceTask>(
                    sourceCode,
                    std::make_shared<TSourceState>(TSourceState{.Next = 1, .End = batches}),
                    TOutputPort{.Connection = &broadcast}));
                const auto limitInput = behindForward
                    ? TInputPort{.Connection = &forwarded}
                    : TInputPort{.Connection = &broadcast, .Lane = 0};
                auto& limit = graph.AddOwnedNode(std::make_unique<TProcessorTask>(
                    forward(2),
                    std::make_shared<TForwardState>(),
                    std::vector{limitInput},
                    std::vector{TOutputPort{.Connection = &gather, .Lane = 0}}));
                if (behindForward) {
                    auto& pre = graph.AddOwnedNode(std::make_unique<TProcessorTask>(
                        forward(-1),
                        std::make_shared<TForwardState>(),
                        std::vector{TInputPort{.Connection = &broadcast, .Lane = 0}},
                        std::vector{TOutputPort{.Connection = &forwarded}}));
                    graph.AddEdge(source, pre, broadcast, 0, 0);
                    graph.AddEdge(pre, limit, forwarded);
                } else {
                    graph.AddEdge(source, limit, broadcast, 0, 0);
                }
                auto& pass = graph.AddOwnedNode(std::make_unique<TProcessorTask>(
                    forward(-1),
                    std::make_shared<TForwardState>(),
                    std::vector{TInputPort{.Connection = &broadcast, .Lane = 1}},
                    std::vector{TOutputPort{.Connection = &gather, .Lane = 1}}));
                auto& sink = graph.AddOwnedNode(std::make_unique<TSinkTask>(
                    sinkCode, sinkState, TInputPort{.Connection = &gather}));
                graph.AddEdge(source, pass, broadcast, 0, 1);
                graph.AddEdge(limit, sink, gather, 0, 0);
                graph.AddEdge(pass, sink, gather, 1, 0);
                const auto sealed = Unwrap(graph.Seal());
                const auto run = workers == 0
                    ? TSingleThreadedScheduler(sealed).Run()
                    : TThreadedScheduler(sealed, TestWorkerPool(), workers).Run();
                ASSERT_TRUE(Succeeded(run));
            }
            EXPECT_EQ(sinkState->Batches, 2 + batches);
            EXPECT_EQ(sinkState->Rows, 3 + batches * (batches + 1) / 2);
            // Every source batch is released once, also one left in a closed lane.
            EXPECT_EQ(destroyCount->load(), batches);
        }
    }
}

// The outputs of one shuffle source lane: a single-source gather per
// destination partition.
struct TShuffleOutputs {
    TShuffleOutputs(size_t capacity, size_t partitions)
    {
        for (size_t i = 0; i < partitions; ++i) {
            Partitions.push_back(std::make_unique<TGatherConnection>(capacity));
        }
    }

    std::vector<TOutputPort> Ports() const
    {
        std::vector<TOutputPort> ports;
        for (const auto& partition : Partitions) {
            ports.push_back(TOutputPort{.Connection = partition.get()});
        }
        return ports;
    }

    TGatherConnection& operator[](size_t partition)
    {
        return *Partitions[partition];
    }

    std::vector<std::unique_ptr<TGatherConnection>> Partitions;
};

// The hash of a row is its value in column 0, selected or not.
bool HashAllValues(TRowSet* batch, uint64_t* hashes) {
    auto* values = reinterpret_cast<int64_t*>(batch->Columns[0].Data);
    for (int64_t row = 0; row < batch->RowCount; ++row) {
        hashes[row] = static_cast<uint64_t>(values[row]);
    }
    return true;
}

// A shuffle of rows of one i64 column and their hashes, with the bounds of its output batches.
std::shared_ptr<THashShuffleCode> I64ShuffleCode(
    THashShuffleCode::THash hash, size_t targetRows, size_t maxRows, size_t targetBytes)
{
    auto code = std::make_shared<THashShuffleCode>(
        std::move(hash), std::vector<TValueLayout>{{.Width = 8}}, targetRows, maxRows, targetBytes);
    code->OutputHash = true;
    return code;
}

// A shuffle to one partition, which must not compute any hash.
std::shared_ptr<THashShuffleCode> NoHashShuffleCode(
    TValueLayout layout, size_t targetRows, size_t maxRows, size_t targetBytes)
{
    return std::make_shared<THashShuffleCode>([](TRowSet*, uint64_t*) {
        ADD_FAILURE() << "a one-partition shuffle does not need hashes";
        return false;
    }, std::vector<TValueLayout>{layout}, targetRows, maxRows, targetBytes);
}

TEST(SchedulerRuntimeAdapter, HashShuffleTaskScattersSelectedRows) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(1);
    TShuffleOutputs output(2, 2);

    std::vector<uint8_t> selection = {0xff, 0, 0xff, 0xff};
    std::vector<uint64_t> precomputed = {0, 1, 1, 0};
    auto rowSet = MakeRowSet(4, &destroyCount);
    rowSet.Selection = selection.data();
    rowSet.Hash = precomputed.data();
    ASSERT_TRUE(input.Push(0, std::move(rowSet)));
    input.Finish(0);

    auto code = std::make_shared<THashShuffleCode>(
        [](TRowSet*, uint64_t*) {
            ADD_FAILURE() << "shuffle recomputed input hashes";
            return false;
        });
    code->UseInputHash = true;
    code->OutputHash = true;
    THashShuffleTask task(
        code,
        TInputPort{.Connection = &input},
        output.Ports());

    EXPECT_EQ(task.Execute(), ETaskResult::OK);

    TRowSet left{};
    ASSERT_EQ(output[0].Fetch(0, left), EFetchResult::OK);
    EXPECT_EQ(left.Hash, precomputed.data());
    ASSERT_NE(left.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(left.Selection, left.Selection + left.RowCount),
        (std::vector<uint8_t>{0xff, 0, 0, 0xff}));
    Release(&left);

    TRowSet right{};
    ASSERT_EQ(output[1].Fetch(0, right), EFetchResult::OK);
    EXPECT_EQ(right.Hash, precomputed.data());
    ASSERT_NE(right.Selection, nullptr);
    EXPECT_EQ(
        std::vector<uint8_t>(right.Selection, right.Selection + right.RowCount),
        (std::vector<uint8_t>{0, 0, 0xff, 0}));
    Release(&right);

    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(output[0].Fetch(0, left), EFetchResult::FINISHED);
    EXPECT_EQ(output[1].Fetch(0, right), EFetchResult::FINISHED);
    EXPECT_EQ(destroyCount.load(std::memory_order_relaxed), 1);
}

// Partition p = hash mod 4 goes to output Routes[p]; without Routes the
// partition is hash mod 2, the output count.
TEST(SchedulerRuntimeAdapter, HashShuffleTaskRoutesPartitionsByItsTable) {
    // The selected rows of each output.
    auto scatter = [](std::vector<uint32_t> routes) {
        std::vector<uint64_t> hashes = {0, 1, 2, 3, 5};
        std::atomic<int> destroyCount = 0;
        TOneToOneConnection input(1);
        TShuffleOutputs output(2, 2);
        auto rowSet = MakeRowSet(static_cast<int64_t>(hashes.size()), &destroyCount);
        rowSet.Hash = hashes.data();
        EXPECT_TRUE(input.Push(0, std::move(rowSet)));
        input.Finish(0);

        auto code = std::make_shared<THashShuffleCode>([](TRowSet*, uint64_t*) {
            return false;
        });
        code->UseInputHash = true;
        code->Routes = std::move(routes);
        THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
        EXPECT_EQ(task.Execute(), ETaskResult::OK);
        std::vector<std::vector<int64_t>> rows(2);
        for (size_t dst = 0; dst < rows.size(); ++dst) {
            TRowSet batch{};
            if (output[dst].Fetch(0, batch) != EFetchResult::OK) {
                continue;
            }
            for (int64_t row = 0; row < batch.RowCount; ++row) {
                if (batch.Selection[row]) {
                    rows[dst].push_back(row);
                }
            }
            Release(&batch);
        }
        EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
        return rows;
    };
    EXPECT_EQ(scatter({}), (std::vector<std::vector<int64_t>>{{0, 2}, {1, 3, 4}}));
    EXPECT_EQ(scatter({1, 0, 0, 1}), (std::vector<std::vector<int64_t>>{{1, 2, 4}, {0, 3}}));
}

// A row of a partition routed nowhere fails the task instead of picking an output.
TEST(SchedulerRuntimeAdapter, HashShuffleTaskFailsOnAPartitionRoutedNowhere) {
    std::vector<uint64_t> hashes = {0, 3};
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(1);
    TShuffleOutputs output(2, 1);
    auto rowSet = MakeRowSet(static_cast<int64_t>(hashes.size()), &destroyCount);
    rowSet.Hash = hashes.data();
    ASSERT_TRUE(input.Push(0, std::move(rowSet)));
    input.Finish(0);

    auto code = std::make_shared<THashShuffleCode>([](TRowSet*, uint64_t*) {
        return false;
    });
    code->UseInputHash = true;
    // Partition 1 = hash 3 mod 2 is NoRoute.
    code->Routes = {0, std::numeric_limits<uint32_t>::max()};
    THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
    try {
        task.Execute();
        FAIL() << "the shuffle routed a row of partition 1";
    } catch (const std::logic_error& e) {
        EXPECT_NE(std::string(e.what()).find("partition 1, which it routes nowhere"), std::string::npos) << e.what();
    }
    EXPECT_EQ(destroyCount.load(std::memory_order_relaxed), 1);
}

TEST(SchedulerRuntimeAdapter, HashShuffleTaskBatchesRowsUntilFinish) {

    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(2);
    TShuffleOutputs output(4, 2);

    ASSERT_TRUE(input.Push(0, MakeInt64RowSet({0, 1}, &destroyCount)));
    ASSERT_TRUE(input.Push(0, MakeInt64RowSet({2, 3}, &destroyCount)));
    input.Finish(0);

    auto code = I64ShuffleCode(HashAllValues, 16, 64, 1024 * 1024);
    THashShuffleTask task(
        code,
        TInputPort{.Connection = &input},
        output.Ports());

    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    TRowSet left{};
    EXPECT_EQ(output[0].Fetch(0, left), EFetchResult::NO_DATA);

    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(output[0].Fetch(0, left), EFetchResult::NO_DATA);

    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);

    ASSERT_EQ(output[0].Fetch(0, left), EFetchResult::OK);
    ASSERT_EQ(left.RowCount, 2);
    ASSERT_EQ(left.Selection, nullptr);
    auto* leftValues = reinterpret_cast<int64_t*>(left.Columns[0].Data);
    EXPECT_EQ(std::vector<int64_t>(leftValues, leftValues + left.RowCount),
        (std::vector<int64_t>{0, 2}));
    ASSERT_NE(left.Hash, nullptr);
    EXPECT_EQ(std::vector<uint64_t>(left.Hash, left.Hash + left.RowCount),
        (std::vector<uint64_t>{0, 2}));
    Release(&left);

    TRowSet right{};
    ASSERT_EQ(output[1].Fetch(0, right), EFetchResult::OK);
    ASSERT_EQ(right.RowCount, 2);
    ASSERT_EQ(right.Selection, nullptr);
    auto* rightValues = reinterpret_cast<int64_t*>(right.Columns[0].Data);
    EXPECT_EQ(std::vector<int64_t>(rightValues, rightValues + right.RowCount),
        (std::vector<int64_t>{1, 3}));
    ASSERT_NE(right.Hash, nullptr);
    EXPECT_EQ(std::vector<uint64_t>(right.Hash, right.Hash + right.RowCount),
        (std::vector<uint64_t>{1, 3}));
    Release(&right);

    EXPECT_EQ(output[0].Fetch(0, left), EFetchResult::FINISHED);
    EXPECT_EQ(output[1].Fetch(0, right), EFetchResult::FINISHED);
    EXPECT_EQ(destroyCount.load(std::memory_order_relaxed), 2);
}

// Outputs 0 and 2 share a lane, as the partitions a qdbd sink sends to one node: the lane
// gets the watermark once, after the rows that came before it.
TEST(SchedulerRuntimeAdapter, HashShuffleSendsAWatermarkOncePerLane) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(4);
    TOneToOneConnection left(8);
    TOneToOneConnection right(8);
    ASSERT_TRUE(input.Push(0, MakeInt64RowSet({0, 1, 2}, &destroyCount)));
    ASSERT_TRUE(input.PushWatermark(0, {.Time = 40}));
    ASSERT_TRUE(input.Push(0, MakeInt64RowSet({3, 4}, &destroyCount)));
    input.Finish(0);

    auto code = I64ShuffleCode(HashAllValues, 16, 64, 1024 * 1024);
    THashShuffleTask task(
        code,
        TInputPort{.Connection = &input},
        {TOutputPort{.Connection = &left}, TOutputPort{.Connection = &right}, TOutputPort{.Connection = &left}});
    auto result = ETaskResult::OK;
    for (int step = 0; step < 20 && result != ETaskResult::FINISHED; ++step) {
        result = task.Execute();
        ASSERT_NE(result, ETaskResult::BLOCKED_OUTPUT);
    }
    ASSERT_EQ(result, ETaskResult::FINISHED);

    EXPECT_EQ(LaneItems(left), (std::vector<std::string>{"r1", "r1", "w40", "r1"}));
    EXPECT_EQ(LaneItems(right), (std::vector<std::string>{"r1", "w40", "r1"}));
    EXPECT_EQ(destroyCount.load(), 2);
}

// A watermark as the first item: the shuffle has nothing open yet, and the rows after it
// follow it.
TEST(SchedulerRuntimeAdapter, HashShuffleSendsAWatermarkBeforeItsFirstBatch) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(4);
    TOneToOneConnection left(8);
    TOneToOneConnection right(8);
    ASSERT_TRUE(input.PushWatermark(0, {.Time = 7}));
    ASSERT_TRUE(input.Push(0, MakeInt64RowSet({0, 1}, &destroyCount)));
    input.Finish(0);

    auto code = I64ShuffleCode(HashAllValues, 16, 64, 1024 * 1024);
    THashShuffleTask task(
        code,
        TInputPort{.Connection = &input},
        {TOutputPort{.Connection = &left}, TOutputPort{.Connection = &right}});
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(LaneItems(left), (std::vector<std::string>{"w7"}));
    EXPECT_EQ(LaneItems(right), (std::vector<std::string>{"w7"}));
    auto result = ETaskResult::OK;
    for (int step = 0; step < 20 && result != ETaskResult::FINISHED; ++step) {
        result = task.Execute();
    }
    ASSERT_EQ(result, ETaskResult::FINISHED);
    EXPECT_EQ(LaneItems(left), (std::vector<std::string>{"r1"}));
    EXPECT_EQ(LaneItems(right), (std::vector<std::string>{"r1"}));
    EXPECT_EQ(destroyCount.load(), 1);
}

// Stands in for the hash kernel over one i64 column: the hash is the value,
// and an unselected row gets none.
bool HashSelectedValues(TRowSet* batch, uint64_t* hashes) {
    auto* values = reinterpret_cast<int64_t*>(batch->Columns[0].Data);
    for (int64_t row = 0; row < batch->RowCount; ++row) {
        if (!batch->Selection || batch->Selection[row] != 0) {
            hashes[row] = static_cast<uint64_t>(values[row]);
        }
    }
    return true;
}

// A build lane passes its rows on with their hashes and publishes its partial
// at its input end.
TEST_F(SchedulerRuntimeFilter, RuntimeFilterBuildPublishesAtItsInputEnd) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(1);
    TOneToOneConnection output(1);
    ASSERT_TRUE(input.Push(0, MakeInt64RowSet({11, 22}, &destroyCount)));
    input.Finish(0);
    ASSERT_TRUE(output.Push(0, MakeRowSet(1, &destroyCount)));
    auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes);
    TRuntimeFilterBuildTask task(
        std::make_shared<TRuntimeFilterBuildCode>(TRuntimeFilterBuildCode{.Hash = HashSelectedValues, .Producer = filter}),
        TInputPort{.Connection = &input}, TOutputPort{.Connection = &output});

    EXPECT_EQ(task.Execute(), ETaskResult::BLOCKED_OUTPUT);
    TRowSet out{};
    ASSERT_EQ(output.Fetch(0, out), EFetchResult::OK);
    Release(&out);
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_FALSE(filter->Ready());
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    ASSERT_TRUE(filter->Ready());
    EXPECT_TRUE(NTest::RuntimeFilterMayContain(*filter, 11));
    EXPECT_TRUE(NTest::RuntimeFilterMayContain(*filter, 22));
    EXPECT_EQ(filter->StatsSnapshot().BuildRows, 2u);

    ASSERT_EQ(output.Fetch(0, out), EFetchResult::OK);
    ASSERT_NE(out.Hash, nullptr);
    EXPECT_EQ(std::vector<uint64_t>(out.Hash, out.Hash + out.RowCount), (std::vector<uint64_t>{11, 22}));
    Release(&out);
    EXPECT_EQ(output.Fetch(0, out), EFetchResult::FINISHED);
    EXPECT_EQ(destroyCount.load(), 2);
}

// The runtime filter sink sends the partial of its build lane once the lane has
// published it.
TEST_F(SchedulerRuntimeFilter, FilterSinkSendsOnceItsBuildLanePublishes) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(1);
    TOneToOneConnection output(1);
    ASSERT_TRUE(input.Push(0, MakeInt64RowSet({11, 22}, &destroyCount)));
    input.Finish(0);
    auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes);
    auto lanes = std::make_shared<TRuntimeFilterExport>(filter, /*forward=*/false, /*producers=*/1);
    TRuntimeFilterBuildTask task(
        std::make_shared<TRuntimeFilterBuildCode>(TRuntimeFilterBuildCode{.Hash = HashSelectedValues, .Producer = lanes}),
        TInputPort{.Connection = &input}, TOutputPort{.Connection = &output});
    TTaskNode lane;
    TTaskNode node;
    std::vector<TTaskEdge> edges;
    AddDependencies(node, edges, {&lane});
    TRuntimeFilterSinkTask sink(lanes);
    sink.BindNode(node);
    std::vector<TRuntimeFilterPartial> sent;
    sink.BindCode(std::make_shared<TRuntimeFilterSinkCode>([](void* state, TRuntimeFilterPartial&& partial) {
        static_cast<std::vector<TRuntimeFilterPartial>*>(state)->push_back(std::move(partial));
    }), std::shared_ptr<void>(std::shared_ptr<void>{}, &sent));

    lane.State.store(ETaskState::Running);
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_FALSE(sink.TryNotifyDependency());
    EXPECT_EQ(sink.Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    // The scheduler notifies the lane's dependency consumers after this run.
    EXPECT_TRUE(sink.TryNotifyDependency());
    EXPECT_EQ(sink.Execute(), ETaskResult::FINISHED);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].Hashes, (std::vector<uint64_t>{11, 22}));
    EXPECT_EQ(sent[0].BuildRows, 2u);

    TRowSet out{};
    ASSERT_EQ(output.Fetch(0, out), EFetchResult::OK);
    Release(&out);
    EXPECT_EQ(destroyCount.load(), 1);
}

// The only reader of a build lane stops at once, like a satisfied LIMIT, so the
// lane would block on its gather before its input end. The filter sink must not
// keep it alive: the lane is abandoned, and the sink sends a pass-all partial.
TEST_F(SchedulerRuntimeFilter, FilterSinkSendsPassAllWhenItsBuildLaneIsAbandoned) {
    struct TNoState : ITaskState {};
    for (size_t workers : {size_t{0}, size_t{2}}) {
        SCOPED_TRACE(workers);
        std::atomic<int> destroyed = 0;
        auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes);
        auto lanes = std::make_shared<TRuntimeFilterExport>(filter, /*forward=*/false, /*producers=*/1);
        std::vector<TRuntimeFilterPartial> sent;
        TTaskGraph graph;
        auto& in = graph.AddConnection(std::make_unique<TOneToOneConnection>(1));
        auto& gather = graph.AddConnection(std::make_unique<TGatherConnection>(1));
        auto& out = graph.AddConnection(std::make_unique<TOneToOneConnection>(1));
        auto& source = graph.AddOwnedNode(std::make_unique<TSourceTask>(
            std::make_shared<TSourceCode>([&destroyed](void* raw, TRowSet& rowSet) {
                auto* state = static_cast<TSourceState*>(raw);
                if (state->Next > state->End) {
                    return ETaskResult::FINISHED;
                }
                rowSet = MakeInt64RowSet({state->Next++}, &destroyed);
                return ETaskResult::OK;
            }),
            std::make_shared<TSourceState>(TSourceState{.Next = 1, .End = 4}),
            TOutputPort{.Connection = &in}));
        auto& lane = graph.AddOwnedNode(std::make_unique<TRuntimeFilterBuildTask>(
            std::make_shared<TRuntimeFilterBuildCode>(TRuntimeFilterBuildCode{
                .Hash = HashSelectedValues, .Producer = lanes}),
            TInputPort{.Connection = &in}, TOutputPort{.Connection = &gather}));
        auto& stop = graph.AddOwnedNode(std::make_unique<TProcessorTask>(
            std::make_shared<TProcessorCode>([](ITaskState&, std::span<TInputPort>, TProcessorCode::TEmit&) {
                return ETaskResult::FINISHED;
            }),
            std::make_shared<TNoState>(), std::vector{TInputPort{.Connection = &gather}},
            std::vector{TOutputPort{.Connection = &out}}));
        auto& result = graph.AddOwnedNode(std::make_unique<TSinkTask>(
            std::make_shared<TSinkCode>([](void*, const TRowSet&) {
                return ETaskResult::OK;
            }),
            nullptr, TInputPort{.Connection = &out}));
        auto& sinkNode = graph.AddOwnedNode(std::make_unique<TRuntimeFilterSinkTask>(lanes));
        auto& sink = static_cast<TRuntimeFilterSinkTask&>(*sinkNode.Task);
        sink.BindNode(sinkNode);
        sink.BindCode(std::make_shared<TRuntimeFilterSinkCode>([](void* state, TRuntimeFilterPartial&& partial) {
            static_cast<std::vector<TRuntimeFilterPartial>*>(state)->push_back(std::move(partial));
        }), std::shared_ptr<void>(std::shared_ptr<void>{}, &sent));
        graph.AddEdge(source, lane, in);
        graph.AddEdge(lane, stop, gather);
        graph.AddEdge(stop, result, out);
        graph.AddDependencyEdge(lane, sinkNode);
        const auto sealed = Unwrap(graph.Seal());

        std::expected<void, NQumir::TError> run;
        if (workers == 0) {
            run = TSingleThreadedScheduler(sealed).Run();
        } else {
            // A regression hangs Run(); the watchdog cancels it.
            TThreadedScheduler scheduler(sealed, TestWorkerPool(), workers);
            std::atomic<bool> returned = false;
            std::thread watchdog([&] {
                for (int i = 0; i < 100 && !returned.load(); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                if (!returned.load()) {
                    scheduler.Cancel();
                }
            });
            run = scheduler.Run();
            returned.store(true);
            watchdog.join();
        }
        ASSERT_TRUE(Succeeded(run));
        EXPECT_EQ(sinkNode.State.load(), ETaskState::Finished);
        ASSERT_EQ(sent.size(), 1u);
        EXPECT_EQ(sent[0].Producers, 1u);
        // The probes of the other fragments then keep every row.
        filter->FinishProducer(std::move(sent[0]));
        ASSERT_TRUE(filter->Ready());
        for (uint64_t key : {1, 2, 3, 4, 99}) {
            EXPECT_TRUE(NTest::RuntimeFilterMayContain(*filter, key)) << key;
        }
    }
}

struct TSelectedRows {
    std::vector<int64_t> Values;
    std::vector<uint64_t> Hashes;
};

// Drains one lane into the selected rows of its rowsets and their hashes.
TSelectedRows FetchSelectedRows(IConnection& connection, size_t lane) {
    TSelectedRows out;
    TRowSet rowSet{};
    while (connection.Fetch(lane, rowSet) == EFetchResult::OK) {
        auto* values = reinterpret_cast<int64_t*>(rowSet.Columns[0].Data);
        for (int64_t row = 0; row < rowSet.RowCount; ++row) {
            if (rowSet.Selection && rowSet.Selection[row] == 0) {
                continue;
            }
            out.Values.push_back(values[row]);
            if (rowSet.Hash) {
                out.Hashes.push_back(rowSet.Hash[row]);
            }
        }
        Release(&rowSet);
        rowSet = {};
    }
    return out;
}

// Three source lanes route into four partitions; no value picks partition 3.
TEST(SchedulerRuntimeAdapter, HashShuffleTasksRouteEveryRowToItsPartition)
{
    constexpr size_t sources = 3;
    constexpr size_t partitions = 4;
    std::atomic<int> destroyed = 0;
    TOneToOneConnection input(1);
    input.Resize(sources, sources);
    std::vector<std::unique_ptr<TGatherConnection>> gathers;
    for (size_t d = 0; d < partitions; ++d) {
        gathers.push_back(std::make_unique<TGatherConnection>(4));
        gathers.back()->Resize(sources, 1);
    }
    const std::vector<std::vector<int64_t>> values = {{0, 1, 2, 4}, {5, 6, 8}, {9, 10}};
    auto code = std::make_shared<THashShuffleCode>(HashSelectedValues);
    std::vector<std::unique_ptr<THashShuffleTask>> tasks;
    for (size_t s = 0; s < sources; ++s) {
        ASSERT_TRUE(input.Push(s, MakeInt64RowSet(values[s], &destroyed)));
        input.Finish(s);
        std::vector<TOutputPort> ports;
        for (const auto& gather : gathers) {
            ports.push_back(TOutputPort{.Connection = gather.get(), .Lane = s});
        }
        tasks.push_back(std::make_unique<THashShuffleTask>(
            code, TInputPort{.Connection = &input, .Lane = s}, std::move(ports)));
    }

    std::vector<std::vector<int64_t>> routed(partitions);
    auto drain = [&](EFetchResult last) {
        for (size_t d = 0; d < partitions; ++d) {
            const auto rows = FetchSelectedRows(*gathers[d], 0).Values;
            routed[d].insert(routed[d].end(), rows.begin(), rows.end());
            TRowSet rowSet{};
            EXPECT_EQ(gathers[d]->Fetch(0, rowSet), last) << d;
        }
    };
    for (size_t s = 0; s + 1 < sources; ++s) {
        EXPECT_EQ(tasks[s]->Execute(), ETaskResult::OK);
        EXPECT_EQ(tasks[s]->Execute(), ETaskResult::FINISHED);
    }
    // A partition finishes only once every source lane has finished.
    drain(EFetchResult::NO_DATA);
    EXPECT_EQ(tasks.back()->Execute(), ETaskResult::OK);
    EXPECT_EQ(tasks.back()->Execute(), ETaskResult::FINISHED);
    drain(EFetchResult::FINISHED);

    for (auto& rows : routed) {
        std::ranges::sort(rows);
    }
    EXPECT_EQ(routed, (std::vector<std::vector<int64_t>>{{0, 4, 8}, {1, 5, 9}, {2, 6, 10}, {}}));
    EXPECT_EQ(destroyed.load(), 3);
}

// Selected rows are copied into the output rowset at once, so no input stays
// referenced below the output target.
TEST(SchedulerRuntimeAdapter, HashShuffleCopiesReleaseTheirInputsAtOnce) {
    std::atomic<int> destroyed = 0;
    TOneToOneConnection input(1);
    TShuffleOutputs output(1, 1);
    auto code = I64ShuffleCode(HashSelectedValues, 16, 64, 800);
    THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
    std::vector<uint8_t> selection(64, 0);
    selection[7] = 1;
    for (int64_t value = 0; value < 3; ++value) {
        std::vector<int64_t> values(64, -1);
        values[7] = value;
        auto rowSet = MakeInt64RowSet(std::move(values), &destroyed);
        rowSet.Selection = selection.data();
        ASSERT_TRUE(input.Push(0, std::move(rowSet)));
        EXPECT_EQ(task.Execute(), ETaskResult::OK);
        EXPECT_EQ(destroyed.load(), value + 1);
        TRowSet absent{};
        EXPECT_EQ(output[0].Fetch(0, absent), EFetchResult::NO_DATA);
    }
    input.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    TRowSet result{};
    ASSERT_EQ(output[0].Fetch(0, result), EFetchResult::OK);
    EXPECT_EQ(result.Selection, nullptr);
    EXPECT_EQ(std::vector<int64_t>(
        reinterpret_cast<const int64_t*>(result.Columns[0].Data),
        reinterpret_cast<const int64_t*>(result.Columns[0].Data) + result.RowCount),
        (std::vector<int64_t>{0, 1, 2}));
    Release(&result);
}

// A full output lane blocks the task: it reads no more input until the
// pending rowset is pushed.
TEST(SchedulerRuntimeAdapter, HashShuffleHonorsBackpressure) {
    std::atomic<int> destroyed = 0;
    std::atomic<int> dummyDestroyed = 0;
    TOneToOneConnection input(1);
    TShuffleOutputs output(1, 2);
    auto code = I64ShuffleCode(HashSelectedValues, 2, 64, 1 << 20);
    THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
    auto push = [&](std::vector<int64_t> values) {
        ASSERT_TRUE(input.Push(0, MakeInt64RowSet(std::move(values), &destroyed)));
    };
    push({2, 3});
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    ASSERT_TRUE(output[0].Push(0, MakeRowSet(1, &dummyDestroyed)));
    push({6});
    EXPECT_EQ(task.Execute(), ETaskResult::BLOCKED_OUTPUT);
    push({9});
    EXPECT_EQ(task.Execute(), ETaskResult::BLOCKED_OUTPUT);
    EXPECT_FALSE(input.CanPush(0)) << "blocked output must not consume the next input";
    EXPECT_EQ(destroyed.load(), 2);
    TRowSet dummy{};
    ASSERT_EQ(output[0].Fetch(0, dummy), EFetchResult::OK);
    Release(&dummy);
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    const auto even = FetchSelectedRows(output[0], 0);
    EXPECT_EQ(even.Values, (std::vector<int64_t>{2, 6}));
    EXPECT_EQ(even.Hashes, (std::vector<uint64_t>{2, 6}));
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(destroyed.load(), 3);
    const auto odd = FetchSelectedRows(output[1], 0);
    EXPECT_EQ(odd.Values, (std::vector<int64_t>{3, 9}));
    EXPECT_EQ(odd.Hashes, (std::vector<uint64_t>{3, 9}));
    input.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
}

struct TShufflePayload {
    std::string Data;
    std::vector<int32_t> Offsets32;
    std::vector<int64_t> Offsets64;
    std::vector<uint8_t> Mask;
    TColumn Column{};
    std::atomic<int>* Destroyed;
};

TRowSet PayloadRowSet(std::unique_ptr<TShufflePayload> data, int64_t rows) {
    auto* payload = data.release();
    return TRowSet{
        .ColumnCount = 1,
        .RowCount = rows,
        .Columns = &payload->Column,
        .Destroy = [](TRowSet* rowSet) {
            auto* payload = static_cast<TShufflePayload*>(rowSet->Private);
            ++*payload->Destroyed;
            delete payload;
        },
        .Private = payload,
        .RefCount = 1,
    };
}

TEST(SchedulerRuntimeAdapter, HashShufflePreservesNullableBitmapOffsets) {
    std::atomic<int> destroyed = 0;
    TOneToOneConnection input(1);
    TShuffleOutputs output(1, 1);
    auto code = NoHashShuffleCode(TValueLayout{.Bitmap = true}, 16, 64, 70);
    THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
    std::vector<uint8_t> selection(32, 0);
    selection[16] = 1;
    for (bool valid : {false, true}) {
        auto data = std::make_unique<TShufflePayload>();
        data->Destroyed = &destroyed;
        data->Data.assign(5, char{0});
        data->Data[2] = char{8};
        data->Mask.assign(5, 0);
        data->Mask[2] = valid ? 8 : 0;
        data->Column = {.Data = data->Data.data(), .DataBitOffset = 3,
            .Mask = data->Mask.data(), .MaskBitOffset = 3};
        auto rowSet = PayloadRowSet(std::move(data), 32);
        rowSet.Selection = selection.data();
        ASSERT_TRUE(input.Push(0, std::move(rowSet)));
        EXPECT_EQ(task.Execute(), ETaskResult::OK);
    }
    EXPECT_EQ(destroyed.load(), 2);
    input.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    TRowSet result{};
    ASSERT_EQ(output[0].Fetch(0, result), EFetchResult::OK);
    EXPECT_EQ(result.RowCount, 2);
    ASSERT_NE(result.Columns[0].Mask, nullptr);
    EXPECT_EQ(result.Columns[0].Mask[0] & 3, 2);
    EXPECT_EQ(static_cast<uint8_t>(result.Columns[0].Data[0]) & 3, 2);
    Release(&result);
}

// A many-to-one shuffle forwards a dense input whose bytes alone reach the
// output target as it is; it copies a sparse one, payload of selected rows only.
TEST(SchedulerRuntimeAdapter, HashShuffleForwardsADenseInputThatFillsAnOutput) {
    for (uint8_t width : {4, 8}) {
        for (bool dense : {false, true}) {
            std::atomic<int> destroyed = 0;
            TOneToOneConnection input(1);
            TShuffleOutputs output(1, 1);
            auto code = NoHashShuffleCode(TValueLayout{}, 16, 64, 128);
            THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
            auto data = std::make_unique<TShufflePayload>();
            data->Destroyed = &destroyed;
            data->Data = std::string(2048, 'x') + "keep";
            data->Offsets32 = {0, 2048, 2052, 2052};
            data->Offsets64 = {0, 2048, 2052, 2052};
            data->Mask = {3};
            data->Column = {
                .Data = data->Data.data(),
                .Mask = data->Mask.data(),
                .Offsets = width == 4
                    ? static_cast<void*>(data->Offsets32.data())
                    : static_cast<void*>(data->Offsets64.data()),
                .OffsetWidth = width,
            };
            const auto* sourceData = data->Data.data();
            auto rowSet = PayloadRowSet(std::move(data), 3);
            std::vector<uint8_t> selection = {0, 1, 0};
            rowSet.Selection = dense ? nullptr : selection.data();
            ASSERT_TRUE(input.Push(0, std::move(rowSet)));
            EXPECT_EQ(task.Execute(), ETaskResult::OK);
            EXPECT_EQ(destroyed.load(), dense ? 0 : 1);
            input.Finish(0);
            EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
            TRowSet result{};
            ASSERT_EQ(output[0].Fetch(0, result), EFetchResult::OK);
            if (dense) {
                EXPECT_EQ(result.Columns[0].Data, sourceData);
                EXPECT_EQ(result.RowCount, 3);
            } else {
                EXPECT_EQ(result.RowCount, 1);
                EXPECT_EQ(result.Selection, nullptr);
                EXPECT_EQ(static_cast<const int64_t*>(result.Columns[0].Offsets)[1], 4);
                EXPECT_EQ(std::string(result.Columns[0].Data, 4), "keep");
            }
            Release(&result);
            EXPECT_EQ(destroyed.load(), 1);
        }
    }
}

// Each partition of a dense input gets a copy of its rows; an output goes
// downstream once it reaches the byte target, else at EOF.
TEST(SchedulerRuntimeAdapter, HashShuffleEmitsAnOutputAtItsByteTarget) {
    for (bool reached : {true, false}) {
        SCOPED_TRACE(reached);
        std::atomic<int> destroyed = 0;
        TOneToOneConnection input(1);
        TShuffleOutputs output(1, 4);
        auto code = I64ShuffleCode(HashSelectedValues, 64, 64, reached ? 128 : 1 << 20);
        THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
        std::vector<int64_t> values(64);
        for (int64_t i = 0; i < 64; ++i) {
            values[i] = i;
        }
        ASSERT_TRUE(input.Push(0, MakeInt64RowSet(std::move(values), &destroyed)));
        EXPECT_EQ(task.Execute(), ETaskResult::OK);
        EXPECT_EQ(destroyed.load(), 1);
        if (!reached) {
            TRowSet absent{};
            EXPECT_EQ(output[0].Fetch(0, absent), EFetchResult::NO_DATA);
            input.Finish(0);
            EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
        }
        for (size_t partition = 0; partition < 4; ++partition) {
            TRowSet result{};
            ASSERT_EQ(output[partition].Fetch(0, result), EFetchResult::OK);
            EXPECT_EQ(result.Selection, nullptr);
            ASSERT_EQ(result.RowCount, 16);
            const auto* data = reinterpret_cast<const int64_t*>(result.Columns[0].Data);
            for (int64_t row = 0; row < result.RowCount; ++row) {
                EXPECT_EQ(data[row], static_cast<int64_t>(partition) + 4 * row);
                EXPECT_EQ(result.Hash[row], static_cast<uint64_t>(data[row]));
            }
            Release(&result);
        }
        if (reached) {
            input.Finish(0);
            EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
        }
    }
}

// A zero byte target leaves only the row target: sparse inputs accumulate up
// to it, and EOF emits the rest.
TEST(SchedulerRuntimeAdapter, HashShuffleZeroByteTargetKeepsRowBatching) {
    std::atomic<int> destroyed = 0;
    TOneToOneConnection input(1);
    TShuffleOutputs output(1, 1);
    auto code = I64ShuffleCode(HashSelectedValues, 4, 64, 0);
    THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
    std::vector<uint8_t> selection(64, 0);
    selection[7] = 1;
    auto push = [&](int64_t value) {
        std::vector<int64_t> values(64, -1);
        values[7] = value;
        auto rowSet = MakeInt64RowSet(std::move(values), &destroyed);
        rowSet.Selection = selection.data();
        ASSERT_TRUE(input.Push(0, std::move(rowSet)));
        EXPECT_EQ(task.Execute(), ETaskResult::OK);
        EXPECT_EQ(destroyed.load(), value + 1);
    };
    auto values = [](const TRowSet& result) {
        const auto* data = reinterpret_cast<const int64_t*>(result.Columns[0].Data);
        return std::vector<int64_t>(data, data + result.RowCount);
    };
    for (int64_t value = 0; value < 3; ++value) {
        push(value);
        TRowSet absent{};
        EXPECT_EQ(output[0].Fetch(0, absent), EFetchResult::NO_DATA);
    }
    push(3);
    TRowSet result{};
    ASSERT_EQ(output[0].Fetch(0, result), EFetchResult::OK);
    EXPECT_EQ(result.Selection, nullptr);
    EXPECT_EQ(values(result), (std::vector<int64_t>{0, 1, 2, 3}));
    Release(&result);

    push(4);
    input.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    result = {};
    ASSERT_EQ(output[0].Fetch(0, result), EFetchResult::OK);
    EXPECT_EQ(result.Selection, nullptr);
    EXPECT_EQ(values(result), (std::vector<int64_t>{4}));
    Release(&result);
}

// Destroying the task releases the input of a forwarded rowset it still holds.
TEST(SchedulerRuntimeAdapter, HashShuffleCancellationReleasesInputOwners) {
    for (bool pending : {false, true}) {
        std::atomic<int> destroyed = 0;
        std::atomic<int> dummyDestroyed = 0;
        TOneToOneConnection input(1);
        TShuffleOutputs output(1, 1);
        auto code = I64ShuffleCode(HashSelectedValues, 16, 64, pending ? 32 : 1024);
        if (pending) {
            ASSERT_TRUE(output[0].Push(0, MakeRowSet(1, &dummyDestroyed)));
        }
        ASSERT_TRUE(input.Push(0, MakeInt64RowSet(std::vector<int64_t>(8, 1), &destroyed)));
        {
            THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
            EXPECT_EQ(task.Execute(), pending ? ETaskResult::BLOCKED_OUTPUT : ETaskResult::OK);
            // Eight rows reach the 32-byte target: the input goes on as it is.
            EXPECT_EQ(destroyed.load(), pending ? 0 : 1);
        }
        EXPECT_EQ(destroyed.load(), 1);
        if (pending) {
            TRowSet dummy{};
            ASSERT_EQ(output[0].Fetch(0, dummy), EFetchResult::OK);
            Release(&dummy);
        }
    }
}

// Two batches with sparse selections, repartitioned by value parity. The slot
// of an unselected row holds no hash: a shuffle that read it would route the
// row.
TEST(SchedulerRuntimeAdapter, HashShuffleReadsHashesOfSelectedRowsOnly) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(2);
    TShuffleOutputs output(4, 2);

    std::vector<uint8_t> firstSelection = {0xff, 0, 1, 0, 2};
    std::vector<uint8_t> secondSelection = {0, 0, 1, 0xff};
    auto first = MakeInt64RowSet({12, 13, 2, 5, 21}, &destroyCount);
    first.Selection = firstSelection.data();
    auto second = MakeInt64RowSet({7, 9, 4, 3}, &destroyCount);
    second.Selection = secondSelection.data();
    ASSERT_TRUE(input.Push(0, std::move(first)));
    ASSERT_TRUE(input.Push(0, std::move(second)));
    input.Finish(0);

    auto code = I64ShuffleCode(HashSelectedValues, 16, 64, 1024 * 1024);
    THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());

    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);

    const auto even = FetchSelectedRows(output[0], 0);
    EXPECT_EQ(even.Values, (std::vector<int64_t>{12, 2, 4}));
    EXPECT_EQ(even.Hashes, (std::vector<uint64_t>{12, 2, 4}));
    const auto odd = FetchSelectedRows(output[1], 0);
    EXPECT_EQ(odd.Values, (std::vector<int64_t>{21, 3}));
    EXPECT_EQ(odd.Hashes, (std::vector<uint64_t>{21, 3}));
    EXPECT_EQ(destroyCount.load(), 2);
}

// A build lane adds only the hashes of selected rows, none of a batch whose
// selection is empty, and passes the rows on with their selection.
TEST_F(SchedulerRuntimeFilter, RuntimeFilterBuildAddsHashesOfSelectedRowsOnly) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(3);
    TOneToOneConnection output(3);
    std::vector<uint8_t> firstSelection = {0xff, 0, 1, 0, 2};
    std::vector<uint8_t> secondSelection = {0, 0, 1, 0xff};
    std::vector<uint8_t> emptySelection = {0, 0, 0};
    auto first = MakeInt64RowSet({12, 13, 2, 5, 21}, &destroyCount);
    first.Selection = firstSelection.data();
    auto second = MakeInt64RowSet({7, 9, 4, 3}, &destroyCount);
    second.Selection = secondSelection.data();
    auto empty = MakeInt64RowSet({6, 8, 10}, &destroyCount);
    empty.Selection = emptySelection.data();
    ASSERT_TRUE(input.Push(0, std::move(first)));
    ASSERT_TRUE(input.Push(0, std::move(second)));
    ASSERT_TRUE(input.Push(0, std::move(empty)));
    input.Finish(0);
    auto filter = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes);
    TRuntimeFilterBuildTask task(
        std::make_shared<TRuntimeFilterBuildCode>(TRuntimeFilterBuildCode{
            .Hash = HashSelectedValues, .Producer = filter}),
        TInputPort{.Connection = &input}, TOutputPort{.Connection = &output});

    for (int batch = 0; batch < 3; ++batch) {
        EXPECT_EQ(task.Execute(), ETaskResult::OK);
    }
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);

    const auto rows = FetchSelectedRows(output, 0);
    EXPECT_EQ(rows.Values, (std::vector<int64_t>{12, 2, 21, 4, 3}));
    EXPECT_EQ(rows.Hashes, (std::vector<uint64_t>{12, 2, 21, 4, 3}));
    ASSERT_TRUE(filter->Ready());
    const auto stats = filter->StatsSnapshot();
    EXPECT_EQ(stats.BuildRows, 5u);
    EXPECT_EQ(stats.ExactKeys, 5u);
    for (uint64_t key : {12, 2, 21, 4, 3}) {
        EXPECT_TRUE(NTest::RuntimeFilterMayContain(*filter, key)) << key;
    }
    for (uint64_t key : {0, 13, 5, 7, 9, 6, 8, 10}) {
        EXPECT_FALSE(NTest::RuntimeFilterMayContain(*filter, key)) << key;
    }
    EXPECT_EQ(destroyCount.load(), 3);
}

TEST(SchedulerRuntimeAdapter, HashShuffleDropsBatchWithEmptySelection) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(1);
    TShuffleOutputs output(2, 2);

    std::vector<uint8_t> selection = {0, 0, 0};
    auto rowSet = MakeInt64RowSet({2, 3, 4}, &destroyCount);
    rowSet.Selection = selection.data();
    ASSERT_TRUE(input.Push(0, std::move(rowSet)));
    input.Finish(0);

    auto code = std::make_shared<THashShuffleCode>(HashSelectedValues);
    THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());

    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);

    EXPECT_TRUE(FetchSelectedRows(output[0], 0).Values.empty());
    EXPECT_TRUE(FetchSelectedRows(output[1], 0).Values.empty());
    EXPECT_EQ(destroyCount.load(), 1);
}

namespace {

int DroppingKernelCreates = 0;

void* DroppingKernelCreate(const TKernelParams* params) {
    ++DroppingKernelCreates;
    return const_cast<TKernelParams*>(params);
}

// An output of `rows` rows without columns whose owner record takes `input`.
TRowSet TakingOutput(TRowSet* input, int64_t rows) {
    auto* taken = static_cast<TRowSet*>(qdb_alloc(sizeof(TRowSet)));
    *taken = *input;
    input->Destroy = nullptr;
    auto* owners = static_cast<int64_t*>(qdb_alloc(3 * sizeof(int64_t)));
    owners[0] = 0;
    owners[1] = 1;
    owners[2] = reinterpret_cast<int64_t>(taken);
    return {.RowCount = rows, .Private = owners, .RefCount = 1};
}

// Keeps no rows: each batch moves into the owner record of an empty output.
int64_t DroppingKernelExecute(void*, int64_t port, TRowSet* input, TRowSet* output) {
    if (port == KernelNoInput) {
        return KernelNeedInput;
    }
    if (!input) {
        return KernelFinished;
    }
    *output = TakingOutput(input, 0);
    return KernelNeedInput;
}

} // namespace

TEST(SchedulerRuntimeAdapter, KernelTaskCreatesOnceAndReleasesAnEmptyOutput) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(1);
    TOneToOneConnection output(1);
    auto slot = std::make_shared<TKernelSlot>();
    slot->Fns = {
        reinterpret_cast<void*>(&DroppingKernelCreate),
        reinterpret_cast<void*>(&DroppingKernelExecute),
    };
    DroppingKernelCreates = 0;
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = slot, .Words = {-1}}),
        {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});

    EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
    for (int batch = 0; batch < 2; ++batch) {
        ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
        EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
        EXPECT_EQ(destroyCount.load(), batch + 1);
    }
    input.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(DroppingKernelCreates, 1);
    TRowSet none;
    EXPECT_EQ(output.Fetch(0, none), EFetchResult::FINISHED);
}

namespace {

std::vector<int64_t> SplittingKernelPorts;
int64_t SplittingKernelRows = 0;

// An output of `rows` rows without columns whose owner record holds nothing.
TRowSet RowsOnlyOutput(int64_t rows) {
    auto* owners = static_cast<int64_t*>(qdb_alloc(2 * sizeof(int64_t)));
    owners[0] = 0;
    owners[1] = 0;
    return {.RowCount = rows, .Private = owners, .RefCount = 1};
}

// Emits each batch twice: once from the batch, which asks for more output, and
// once from the call without input that follows.
int64_t SplittingKernelExecute(void*, int64_t port, TRowSet* input, TRowSet* output) {
    SplittingKernelPorts.push_back(port);
    if (port == KernelNoInput) {
        *output = RowsOnlyOutput(SplittingKernelRows);
        return KernelNeedInput;
    }
    if (!input) {
        return KernelFinished;
    }
    SplittingKernelRows = input->RowCount;
    *output = RowsOnlyOutput(SplittingKernelRows);
    return KernelHasOutput;
}

} // namespace

TEST(SchedulerRuntimeAdapter, KernelTaskCallsWithoutInputWhileTheKernelHasOutput) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(2);
    // Room for all four outputs: a full output blocks the task before any call.
    TOneToOneConnection output(5);
    auto slot = std::make_shared<TKernelSlot>();
    slot->Fns = {
        reinterpret_cast<void*>(&DroppingKernelCreate),
        reinterpret_cast<void*>(&SplittingKernelExecute),
    };
    SplittingKernelPorts.clear();
    SplittingKernelRows = 0;
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = slot, .Words = {-1}}),
        {TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});

    ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
    ASSERT_TRUE(input.Push(0, MakeRowSet(2, &destroyCount)));
    input.Finish(0);
    for (int batch = 0; batch < 4; ++batch) {
        EXPECT_EQ(task.Execute(), ETaskResult::OK);
    }
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);

    EXPECT_EQ(SplittingKernelPorts,
        (std::vector<int64_t>{KernelNoInput, 0, KernelNoInput, 0, KernelNoInput, 0}));
    EXPECT_EQ(destroyCount.load(), 2);
    for (int64_t rows : {3, 3, 2, 2}) {
        TRowSet batch;
        ASSERT_EQ(output.Fetch(0, batch), EFetchResult::OK);
        EXPECT_EQ(batch.RowCount, rows);
        Release(&batch);
    }
    TRowSet none;
    EXPECT_EQ(output.Fetch(0, none), EFetchResult::FINISHED);
}

namespace {

// The answers a flush plays, one per call: an EKernelFlush and the rows of its output, 0 for
// none. Calls records each call's port and bound.
std::vector<std::pair<int64_t, int64_t>> FlushAnswers;
std::vector<std::pair<int64_t, uint64_t>> FlushCalls;

int64_t ScriptedKernelFlush(void*, int64_t port, uint64_t bound, TRowSet* output) {
    const auto [answer, rows] = FlushAnswers.at(FlushCalls.size());
    FlushCalls.emplace_back(port, bound);
    if (rows) {
        *output = RowsOnlyOutput(rows);
    }
    return answer;
}

// A bit per ended input of DroppingTwoPortKernelExecute.
int DroppingKernelEnded = 0;

// Takes every batch of either input and passes none on, preferring an open input; finishes
// when both ended.
int64_t DroppingTwoPortKernelExecute(void*, int64_t port, TRowSet* input, TRowSet* output) {
    if (input) {
        *output = TakingOutput(input, 0);
    } else if (port != KernelNoInput) {
        DroppingKernelEnded |= 1 << port;
    }
    if (DroppingKernelEnded == 3) {
        return KernelFinished;
    }
    return KernelPreferInput - (DroppingKernelEnded & 1);
}

// A kernel over `inputs` that runs `execute`, and flushes by the script.
std::unique_ptr<TKernelTask> MakeFlushingKernelTask(
    std::vector<std::pair<int64_t, int64_t>> answers,
    std::vector<TOneToOneConnection*> inputs,
    TOneToOneConnection& output,
    TKernelExecuteFn execute)
{
    FlushAnswers = std::move(answers);
    FlushCalls.clear();
    DroppingKernelEnded = 0;
    auto slot = std::make_shared<TKernelSlot>();
    slot->Fns = {
        reinterpret_cast<void*>(&DroppingKernelCreate),
        reinterpret_cast<void*>(execute),
        reinterpret_cast<void*>(&ScriptedKernelFlush),
    };
    std::vector<TInputPort> ports;
    for (auto* input : inputs) {
        ports.push_back(TInputPort{.Connection = input});
    }
    return std::make_unique<TKernelTask>(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = slot, .Words = {-1}}),
        std::move(ports), TOutputPort{.Connection = &output});
}

// A kernel that takes every batch and passes none on (DroppingKernelExecute), and flushes by
// the script.
std::unique_ptr<TKernelTask> MakeFlushingKernelTask(
    std::vector<std::pair<int64_t, int64_t>> answers, TOneToOneConnection& input, TOneToOneConnection& output)
{
    return MakeFlushingKernelTask(std::move(answers), {&input}, output, &DroppingKernelExecute);
}

using TFlushCalls = std::vector<std::pair<int64_t, uint64_t>>;

} // namespace

// A flush that fills an output is called again with the same bound once the output is out,
// also after the output was full; the bound it passes then goes after those outputs. Every run
// that pushes answers OK, which wakes the consumer.
TEST(SchedulerRuntimeAdapter, KernelTaskResumesAFlushThatFilledAnOutput) {
    TOneToOneConnection input(2);
    TOneToOneConnection output(1);
    auto task = MakeFlushingKernelTask(
        {{KernelFlushOutput, 1}, {KernelFlushOutput, 2}, {KernelFlushPassed, 0}}, input, output);
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    ASSERT_TRUE(input.PushWatermark(0, {.Time = 10}));

    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(task->Execute(), ETaskResult::BLOCKED_OUTPUT);
    EXPECT_EQ(LaneItems(output), (std::vector<std::string>{"r1"}));
    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(LaneItems(output), (std::vector<std::string>{"r2"}));
    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(LaneItems(output), (std::vector<std::string>{"w10"}));
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(FlushCalls, (TFlushCalls{{0, 10}, {0, 10}, {0, 10}}));
}

// A held bound is flushed again after each execute that asks for input, not on a wake that
// brings none, until the kernel passes it. A later bound of its port replaces it, and the
// port's end drops it.
TEST(SchedulerRuntimeAdapter, KernelTaskRetriesAHeldBoundAfterEachNeedInput) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(2);
    TOneToOneConnection output(2);
    auto task = MakeFlushingKernelTask(
        {{KernelFlushHeld, 0}, {KernelFlushHeld, 0}, {KernelFlushHeld, 0}, {KernelFlushPassed, 0},
            {KernelFlushHeld, 0}},
        input, output);
    ASSERT_TRUE(input.PushWatermark(0, {.Time = 10}));
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(FlushCalls, (TFlushCalls{{0, 10}}));

    ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(FlushCalls, (TFlushCalls{{0, 10}, {0, 10}}));
    ASSERT_TRUE(input.PushWatermark(0, {.Time = 20}));
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(LaneItems(output), (std::vector<std::string>{"w20"}));
    EXPECT_EQ(FlushCalls, (TFlushCalls{{0, 10}, {0, 10}, {0, 20}, {0, 20}}));

    ASSERT_TRUE(input.PushWatermark(0, {.Time = 30}));
    input.Finish(0);
    EXPECT_EQ(task->Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(LaneItems(output), (std::vector<std::string>{}));
    EXPECT_EQ(FlushCalls, (TFlushCalls{{0, 10}, {0, 10}, {0, 20}, {0, 20}, {0, 30}}));
    EXPECT_EQ(destroyCount.load(), 2);
}

// An idle mark flushes its time and goes on as one. Held, it goes on as a watermark once a
// batch of its port came: the port is no longer idle.
TEST(SchedulerRuntimeAdapter, KernelTaskEndsAHeldIdleMarkWithABatch) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(2);
    TOneToOneConnection output(2);
    auto task = MakeFlushingKernelTask(
        {{KernelFlushPassed, 0}, {KernelFlushHeld, 0}, {KernelFlushPassed, 0}}, input, output);
    ASSERT_TRUE(input.PushWatermark(0, {.Tag = TWatermark::IdleTag, .Time = 10}));
    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(LaneItems(output), (std::vector<std::string>{"i10"}));
    ASSERT_TRUE(input.PushWatermark(0, {.Tag = TWatermark::IdleTag, .Time = 20}));
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    ASSERT_TRUE(input.Push(0, MakeRowSet(1, &destroyCount)));
    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(LaneItems(output), (std::vector<std::string>{"w20"}));
    EXPECT_EQ(FlushCalls, (TFlushCalls{{0, 10}, {0, 20}, {0, 20}}));
    input.Finish(0);
    EXPECT_EQ(task->Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(destroyCount.load(), 1);
}

// An answer outside EKernelFlush fails the task.
TEST(SchedulerRuntimeAdapter, KernelTaskRejectsAFlushAnswerOutsideTheEnum) {
    TOneToOneConnection input(1);
    TOneToOneConnection output(1);
    auto task = MakeFlushingKernelTask({{KernelFlushHeld + 1, 0}}, input, output);
    ASSERT_TRUE(input.PushWatermark(0, {.Time = 10}));
    try {
        task->Execute();
        FAIL() << "the task took the answer";
    } catch (const std::logic_error& e) {
        EXPECT_NE(std::string(e.what()).find("the kernel's flush answered 4"), std::string::npos) << e.what();
    }
}

// Of the bounds held on several inputs, the retry after a need-input hands on only the first
// that passes: the bound of the next input waits for the next need-input, so the two never
// meet in one TPendingWatermark.
TEST(SchedulerRuntimeAdapter, KernelTaskRetriesHeldBoundsUntilOnePasses) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection left(2);
    TOneToOneConnection right(2);
    TOneToOneConnection output(2);
    auto task = MakeFlushingKernelTask(
        {{KernelFlushHeld, 0}, {KernelFlushHeld, 0}, {KernelFlushPassed, 0}, {KernelFlushPassed, 0}},
        {&left, &right}, output, &DroppingTwoPortKernelExecute);
    ASSERT_TRUE(left.PushWatermark(0, {.Time = 10}));
    ASSERT_TRUE(right.PushWatermark(0, {.Time = 20}));
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(FlushCalls, (TFlushCalls{{0, 10}, {1, 20}}));

    ASSERT_TRUE(left.Push(0, MakeRowSet(1, &destroyCount)));
    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(LaneItems(output), (std::vector<std::string>{"w10"}));
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(FlushCalls, (TFlushCalls{{0, 10}, {1, 20}, {0, 10}}));

    ASSERT_TRUE(right.Push(0, MakeRowSet(1, &destroyCount)));
    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(LaneItems(output), (std::vector<std::string>{"w20"}));
    EXPECT_EQ(FlushCalls, (TFlushCalls{{0, 10}, {1, 20}, {0, 10}, {1, 20}}));
    left.Finish(0);
    right.Finish(0);
    EXPECT_EQ(task->Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(destroyCount.load(), 2);
}

// A bound the kernel takes goes no further and is not flushed again; the rows its flush
// emitted before go out.
TEST(SchedulerRuntimeAdapter, KernelTaskPassesNoBoundTheKernelTakes) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(2);
    TOneToOneConnection output(2);
    auto task = MakeFlushingKernelTask({{KernelFlushOutput, 2}, {KernelFlushTaken, 0}}, input, output);
    ASSERT_TRUE(input.PushWatermark(0, {.Time = 10}));
    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    ASSERT_TRUE(input.Push(0, MakeRowSet(1, &destroyCount)));
    input.Finish(0);
    EXPECT_EQ(task->Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(LaneItems(output), (std::vector<std::string>{"r2"}));
    EXPECT_EQ(FlushCalls, (TFlushCalls{{0, 10}, {0, 10}}));
    EXPECT_EQ(destroyCount.load(), 1);
}

namespace {

// Passes every batch on, and every watermark.
int64_t PassingKernelExecute(void*, int64_t port, TRowSet* input, TRowSet* output) {
    if (port == KernelNoInput) {
        return KernelNeedInput;
    }
    if (!input) {
        return KernelFinished;
    }
    *output = TakingOutput(input, input->RowCount);
    return KernelNeedInput;
}

int64_t PassingKernelFlush(void*, int64_t, uint64_t, TRowSet*) {
    return KernelFlushPassed;
}

// And gives three rows more at the end.
int64_t AddingKernelExecute(void* state, int64_t port, TRowSet* input, TRowSet* output) {
    const auto status = PassingKernelExecute(state, port, input, output);
    if (status == KernelFinished) {
        *output = RowsOnlyOutput(3);
    }
    return status;
}

std::shared_ptr<const TKernelCode> PassingKernelCode(TKernelExecuteFn execute = &PassingKernelExecute) {
    auto slot = std::make_shared<TKernelSlot>();
    slot->Fns = {
        reinterpret_cast<void*>(&DroppingKernelCreate),
        reinterpret_cast<void*>(execute),
        reinterpret_cast<void*>(&PassingKernelFlush),
    };
    return std::make_shared<TKernelCode>(TKernelCode{.Slot = slot, .Words = {-1}});
}

} // namespace

// A source that gives its last batch with FINISHED ends its task in the run of that batch, also
// when that batch fills the output and when a kernel task reads the source. Only what comes after
// the batch waits for room: a watermark of the source, rows that the kernel gives at the end.
TEST(SchedulerRuntimeAdapter, TaskEndsWithTheLastBatchOfItsSource) {
    const auto next = [](void* state, TRowSet& rowSet) {
        auto& left = *static_cast<int64_t*>(state);
        rowSet = TRowSet{.RowCount = left, .RefCount = 1};
        return left && --left ? ETaskResult::OK : ETaskResult::FINISHED;
    };
    const auto code = std::make_shared<TSourceCode>(next, next);
    auto marked = std::make_shared<TSourceCode>(*code);
    marked->Watermark = [](void* state) {
        return *static_cast<int64_t*>(state) ? TWatermark{} : TWatermark{.Time = 10};
    };
    // What each run leaves in the output, which is then emptied, up to the run that ends the task.
    using TRuns = std::vector<std::vector<std::string>>;
    const auto runs = [](size_t capacity, const auto& makeTask) {
        TOneToOneConnection lane(capacity);
        const auto task = makeTask(TOutputPort{.Connection = &lane});
        TRuns items;
        for (bool finished = false; !finished && items.size() < 10;) {
            finished = task->Execute() == ETaskResult::FINISHED;
            items.push_back(LaneItems(lane));
        }
        return items;
    };
    const auto source = [](const auto& code) {
        return [code](TOutputPort output) {
            return std::make_unique<TSourceTask>(code, std::make_shared<int64_t>(2), output);
        };
    };
    const auto kernel = [&](TKernelExecuteFn execute) {
        return [&, execute](TOutputPort output) {
            return std::make_unique<TKernelTask>(PassingKernelCode(execute), source(code)(TOutputPort{}), output);
        };
    };
    for (size_t capacity : {1, 2}) {
        SCOPED_TRACE(capacity);
        EXPECT_EQ(runs(capacity, source(code)), (TRuns{{"r2"}, {"r1"}}));
        EXPECT_EQ(runs(capacity, kernel(&PassingKernelExecute)), (TRuns{{"r2"}, {"r1"}}));
    }
    EXPECT_EQ(runs(1, source(marked)), (TRuns{{"r2"}, {"r1"}, {"w10"}}));
    EXPECT_EQ(runs(2, source(marked)), (TRuns{{"r2"}, {"r1", "w10"}}));
    EXPECT_EQ(runs(1, kernel(&AddingKernelExecute)), (TRuns{{"r2"}, {"r1"}, {"r3"}}));
    EXPECT_EQ(runs(2, kernel(&AddingKernelExecute)), (TRuns{{"r2"}, {"r1", "r3"}}));
}

// A bound a kernel task passes wakes its consumer on the threaded scheduler, also when the
// task reads its scan itself and the bound rises while the source waits.
TEST(SchedulerRuntimeAdapter, KernelTaskWatermarkReachesItsConsumerWhileTheSourceWaits) {
    for (const auto head : {EWatermarkHead::Kernel, EWatermarkHead::ScanLane}) {
        SCOPED_TRACE(static_cast<int>(head));
        ExpectWatermarkWhileTheSourceWaits(head, PassingKernelCode());
    }
}

namespace {

struct TScriptedStep {
    int64_t Status = KernelNeedInput;
    int64_t Rows = 0;
};

std::vector<TScriptedStep> ScriptedKernelSteps;
std::vector<int64_t> ScriptedKernelPorts;
std::atomic<int> ScriptedKernelOutputReleases = 0;

// Plays one step per call: an output of Rows rows, whose owner record holds a
// row set that counts its release, and Status.
int64_t ScriptedKernelExecute(void*, int64_t port, TRowSet*, TRowSet* output) {
    const auto step = ScriptedKernelSteps.at(ScriptedKernelPorts.size());
    ScriptedKernelPorts.push_back(port);
    auto* taken = static_cast<TRowSet*>(qdb_alloc(sizeof(TRowSet)));
    *taken = MakeRowSet(0, &ScriptedKernelOutputReleases);
    auto* owners = static_cast<int64_t*>(qdb_alloc(3 * sizeof(int64_t)));
    owners[0] = 0;
    owners[1] = 1;
    owners[2] = reinterpret_cast<int64_t>(taken);
    *output = {.RowCount = step.Rows, .Private = owners, .RefCount = 1};
    return step.Status;
}

std::unique_ptr<TKernelTask> MakeScriptedKernelTask(
    std::vector<TScriptedStep> steps, TOneToOneConnection& input, TOneToOneConnection& output)
{
    ScriptedKernelSteps = std::move(steps);
    ScriptedKernelPorts.clear();
    ScriptedKernelOutputReleases = 0;
    auto slot = std::make_shared<TKernelSlot>();
    slot->Fns = {
        reinterpret_cast<void*>(&DroppingKernelCreate),
        reinterpret_cast<void*>(&ScriptedKernelExecute),
    };
    return std::make_unique<TKernelTask>(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = slot, .Words = {-1}}),
        std::vector{TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
}

} // namespace

// One run reads on until the kernel fills an output, and leaves the rest of the
// input to the next run.
TEST(SchedulerRuntimeAdapter, KernelTaskReadsOnUntilTheKernelHasOutput) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(4);
    TOneToOneConnection output(2);
    auto task = MakeScriptedKernelTask(
        {{KernelNeedInput, 0}, {KernelNeedInput, 0}, {KernelNeedInput, 0}, {KernelNeedInput, 1},
            {KernelNeedInput, 0}},
        input, output);
    for (int batch = 0; batch < 4; ++batch) {
        ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
    }

    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(ScriptedKernelPorts, (std::vector<int64_t>{KernelNoInput, 0, 0, 0}));
    EXPECT_EQ(destroyCount.load(), 3);
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(destroyCount.load(), 4);
}

// A full output stops the task between HAS_OUTPUT and the call without input;
// an output that comes with FINISHED still goes out before the end.
TEST(SchedulerRuntimeAdapter, KernelTaskWaitsForRoomWhileTheKernelHasOutput) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(1);
    TOneToOneConnection output(1);
    auto task = MakeScriptedKernelTask(
        {{KernelNeedInput, 0}, {KernelHasOutput, 1}, {KernelNeedInput, 2}, {KernelFinished, 3}},
        input, output);
    ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
    input.Finish(0);
    const auto drain = [&](int64_t rows) {
        TRowSet batch;
        ASSERT_EQ(output.Fetch(0, batch), EFetchResult::OK);
        EXPECT_EQ(batch.RowCount, rows);
        Release(&batch);
    };

    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(task->Execute(), ETaskResult::BLOCKED_OUTPUT);
    EXPECT_EQ(ScriptedKernelPorts, (std::vector<int64_t>{KernelNoInput, 0}));
    drain(1);
    EXPECT_EQ(task->Execute(), ETaskResult::OK);
    EXPECT_EQ(task->Execute(), ETaskResult::BLOCKED_OUTPUT);
    drain(2);
    EXPECT_EQ(task->Execute(), ETaskResult::FINISHED);
    drain(3);
    TRowSet none;
    EXPECT_EQ(output.Fetch(0, none), EFetchResult::FINISHED);

    EXPECT_EQ(ScriptedKernelPorts, (std::vector<int64_t>{KernelNoInput, 0, KernelNoInput, 0}));
    EXPECT_EQ(destroyCount.load(), 1);
    EXPECT_EQ(ScriptedKernelOutputReleases.load(), 4);
}

// A status outside the loop fails the task and still releases the output.
TEST(SchedulerRuntimeAdapter, KernelTaskRejectsAStatusOutsideTheLoop) {
    struct TCase {
        int64_t Status;
        bool InputEnded;
        std::string Error;
    };
    for (const auto& [status, inputEnded, error] : {
            TCase{KernelNeedInput, true, "the kernel asks for input 0 after its end"},
            TCase{KernelError, false, "the kernel failed with status ERROR"},
            TCase{1, false, "the kernel asks for input 1 of 1"},
            TCase{KernelPreferInput, true, "the kernel asks for input 0 after its end"},
            TCase{KernelPreferInput - 1, false, "the kernel asks for input 1 of 1"}}) {
        std::atomic<int> destroyCount = 0;
        TOneToOneConnection input(1);
        TOneToOneConnection output(1);
        auto task = MakeScriptedKernelTask({{KernelNeedInput, 0}, {status, 2}}, input, output);
        if (inputEnded) {
            input.Finish(0);
        } else {
            ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
        }
        try {
            task->Execute();
            ADD_FAILURE() << "status " << status << " passed";
        } catch (const std::logic_error& e) {
            EXPECT_NE(std::string(e.what()).find(error), std::string::npos) << e.what();
        }
        EXPECT_EQ(ScriptedKernelOutputReleases.load(), 2) << status;
        EXPECT_EQ(destroyCount.load(), inputEnded ? 0 : 1) << status;
        TRowSet none;
        EXPECT_EQ(output.Fetch(0, none), EFetchResult::NO_DATA) << status;
    }
}

namespace {

std::vector<int64_t> TwoPortKernelPorts;

// Reads input 1 to its end, then input 0, and passes every batch on.
int64_t TwoPortKernelExecute(void*, int64_t port, TRowSet* input, TRowSet* output) {
    TwoPortKernelPorts.push_back(port);
    if (port == KernelNoInput) {
        return 1;
    }
    if (!input) {
        return port == 1 ? KernelNeedInput : KernelFinished;
    }
    *output = TakingOutput(input, input->RowCount);
    return port;
}

} // namespace

// The kernel names the port of every batch: the task reads only that input and
// feeds null at the end of each.
TEST(SchedulerRuntimeAdapter, KernelTaskReadsThePortTheKernelAsksFor) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection left(2);
    TOneToOneConnection right(2);
    TOneToOneConnection output(8);
    auto slot = std::make_shared<TKernelSlot>();
    slot->Fns = {
        reinterpret_cast<void*>(&DroppingKernelCreate),
        reinterpret_cast<void*>(&TwoPortKernelExecute),
    };
    TwoPortKernelPorts.clear();
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = slot, .Words = {-1}}),
        {TInputPort{.Connection = &left}, TInputPort{.Connection = &right}},
        TOutputPort{.Connection = &output});

    // A batch of the other input stays where it is.
    ASSERT_TRUE(left.Push(0, MakeRowSet(1, &destroyCount)));
    EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
    ASSERT_TRUE(right.Push(0, MakeRowSet(2, &destroyCount)));
    right.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    left.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);

    EXPECT_EQ(TwoPortKernelPorts, (std::vector<int64_t>{KernelNoInput, 1, 1, 0, 0}));
    for (int64_t rows : {2, 1}) {
        TRowSet batch;
        ASSERT_EQ(output.Fetch(0, batch), EFetchResult::OK);
        EXPECT_EQ(batch.RowCount, rows);
        Release(&batch);
    }
    TRowSet none;
    EXPECT_EQ(output.Fetch(0, none), EFetchResult::FINISHED);
    EXPECT_EQ(destroyCount.load(), 2);
}

namespace {

// Prefers input 1 until it ends, then reads input 0 to its end.
int64_t PreferringKernelExecute(void*, int64_t port, TRowSet* input, TRowSet*) {
    TwoPortKernelPorts.push_back(port);
    if (input || port == KernelNoInput) {
        return KernelPreferInput - 1;
    }
    return port == 1 ? KernelNeedInput : KernelFinished;
}

} // namespace

// The task reads the preferred input first, another open one when that has no
// batch, and never the end of an input twice.
TEST(SchedulerRuntimeAdapter, KernelTaskReadsAnotherInputWhileThePreferredIsEmpty) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection left(2);
    TOneToOneConnection right(2);
    TOneToOneConnection output(1);
    auto slot = std::make_shared<TKernelSlot>();
    slot->Fns = {
        reinterpret_cast<void*>(&DroppingKernelCreate),
        reinterpret_cast<void*>(&PreferringKernelExecute),
    };
    TwoPortKernelPorts.clear();
    TKernelTask task(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = slot, .Words = {-1}}),
        {TInputPort{.Connection = &left}, TInputPort{.Connection = &right}},
        TOutputPort{.Connection = &output});

    ASSERT_TRUE(left.Push(0, MakeRowSet(1, &destroyCount)));
    EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
    ASSERT_TRUE(left.Push(0, MakeRowSet(1, &destroyCount)));
    ASSERT_TRUE(right.Push(0, MakeRowSet(1, &destroyCount)));
    EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
    right.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::NEED_DATA);
    left.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);

    EXPECT_EQ(TwoPortKernelPorts, (std::vector<int64_t>{KernelNoInput, 0, 1, 0, 1, 0}));
    EXPECT_EQ(destroyCount.load(), 3);
}

namespace {

enum class EKeeping {
    GivesBack,
    TakesTheLast,
    // Takes the last, then fails, as a call can after a take.
    ThrowsAfterTake,
    KeepsTwice,
};

std::vector<TRowSet*> KeepingKernelKept;
EKeeping KeepingKernelMode = EKeeping::GivesBack;

// Keeps every batch past its call. At the end of its input it gives them back,
// or first moves the last one into its output.
int64_t KeepingKernelExecute(void*, int64_t port, TRowSet* input, TRowSet* output) {
    if (port == KernelNoInput) {
        return KernelNeedInput;
    }
    if (input) {
        KeepingKernelKept.push_back(qdb_kernel_keep(input));
        if (KeepingKernelMode == EKeeping::KeepsTwice) {
            qdb_kernel_keep(input);
        }
        return KernelNeedInput;
    }
    if (KeepingKernelMode != EKeeping::GivesBack) {
        auto* last = KeepingKernelKept.back();
        KeepingKernelKept.pop_back();
        *output = TakingOutput(last, last->RowCount);
        qdb_kernel_forget(last);
        if (KeepingKernelMode == EKeeping::ThrowsAfterTake) {
            throw std::runtime_error("the kernel fails after a take");
        }
    }
    for (auto* kept : KeepingKernelKept) {
        qdb_kernel_release(kept);
    }
    KeepingKernelKept.clear();
    return KernelFinished;
}

std::unique_ptr<TKernelTask> MakeKeepingKernelTask(
    EKeeping mode, TOneToOneConnection& input, TOneToOneConnection& output)
{
    KeepingKernelKept.clear();
    KeepingKernelMode = mode;
    auto slot = std::make_shared<TKernelSlot>();
    slot->Fns = {
        reinterpret_cast<void*>(&DroppingKernelCreate),
        reinterpret_cast<void*>(&KeepingKernelExecute),
    };
    return std::make_unique<TKernelTask>(
        std::make_shared<TKernelCode>(TKernelCode{.Slot = slot, .Words = {-1}}),
        std::vector{TInputPort{.Connection = &input}}, TOutputPort{.Connection = &output});
}

} // namespace

// Kept batches outlive their calls until the kernel gives them back.
TEST(SchedulerRuntimeAdapter, KernelTaskReleasesTheBatchesTheKernelGivesBack) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(2);
    TOneToOneConnection output(1);
    auto task = MakeKeepingKernelTask(EKeeping::GivesBack, input, output);
    ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
    ASSERT_TRUE(input.Push(0, MakeRowSet(2, &destroyCount)));
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(destroyCount.load(), 0);
    input.Finish(0);
    EXPECT_EQ(task->Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(destroyCount.load(), 2);
    task.reset();
    EXPECT_EQ(destroyCount.load(), 2);
}

// A batch moved into an output is released once, by the output, even after
// the task is gone and on another thread.
TEST(SchedulerRuntimeAdapter, KernelTaskLeavesATakenBatchToItsOutput) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(2);
    TOneToOneConnection output(1);
    auto task = MakeKeepingKernelTask(EKeeping::TakesTheLast, input, output);
    ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
    ASSERT_TRUE(input.Push(0, MakeRowSet(2, &destroyCount)));
    input.Finish(0);
    EXPECT_EQ(task->Execute(), ETaskResult::FINISHED);
    // The first batch went back; the second is in the output.
    EXPECT_EQ(destroyCount.load(), 1);
    task.reset();
    EXPECT_EQ(destroyCount.load(), 1);
    std::thread([&] {
        TRowSet batch;
        ASSERT_EQ(output.Fetch(0, batch), EFetchResult::OK);
        EXPECT_EQ(batch.RowCount, 2);
        Release(&batch);
    }).join();
    EXPECT_EQ(destroyCount.load(), 2);
}

// A task that ends early (cancel, LIMIT, error) releases what the kernel keeps.
TEST(SchedulerRuntimeAdapter, KernelTaskReleasesKeptBatchesWhenItEndsEarly) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(2);
    TOneToOneConnection output(1);
    auto task = MakeKeepingKernelTask(EKeeping::GivesBack, input, output);
    ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
    ASSERT_TRUE(input.Push(0, MakeRowSet(2, &destroyCount)));
    EXPECT_EQ(task->Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(destroyCount.load(), 0);
    task.reset();
    EXPECT_EQ(destroyCount.load(), 2);
}

// A call that fails after a take releases the taken batch through the output it
// was building; the task's end releases the batch it still keeps.
TEST(SchedulerRuntimeAdapter, KernelTaskReleasesATakenBatchWhenTheCallFails) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(2);
    TOneToOneConnection output(1);
    auto task = MakeKeepingKernelTask(EKeeping::ThrowsAfterTake, input, output);
    ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
    ASSERT_TRUE(input.Push(0, MakeRowSet(2, &destroyCount)));
    input.Finish(0);
    EXPECT_THROW(task->Execute(), std::runtime_error);
    EXPECT_EQ(destroyCount.load(), 1);
    task.reset();
    EXPECT_EQ(destroyCount.load(), 2);
}

// A second keep of a batch fails instead of returning a copy that owns nothing.
TEST(SchedulerRuntimeAdapter, KernelTaskRejectsASecondKeep) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection input(1);
    TOneToOneConnection output(1);
    auto task = MakeKeepingKernelTask(EKeeping::KeepsTwice, input, output);
    ASSERT_TRUE(input.Push(0, MakeRowSet(3, &destroyCount)));
    try {
        task->Execute();
        ADD_FAILURE() << "the second keep did not fail";
    } catch (const std::logic_error& error) {
        EXPECT_STREQ(error.what(), "qdb_kernel_keep: the batch is not the call's input, or is kept already");
    }
    EXPECT_EQ(destroyCount.load(), 0);
    task.reset();
    EXPECT_EQ(destroyCount.load(), 1);
}

TEST(SchedulerRuntimeAdapter, HashShuffleTreatsFullSelectionAsNoSelection) {
    for (bool withSelection : {false, true}) {
        std::atomic<int> destroyCount = 0;
        TOneToOneConnection input(1);
        TShuffleOutputs output(2, 2);

        std::vector<uint8_t> selection = {1, 0xff, 2, 1};
        auto rowSet = MakeInt64RowSet({2, 3, 4, 5}, &destroyCount);
        rowSet.Selection = withSelection ? selection.data() : nullptr;
        ASSERT_TRUE(input.Push(0, std::move(rowSet)));
        input.Finish(0);

        auto code = std::make_shared<THashShuffleCode>(HashSelectedValues);
        code->OutputHash = true;
        THashShuffleTask task(
            code, TInputPort{.Connection = &input}, output.Ports());
        EXPECT_EQ(task.Execute(), ETaskResult::OK);

        const auto even = FetchSelectedRows(output[0], 0);
        EXPECT_EQ(even.Values, (std::vector<int64_t>{2, 4})) << withSelection;
        EXPECT_EQ(even.Hashes, (std::vector<uint64_t>{2, 4})) << withSelection;
        const auto odd = FetchSelectedRows(output[1], 0);
        EXPECT_EQ(odd.Values, (std::vector<int64_t>{3, 5})) << withSelection;
        EXPECT_EQ(odd.Hashes, (std::vector<uint64_t>{3, 5})) << withSelection;
    }
}

uint64_t NextRandom(uint64_t& state) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

// The partition of a row is hash mod partitions: divisors with and without a
// power of two, hashes at the 32- and 64-bit edges and next to multiples of the
// divisor. Above 32 partitions, Routes send partition p to digit k of p in base
// 7, and six runs read the whole partition back.
TEST(SchedulerRuntimeAdapter, HashShuffleRoutesEveryHashModPartitions) {
    for (uint64_t partitions : {1, 2, 3, 7, 16, 18, 32, 1000, 1024, 65521, 65536, 65539}) {
        SCOPED_TRACE(partitions);
        std::vector<uint64_t> hashes = {0, 1, 2, 3, 31, 32, 33, 0xffffffffull, 1ull << 32,
            (1ull << 32) + 1, (1ull << 63) - 1, 1ull << 63, (1ull << 63) + 1, ~0ull - 1, ~0ull};
        const std::initializer_list<uint64_t> multiples = {
            partitions, partitions * 1000003, ~uint64_t{0} / partitions * partitions};
        for (uint64_t multiple : multiples) {
            hashes.insert(hashes.end(), {multiple - 1, multiple, multiple + 1});
        }
        uint64_t state = 88172645463325252ull;
        while (hashes.size() < 4096) {
            hashes.push_back(NextRandom(state));
        }

        // The output of every row; `outputs` for a row that got none.
        auto scatter = [&](size_t outputs, std::vector<uint32_t> routes) {
            std::atomic<int> destroyed = 0;
            TOneToOneConnection input(1);
            TShuffleOutputs output(1, outputs);
            auto rowSet = MakeRowSet(static_cast<int64_t>(hashes.size()), &destroyed);
            rowSet.Hash = hashes.data();
            EXPECT_TRUE(input.Push(0, std::move(rowSet)));
            input.Finish(0);
            auto code = std::make_shared<THashShuffleCode>([](TRowSet*, uint64_t*) {
                ADD_FAILURE() << "shuffle recomputed input hashes";
                return false;
            });
            code->UseInputHash = true;
            code->Routes = std::move(routes);
            THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
            EXPECT_EQ(task.Execute(), ETaskResult::OK);
            std::vector<uint64_t> routed(hashes.size(), outputs);
            for (size_t dst = 0; dst < outputs; ++dst) {
                TRowSet batch{};
                if (output[dst].Fetch(0, batch) != EFetchResult::OK) {
                    continue;
                }
                for (int64_t row = 0; row < batch.RowCount; ++row) {
                    if (!batch.Selection || batch.Selection[row] != 0) {
                        routed[row] = dst;
                    }
                }
                Release(&batch);
            }
            EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
            return routed;
        };

        std::vector<uint64_t> partitionOf(hashes.size(), 0);
        if (partitions <= 32) {
            partitionOf = scatter(partitions, {});
        } else {
            uint64_t scale = 1;
            for (int digit = 0; digit < 6; ++digit, scale *= 7) {
                std::vector<uint32_t> routes(partitions);
                for (uint64_t partition = 0; partition < partitions; ++partition) {
                    routes[partition] = static_cast<uint32_t>(partition / scale % 7);
                }
                const auto routed = scatter(7, std::move(routes));
                for (size_t row = 0; row < hashes.size(); ++row) {
                    partitionOf[row] += routed[row] * scale;
                }
            }
        }
        size_t wrong = 0;
        for (size_t row = 0; row < hashes.size(); ++row) {
            if (partitionOf[row] != hashes[row] % partitions && wrong++ == 0) {
                ADD_FAILURE() << "hash " << hashes[row] << " went to partition " << partitionOf[row]
                    << " instead of " << hashes[row] % partitions;
            }
        }
        EXPECT_EQ(wrong, 0u);
    }
}

// Fixed widths 1, 2, 4, 8 (the key, whose value is the hash), 16 and 3, a
// bitmap, and strings with 32- and 64-bit offsets.
const std::vector<TValueLayout> WideLayouts = {
    {.Width = 1}, {.Width = 2}, {.Width = 4}, {.Width = 8}, {.Width = 16}, {.Width = 3},
    {.Bitmap = true}, {}, {},
};
constexpr size_t WideKey = 3;

struct TWideBatch {
    std::vector<std::vector<char>> Data;
    std::vector<std::vector<uint8_t>> Masks;
    std::vector<int32_t> Offsets32;
    std::vector<int64_t> Offsets64;
    std::vector<uint8_t> Selection;
    std::vector<TColumn> Columns;
    std::atomic<int>* Destroyed = nullptr;
};

enum class EWideSelection { Dense, Sparse, Empty };

// Every column but the key has nulls when `nullable`; a null holds nonzero
// bytes and a nonzero string length, which the gather must not copy.
TRowSet MakeWideBatch(int64_t rows, uint64_t seed, bool nullable, EWideSelection selection,
    std::atomic<int>* destroyed)
{
    auto data = std::make_unique<TWideBatch>();
    data->Destroyed = destroyed;
    data->Data.resize(WideLayouts.size());
    data->Masks.resize(WideLayouts.size());
    auto isNull = [&](size_t column, int64_t row) {
        return nullable && column != WideKey && (row + static_cast<int64_t>(column)) % 5 == 0;
    };
    for (size_t column = 0; column < WideLayouts.size(); ++column) {
        const auto& layout = WideLayouts[column];
        auto& values = data->Data[column];
        if (layout.IsString()) {
            continue;
        }
        if (layout.Bitmap) {
            values.assign((rows + 3 + 7) / 8, 0);
            for (auto& byte : values) {
                byte = static_cast<char>(NextRandom(seed));
            }
        } else {
            values.resize(static_cast<size_t>(rows * layout.Width));
            for (int64_t row = 0; row < rows; ++row) {
                for (int32_t byte = 0; byte < layout.Width; ++byte) {
                    values[row * layout.Width + byte] = isNull(column, row)
                        ? char(0xab)
                        : static_cast<char>(NextRandom(seed));
                }
            }
        }
    }
    std::string text;
    data->Offsets32.push_back(0);
    data->Offsets64.push_back(0);
    for (int64_t row = 0; row < rows; ++row) {
        const size_t length = NextRandom(seed) % 13;
        for (size_t i = 0; i < length; ++i) {
            text.push_back(static_cast<char>('a' + NextRandom(seed) % 26));
        }
        data->Offsets32.push_back(static_cast<int32_t>(text.size()));
        data->Offsets64.push_back(static_cast<int64_t>(text.size()));
    }
    data->Data[7].assign(text.begin(), text.end());
    data->Data[8].assign(text.rbegin(), text.rend());
    for (size_t column = 0; column < WideLayouts.size(); ++column) {
        // Validity starts at bit 5 in every column, bitmap values at bit 3.
        const int32_t maskOffset = 5;
        TColumn col{
            .Data = data->Data[column].data(),
            .DataBitOffset = WideLayouts[column].Bitmap ? 3 : 0,
            .Mask = nullptr,
            .Offsets = nullptr,
            .OffsetWidth = 0,
        };
        if (nullable && column != WideKey) {
            auto& mask = data->Masks[column];
            mask.assign((rows + maskOffset + 7) / 8, 0xff);
            for (int64_t row = 0; row < rows; ++row) {
                if (isNull(column, row)) {
                    const int64_t bit = row + maskOffset;
                    mask[bit / 8] &= ~(uint8_t(1) << (bit % 8));
                }
            }
            col.Mask = mask.data();
            col.MaskBitOffset = maskOffset;
        }
        if (column == 7) {
            col.Offsets = data->Offsets32.data();
            col.OffsetWidth = 4;
        } else if (column == 8) {
            col.Offsets = data->Offsets64.data();
            col.OffsetWidth = 8;
        }
        data->Columns.push_back(col);
    }
    if (selection != EWideSelection::Dense) {
        data->Selection.assign(rows, 0);
        for (int64_t row = 3; selection == EWideSelection::Sparse && row < rows; row += 8) {
            data->Selection[row] = 1;
        }
    }
    auto* batch = data.release();
    return TRowSet{
        .ColumnCount = static_cast<int64_t>(batch->Columns.size()),
        .RowCount = rows,
        .Columns = batch->Columns.data(),
        .Selection = batch->Selection.empty() ? nullptr : batch->Selection.data(),
        .Destroy = [](TRowSet* rowSet) {
            auto* batch = static_cast<TWideBatch*>(rowSet->Private);
            ++*batch->Destroyed;
            delete batch;
        },
        .Private = batch,
        .RefCount = 1,
    };
}

// The values of one row, nullopt for a null.
using TWideRow = std::vector<std::optional<std::string>>;

TWideRow WideRow(const TRowSet& rowSet, int64_t row) {
    TWideRow out;
    for (size_t column = 0; column < WideLayouts.size(); ++column) {
        const auto& layout = WideLayouts[column];
        const TColumn& col = rowSet.Columns[column];
        if (col.Mask) {
            const int64_t bit = col.MaskBitOffset + row;
            if (((col.Mask[bit / 8] >> (bit % 8)) & 1) == 0) {
                out.emplace_back();
                continue;
            }
        }
        if (layout.IsString()) {
            auto offset = [&](int64_t i) {
                return col.OffsetWidth == 8
                    ? static_cast<const int64_t*>(col.Offsets)[i]
                    : static_cast<const int32_t*>(col.Offsets)[i];
            };
            out.emplace_back(std::string(col.Data + offset(row), col.Data + offset(row + 1)));
        } else if (layout.Bitmap) {
            const int64_t bit = col.DataBitOffset + row;
            out.emplace_back(((col.Data[bit / 8] >> (bit % 8)) & 1) ? "1" : "0");
        } else {
            out.emplace_back(std::string(col.Data + row * layout.Width, layout.Width));
        }
    }
    return out;
}

uint64_t WideKeyOf(const TRowSet& rowSet, int64_t row) {
    uint64_t key = 0;
    std::memcpy(&key, rowSet.Columns[WideKey].Data + row * 8, sizeof(key));
    return key;
}

// Every value of every layout arrives unchanged and in order in the partition of
// its key, a copied null as zeros, also from batches of several portions, and with
// its hash unless the consumer reads none. A many-to-one shuffle forwards a dense
// batch that fills an output alone.
TEST(SchedulerRuntimeAdapter, HashShuffleCopiesEveryValueLayout) {
    const std::vector<std::pair<EWideSelection, bool>> batches = {
        {EWideSelection::Dense, true}, {EWideSelection::Sparse, true},
        {EWideSelection::Empty, true}, {EWideSelection::Dense, false},
        {EWideSelection::Sparse, false},
    };
    struct TTargets {
        size_t Rows;
        size_t Bytes;
        int64_t BatchRows = 300;
    };
    // In both orders, so that a mask can also start after rows without nulls.
    auto check = [&](TTargets targets, bool reversed, size_t partitions, bool outputHash = true) {
        SCOPED_TRACE(testing::Message() << "rows " << targets.Rows << " bytes " << targets.Bytes
            << " batch rows " << targets.BatchRows << " reversed " << reversed << " partitions " << partitions
            << " output hash " << outputHash);
        std::atomic<int> destroyed = 0;
        TOneToOneConnection input(batches.size());
        TShuffleOutputs output(1024, partitions);
        std::vector<std::vector<TWideRow>> expected(partitions);
        std::vector<std::vector<uint64_t>> expectedHashes(partitions);
        std::vector<const TColumn*> inputColumns;
        for (size_t n = 0; n < batches.size(); ++n) {
            const size_t i = reversed ? batches.size() - 1 - n : n;
            auto rowSet = MakeWideBatch(targets.BatchRows, 1000 + i, batches[i].second, batches[i].first, &destroyed);
            for (int64_t row = 0; row < rowSet.RowCount; ++row) {
                if (rowSet.Selection && rowSet.Selection[row] == 0) {
                    continue;
                }
                const uint64_t key = WideKeyOf(rowSet, row);
                expected[key % partitions].push_back(WideRow(rowSet, row));
                if (outputHash) {
                    expectedHashes[key % partitions].push_back(key);
                }
            }
            inputColumns.push_back(rowSet.Columns);
            ASSERT_TRUE(input.Push(0, std::move(rowSet)));
        }
        input.Finish(0);

        auto code = std::make_shared<THashShuffleCode>(
            [](TRowSet* batch, uint64_t* hashes) {
                for (int64_t row = 0; row < batch->RowCount; ++row) {
                    if (!batch->Selection || batch->Selection[row] != 0) {
                        hashes[row] = WideKeyOf(*batch, row);
                    }
                }
                return true;
            },
            WideLayouts, targets.Rows, targets.Rows, targets.Bytes);
        code->OutputHash = outputHash;
        THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
        for (size_t i = 0; i < batches.size(); ++i) {
            EXPECT_EQ(task.Execute(), ETaskResult::OK);
        }
        EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);

        size_t emitted = 0;
        for (size_t dst = 0; dst < partitions; ++dst) {
            std::vector<TWideRow> rows;
            std::vector<uint64_t> hashes;
            TRowSet result{};
            while (output[dst].Fetch(0, result) == EFetchResult::OK) {
                ++emitted;
                const bool forwarded = std::ranges::find(inputColumns, result.Columns) != inputColumns.end();
                EXPECT_TRUE(!forwarded || partitions == 1);
                EXPECT_TRUE(forwarded || result.Selection == nullptr);
                for (int64_t row = 0; row < result.RowCount; ++row) {
                    if (result.Selection && result.Selection[row] == 0) {
                        continue;
                    }
                    rows.push_back(WideRow(result, row));
                    if (result.Hash) {
                        hashes.push_back(result.Hash[row]);
                    }
                    for (size_t column = 0; column < WideLayouts.size(); ++column) {
                        if (forwarded || rows.back()[column]) {
                            continue;
                        }
                        const auto& col = result.Columns[column];
                        const int32_t width = WideLayouts[column].Width;
                        if (WideLayouts[column].IsString()) {
                            const auto* offsets = static_cast<const int64_t*>(col.Offsets);
                            EXPECT_EQ(offsets[row + 1], offsets[row]) << "column " << column;
                        } else if (width > 0) {
                            EXPECT_EQ(std::string(col.Data + row * width, width), std::string(width, '\0'))
                                << "column " << column;
                        }
                    }
                }
                Release(&result);
                result = {};
            }
            EXPECT_EQ(rows, expected[dst]) << "partition " << dst;
            if (partitions > 1) {
                EXPECT_EQ(hashes, expectedHashes[dst]) << "partition " << dst;
            }
        }
        EXPECT_GE(emitted, partitions);
        EXPECT_EQ(destroyed.load(), static_cast<int>(batches.size()));
    };
    for (const auto targets : {TTargets{4096, 0}, TTargets{7, 0}, TTargets{64, 1000}, TTargets{1000, 0, 20000}}) {
        for (bool reversed : {false, true}) {
            for (size_t partitions : {1, 2, 16, 18, 32}) {
                check(targets, reversed, partitions);
            }
        }
    }
    check({64, 1000}, false, 16, /*outputHash=*/false);
}

// String payload counts against the byte target: three 40-byte strings fill a
// 100-byte output long before its 12-row cap.
TEST(SchedulerRuntimeAdapter, HashShuffleEmitsAtTheByteTargetOfItsStrings) {
    std::atomic<int> destroyed = 0;
    TOneToOneConnection input(1);
    TShuffleOutputs output(1, 1);
    auto code = NoHashShuffleCode(TValueLayout{}, 64, 64, 100);
    THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
    auto data = std::make_unique<TShufflePayload>();
    data->Destroyed = &destroyed;
    data->Data = std::string(160, 'y');
    data->Offsets32 = {0, 40, 80, 120, 160};
    data->Column = {.Data = data->Data.data(), .Offsets = data->Offsets32.data(), .OffsetWidth = 4};
    auto rowSet = PayloadRowSet(std::move(data), 4);
    std::vector<uint8_t> selection = {1, 1, 0, 1};
    rowSet.Selection = selection.data();
    ASSERT_TRUE(input.Push(0, std::move(rowSet)));
    EXPECT_EQ(task.Execute(), ETaskResult::OK);
    TRowSet result{};
    ASSERT_EQ(output[0].Fetch(0, result), EFetchResult::OK);
    EXPECT_EQ(result.RowCount, 3);
    EXPECT_EQ(static_cast<const int64_t*>(result.Columns[0].Offsets)[3], 120);
    Release(&result);
    input.Finish(0);
    EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
}

// The first strings of an output need not be like the next ones: nulls and empty
// strings come before long ones, or one very long string before short ones.
TEST(SchedulerRuntimeAdapter, HashShuffleCopiesStringsUnlikeTheFirstOnes) {
    constexpr size_t partitions = 2;
    auto check = [&](int64_t rows, bool longFirst, bool sparse, size_t targetBytes) {
        SCOPED_TRACE(testing::Message() << "rows " << rows << " long first " << longFirst
            << " sparse " << sparse << " target bytes " << targetBytes);
        auto stringOf = [&](int64_t row) -> std::optional<std::string> {
            const char fill = static_cast<char>('a' + row % 26);
            if (longFirst) {
                return std::string(row == 0 ? 3 << 20 : row % 20, fill);
            }
            if (row < rows / 2) {
                return row % 3 == 0 ? std::nullopt : std::optional<std::string>("");
            }
            return std::string(100 + row % 300, fill);
        };
        // The same strings in two columns, with 32- and with 64-bit offsets.
        std::string data;
        std::vector<int32_t> offsets32 = {0};
        std::vector<int64_t> offsets64 = {0};
        std::vector<uint8_t> mask((rows + 7) / 8, 0xff);
        std::vector<uint8_t> selection(rows, sparse ? 0 : 0xff);
        std::vector<std::vector<std::optional<std::string>>> expected(partitions);
        for (int64_t row = 0; row < rows; ++row) {
            const auto value = stringOf(row);
            if (!value) {
                mask[row / 8] &= ~(uint8_t(1) << (row % 8));
            }
            data += value.value_or("null");
            offsets32.push_back(static_cast<int32_t>(data.size()));
            offsets64.push_back(static_cast<int64_t>(data.size()));
            if (row % 50 < 2) {
                selection[row] = 0xff;
            }
            if (selection[row] != 0) {
                expected[row % partitions].push_back(value);
            }
        }
        TColumn columns[] = {
            {.Data = data.data(), .Mask = mask.data(), .Offsets = offsets32.data(), .OffsetWidth = 4},
            {.Data = data.data(), .Mask = mask.data(), .Offsets = offsets64.data(), .OffsetWidth = 8}};
        TOneToOneConnection input(1);
        TShuffleOutputs output(1024, partitions);
        ASSERT_TRUE(input.Push(0, TRowSet{.ColumnCount = 2, .RowCount = rows, .Columns = columns,
            .Selection = sparse ? selection.data() : nullptr, .RefCount = 1}));
        input.Finish(0);
        auto code = std::make_shared<THashShuffleCode>(
            [](TRowSet* batch, uint64_t* hashes) {
                std::iota(hashes, hashes + batch->RowCount, uint64_t{0});
                return true;
            }, std::vector<TValueLayout>(2), 16384, 65536, targetBytes);
        THashShuffleTask task(code, TInputPort{.Connection = &input}, output.Ports());
        EXPECT_EQ(task.Execute(), ETaskResult::OK);
        EXPECT_EQ(task.Execute(), ETaskResult::FINISHED);
        for (size_t dst = 0; dst < partitions; ++dst) {
            std::vector<std::optional<std::string>> strings[2];
            TRowSet result{};
            while (output[dst].Fetch(0, result) == EFetchResult::OK) {
                for (size_t column = 0; column < 2; ++column) {
                    const TColumn& col = result.Columns[column];
                    const auto* offsets = static_cast<const int64_t*>(col.Offsets);
                    for (int64_t i = 0; i < result.RowCount; ++i) {
                        const bool valid = !col.Mask || ((col.Mask[i / 8] >> (i % 8)) & 1) != 0;
                        strings[column].push_back(valid
                            ? std::optional(std::string(col.Data + offsets[i], offsets[i + 1] - offsets[i]))
                            : std::nullopt);
                    }
                }
                Release(&result);
                result = {};
            }
            EXPECT_TRUE(strings[0] == expected[dst]) << "partition " << dst;
            EXPECT_TRUE(strings[1] == expected[dst]) << "partition " << dst;
        }
    };
    for (int64_t rows : {500, 20000}) {
        for (bool longFirst : {false, true}) {
            for (bool sparse : {false, true}) {
                for (size_t targetBytes : {1 << 20, 0}) {
                    check(rows, longFirst, sparse, targetBytes);
                }
            }
        }
    }
}

// The row counts of the batches a state hands out, in claim order.
std::vector<int64_t> ClaimAll(TCteConsumerState& state) {
    std::vector<int64_t> claims;
    while (const auto* batch = state.Claim()) {
        claims.push_back(batch->RowCount);
    }
    return claims;
}

// The row counts of the batches of a sealed segment.
std::vector<int64_t> SegmentRows(const TCteSpool& spool, size_t segment) {
    std::vector<int64_t> rows;
    for (const auto& batch : spool.Batches(segment)) {
        rows.push_back(batch.RowCount);
    }
    return rows;
}

// Lane l reads segment l, so the lanes of one reference split between two
// graphs read each batch once.
TEST(SchedulerRuntimeAdapter, CteReferenceStatesSplitBatchesByLane) {
    auto spool = std::make_shared<TCteSpool>(3);
    for (int64_t i = 0; i < 7; ++i) {
        spool->Append(i % 3, TRowSet{.RowCount = i, .RefCount = 1});
    }
    spool->Seal();

    TCteConsumerState whole(spool);
    for (size_t lane : {1, 0, 2}) {
        whole.AddLane(lane);
    }
    EXPECT_EQ(ClaimAll(whole), (std::vector<int64_t>{0, 3, 6, 1, 4, 2, 5}));

    TCteConsumerState first(spool);
    first.AddLane(2);
    first.AddLane(0);
    TCteConsumerState second(spool);
    second.AddLane(1);
    EXPECT_EQ(ClaimAll(first), (std::vector<int64_t>{0, 3, 6, 2, 5}));
    EXPECT_EQ(ClaimAll(second), (std::vector<int64_t>{1, 4}));
}

// A producer lane deals its batches over the segments in turn, from its own on.
TEST(SchedulerRuntimeAdapter, CteProducerDealsItsBatchesOverTheSegments) {
    auto spool = std::make_shared<TCteSpool>(3);
    TOneToOneConnection input(8);
    TGatherConnection completion;
    completion.Resize(1, 1);
    TCteProducerTask producer(spool, 1, {.Connection = &input}, {.Connection = &completion});
    for (int64_t rows = 1; rows <= 4; ++rows) {
        ASSERT_TRUE(input.Push(0, TRowSet{.RowCount = rows, .RefCount = 1}));
    }
    input.Finish(0);
    EXPECT_EQ(producer.Execute(), ETaskResult::FINISHED);
    TRowSet none{};
    EXPECT_EQ(TInputPort{.Connection = &completion}.Fetch(none), EFetchResult::FINISHED);
    spool->Seal();
    EXPECT_EQ(SegmentRows(*spool, 0), (std::vector<int64_t>{3}));
    EXPECT_EQ(SegmentRows(*spool, 1), (std::vector<int64_t>{1, 4}));
    EXPECT_EQ(SegmentRows(*spool, 2), (std::vector<int64_t>{2}));
}

// The port of `kind` on {from, lane} moves away once and then moves back.
void ExpectRebinds(ITask& task, EPortKind kind, IConnection& from, size_t lane) {
    TOneToOneConnection other;
    const TPortRebind away{.Kind = kind, .From = &from, .FromLane = lane, .To = &other};
    EXPECT_TRUE(task.RebindPort(away));
    EXPECT_FALSE(task.RebindPort(away));
    EXPECT_TRUE(task.RebindPort({.Kind = kind, .From = &other, .To = &from, .ToLane = lane}));
}

TEST(SchedulerRuntimeAdapter, TasksRebindOnlyTheMatchingPort) {
    TOneToOneConnection in;
    in.Resize(2, 2);
    TOneToOneConnection out;
    out.Resize(2, 2);
    const TInputPort in0{.Connection = &in, .Lane = 0};
    const TInputPort in1{.Connection = &in, .Lane = 1};
    const TOutputPort out0{.Connection = &out, .Lane = 0};
    const TOutputPort out1{.Connection = &out, .Lane = 1};

    TSourceTask source(nullptr, nullptr, out0);
    ExpectRebinds(source, EPortKind::Output, out, 0);
    EXPECT_FALSE(source.RebindPort({.Kind = EPortKind::Input, .From = &out, .To = &in}));
    TSinkTask sink(nullptr, nullptr, in0);
    ExpectRebinds(sink, EPortKind::Input, in, 0);
    EXPECT_FALSE(sink.RebindPort({.Kind = EPortKind::Input, .From = &in, .FromLane = 1, .To = &out}));

    TRuntimeFilterTask filter(in0, out0);
    TCteProducerTask producer(nullptr, 0, in0, out0);
    TCtePublishTask publish(nullptr, in0, out0);
    TCteConsumerTask consumer(nullptr, in0, out0);
    const std::vector<ITask*> singlePortTasks = {&filter, &producer, &publish, &consumer};
    for (auto* task : singlePortTasks) {
        ExpectRebinds(*task, EPortKind::Input, in, 0);
        ExpectRebinds(*task, EPortKind::Output, out, 0);
    }

    TProcessorTask processor(nullptr, nullptr, {in0, in1}, {out0, out1});
    ExpectRebinds(processor, EPortKind::Input, in, 1);
    ExpectRebinds(processor, EPortKind::Output, out, 1);
    THashShuffleTask shuffle(nullptr, in0, {out0, out1});
    ExpectRebinds(shuffle, EPortKind::Input, in, 0);
    ExpectRebinds(shuffle, EPortKind::Output, out, 1);
}

// One runtime filter task between two connections. The filter holds 0, the
// hash an unselected row is left with, so a probe that read it would keep the
// row.
class RuntimeFilterTask : public NTest::TRuntimeFilterTest {
protected:
    void SetUp() override {
        NTest::TRuntimeFilterTest::SetUp();
        Filter_ = std::make_shared<TRuntimeFilter>(Context_, UnknownL2CacheBytes);
        const std::vector<uint64_t> keys = {0, 11, 22};
        auto builder = Filter_->MakeBuilder();
        builder.Add(keys);
        Filter_->FinishProducer(std::move(builder).TakePartial());

        Task_ = std::make_unique<TRuntimeFilterTask>(
            TInputPort{.Connection = &Input_},
            TOutputPort{.Connection = &Output_});
        Task_->Filter().Bind(0, {.Hash = HashSelectedValues, .Probe = Filter_, .KeepHash = true}, Node_);
    }

    // An empty selection vector means the rowset has no selection.
    void Push(std::vector<int64_t> values, std::vector<uint8_t> selection) {
        Selection_ = std::move(selection);
        auto rowSet = MakeInt64RowSet(std::move(values), &DestroyCount_);
        rowSet.Selection = Selection_.empty() ? nullptr : Selection_.data();
        ASSERT_TRUE(Input_.Push(0, std::move(rowSet)));
    }

    std::atomic<int> DestroyCount_ = 0;
    std::vector<uint8_t> Selection_;
    TOneToOneConnection Input_{1};
    TOneToOneConnection Output_{1};
    std::shared_ptr<TRuntimeFilter> Filter_;
    TTaskNode Node_;
    std::unique_ptr<TRuntimeFilterTask> Task_;
};

// A build lane that publishes `filter` once `input` has finished, or after 100 runs if it does not.
class TLateFilterBuild final : public ITask {
public:
    TLateFilterBuild(std::shared_ptr<TRuntimeFilter> filter, const TTaskNode& input)
        : Filter_(std::move(filter))
        , Input_(input)
    {}

    ETaskResult Execute() override {
        InputFinished = Input_.State.load() == ETaskState::Finished;
        if (!InputFinished && ++Runs_ < 100) {
            return ETaskResult::OK;
        }
        auto builder = Filter_->MakeBuilder();
        builder.Add(std::vector<uint64_t>{11, 22});
        Filter_->FinishProducer(std::move(builder).TakePartial());
        return ETaskResult::FINISHED;
    }

    bool InputFinished = false;

private:
    std::shared_ptr<TRuntimeFilter> Filter_;
    const TTaskNode& Input_;
    size_t Runs_ = 0;
};

struct TFilteredRun {
    // The input ended before the filter was published.
    bool InputFinished = false;
    size_t ReadBeforeFilter = 0;
    std::vector<int64_t> Values;
    uint64_t NeedData = 0;
};

// Runs `batches` batches of {11, 33} through a filter task that waits for a TLateFilterBuild.
TFilteredRun RunWhileFilterIsBuilt(const std::shared_ptr<TRuntimeContext>& context, size_t batches) {
    std::atomic<int> destroyCount = 0;
    size_t read = 0;
    TFilteredRun run;
    auto filter = std::make_shared<TRuntimeFilter>(context, UnknownL2CacheBytes);
    TTaskGraph graph;
    auto& input = graph.AddConnection(std::make_unique<TOneToOneConnection>(2));
    auto& output = graph.AddConnection(std::make_unique<TOneToOneConnection>(2));
    auto& source = graph.AddOwnedNode(std::make_unique<TSourceTask>(
        std::make_shared<const TSourceCode>([&](void*, TRowSet& rowSet) {
            if (read == batches) {
                return ETaskResult::FINISHED;
            }
            ++read;
            run.ReadBeforeFilter += !filter->Ready();
            rowSet = MakeInt64RowSet({11, 33}, &destroyCount);
            return ETaskResult::OK;
        }), nullptr, TOutputPort{.Connection = &input}));
    auto task = std::make_unique<TRuntimeFilterTask>(TInputPort{.Connection = &input}, TOutputPort{.Connection = &output});
    auto& filterTask = *task;
    auto& probe = graph.AddOwnedNode(std::move(task));
    auto buildTask = std::make_unique<TLateFilterBuild>(filter, source);
    const auto& late = *buildTask;
    auto& build = graph.AddOwnedNode(std::move(buildTask));
    auto& sink = graph.AddOwnedNode(std::make_unique<TSinkTask>(
        std::make_shared<const TSinkCode>([&](void*, const TRowSet& rowSet) {
            for (int64_t row = 0; row < rowSet.RowCount; ++row) {
                if (!rowSet.Selection || rowSet.Selection[row]) {
                    run.Values.push_back(reinterpret_cast<const int64_t*>(rowSet.Columns[0].Data)[row]);
                }
            }
            return ETaskResult::OK;
        }), nullptr, TInputPort{.Connection = &output}));
    graph.AddEdge(source, probe, input, 0, 0);
    graph.AddEdge(probe, sink, output, 0, 0);
    graph.AddDependencyEdge(build, probe);
    filterTask.Filter().Bind(0, {.Hash = HashSelectedValues, .Probe = filter}, probe);
    const auto sealed = Unwrap(graph.Seal());
    TSingleThreadedScheduler scheduler(sealed);
    EXPECT_TRUE(Succeeded(scheduler.Run()));
    run.InputFinished = late.InputFinished;
    run.NeedData = scheduler.Stats().NeedData;
    return run;
}

// The input of a filter task runs while the filter is built: what an operator below collects
// does not wait. Its rows do, in the lane, which bounds them and the wakes they cause (#328).
TEST_F(SchedulerRuntimeFilter, InputRunsWhileTheFilterIsBuilt) {
    const auto collected = RunWhileFilterIsBuilt(Context_, 1);
    EXPECT_TRUE(collected.InputFinished);
    EXPECT_EQ(collected.Values, (std::vector<int64_t>{11}));

    const auto streamed = RunWhileFilterIsBuilt(Context_, 8);
    EXPECT_FALSE(streamed.InputFinished);
    EXPECT_EQ(streamed.ReadBeforeFilter, 2u);
    EXPECT_EQ(streamed.Values, std::vector<int64_t>(8, 11));
    EXPECT_LT(streamed.NeedData, 20u);
}

// What a CTE sink's code got: each batch's segment and rows, then the finish.
struct TCteSent {
    std::vector<std::pair<uint32_t, int64_t>> Batches;
    // The number of batches after which one Write waits, as for a full outbox.
    std::optional<size_t> RefuseAt;
    bool Finished = false;
};

std::shared_ptr<const TCteSinkCode> CteSentCode() {
    return std::make_shared<const TCteSinkCode>(TCteSinkCode{
        .Write = [](void* state, const TRowSet& rows, uint32_t segment) {
            auto& sent = *static_cast<TCteSent*>(state);
            if (sent.RefuseAt == sent.Batches.size()) {
                sent.RefuseAt.reset();
                return ETaskResult::WAITING;
            }
            sent.Batches.emplace_back(segment, rows.RowCount);
            return ETaskResult::OK;
        },
        .Finish = [](void* state) {
            static_cast<TCteSent*>(state)->Finished = true;
            return ETaskResult::OK;
        },
    });
}

// The sink sends each batch of its segments as it is appended, before its
// input lanes finish; an append wakes it once it has found nothing new. Its
// first wait pulls the inputs, later ones wait for the wake.
TEST(SchedulerRuntimeAdapter, CteSinkStreamsBatchesAsTheyAreAppended) {
    auto spool = std::make_shared<TCteSpool>(3);
    TBroadcastConnection completion;
    completion.Resize(1, 2);
    TCteSinkTask sink(spool, {2, 0}, {{.Connection = &completion, .Lane = 0}, {.Connection = &completion, .Lane = 1}});
    auto sent = std::make_shared<TCteSent>();
    int wakes = 0;
    sink.BindCode(CteSentCode(), sent, [&] {
        ++wakes;
    });
    using TBatches = std::vector<std::pair<uint32_t, int64_t>>;

    EXPECT_EQ(sink.Execute(), ETaskResult::NEED_DATA);
    spool->Append(2, TRowSet{.RowCount = 4, .RefCount = 1});
    EXPECT_EQ(wakes, 1);
    spool->Append(2, TRowSet{.RowCount = 5, .RefCount = 1});
    EXPECT_EQ(wakes, 1);
    sent->RefuseAt = 1;
    EXPECT_EQ(sink.Execute(), ETaskResult::WAITING);
    EXPECT_EQ(sent->Batches, (TBatches{{2, 4}}));
    EXPECT_EQ(sink.Execute(), ETaskResult::WAITING);
    EXPECT_EQ(sent->Batches, (TBatches{{2, 4}, {2, 5}}));

    // Segment 1 is another sink's; the wake it causes finds nothing to send.
    spool->Append(1, TRowSet{.RowCount = 3, .RefCount = 1});
    EXPECT_EQ(wakes, 2);
    EXPECT_EQ(sink.Execute(), ETaskResult::WAITING);
    for (const int64_t rows : {1, 2}) {
        spool->Append(0, TRowSet{.RowCount = rows, .RefCount = 1});
    }
    EXPECT_EQ(wakes, 3);
    TOutputPort{.Connection = &completion}.Finish();
    EXPECT_EQ(sink.Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(sent->Batches, (TBatches{{2, 4}, {2, 5}, {0, 1}, {0, 2}}));
    EXPECT_TRUE(sent->Finished);
}

// Without a wake the sink sends once its inputs finish.
TEST(SchedulerRuntimeAdapter, CteSinkWithoutAWakeSendsAtItsInputsEnd) {
    auto spool = std::make_shared<TCteSpool>(2);
    TGatherConnection completion;
    completion.Resize(1, 1);
    TCteSinkTask sink(spool, {1}, {{.Connection = &completion}});
    auto sent = std::make_shared<TCteSent>();
    sink.BindCode(CteSentCode(), sent);
    spool->Append(1, TRowSet{.RowCount = 6, .RefCount = 1});
    EXPECT_EQ(sink.Execute(), ETaskResult::NEED_DATA);
    EXPECT_EQ(sent->Batches.size(), 1u);
    spool->Append(1, TRowSet{.RowCount = 7, .RefCount = 1});
    TOutputPort{.Connection = &completion}.Finish();
    EXPECT_EQ(sink.Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(sent->Batches, (std::vector<std::pair<uint32_t, int64_t>>{{1, 6}, {1, 7}}));
}

// Batches as a CTE source's code hands them out, each with its segment.
struct TCteReceived {
    std::deque<std::pair<uint32_t, TRowSet>> Batches;
    bool Finished = false;
};

std::shared_ptr<const TCteSourceCode> CteReceivedCode() {
    return std::make_shared<const TCteSourceCode>(TCteSourceCode{
        .Next = [](void* state, TRowSet& rows, uint32_t& segment) {
            auto& received = *static_cast<TCteReceived*>(state);
            if (received.Batches.empty()) {
                return received.Finished ? ETaskResult::FINISHED : ETaskResult::WAITING;
            }
            std::tie(segment, rows) = received.Batches.front();
            received.Batches.pop_front();
            return ETaskResult::OK;
        },
    });
}

TEST(SchedulerRuntimeAdapter, CteSourceAppendsEachBatchToItsSegment) {
    for (const bool seal : {false, true}) {
        SCOPED_TRACE(seal);
        auto spool = std::make_shared<TCteSpool>(2);
        TGatherConnection lanes;
        lanes.Resize(2, 1);
        TCteSourceTask source(spool, seal, {{.Connection = &lanes, .Lane = 0}, {.Connection = &lanes, .Lane = 1}});
        auto received = std::make_shared<TCteReceived>();
        source.BindCode(CteReceivedCode(), received);

        for (const auto [segment, rows] : {std::pair{1u, 7}, {0u, 8}, {1u, 9}}) {
            received->Batches.emplace_back(segment, TRowSet{.RowCount = rows, .RefCount = 1});
        }
        EXPECT_EQ(source.Execute(), ETaskResult::WAITING);
        const TInputPort publish{.Connection = &lanes};
        TRowSet none{};
        EXPECT_EQ(publish.Fetch(none), EFetchResult::NO_DATA);
        received->Finished = true;
        EXPECT_EQ(source.Execute(), ETaskResult::FINISHED);
        EXPECT_EQ(publish.Fetch(none), EFetchResult::FINISHED);
        EXPECT_EQ(spool->TryBatch(0, 0)->RowCount, 8);
        EXPECT_FALSE(spool->TryBatch(0, 1));
        EXPECT_EQ(spool->TryBatch(1, 0)->RowCount, 7);
        EXPECT_EQ(spool->TryBatch(1, 1)->RowCount, 9);
        if (seal) {
            EXPECT_EQ(SegmentRows(*spool, 0), (std::vector<int64_t>{8}));
            EXPECT_EQ(SegmentRows(*spool, 1), (std::vector<int64_t>{7, 9}));
        }
    }

    auto spool = std::make_shared<TCteSpool>(2);
    TCteSourceTask source(spool, true, {});
    auto received = std::make_shared<TCteReceived>();
    source.BindCode(CteReceivedCode(), received);
    received->Batches.emplace_back(2, TRowSet{.RowCount = 1});
    EXPECT_THROW(source.Execute(), std::logic_error);
}

// Three writers deal their batches over three segments, as producer lanes do,
// while a sink streams them to a source that fills a copy: every batch is sent
// once, many before the writers finish, and each segment of the sealed copy is
// that of the spool.
TEST(SchedulerRuntimeAdapter, CteSinkStreamsAGrowingSpoolIntoAnEqualCopy) {
    constexpr uint32_t segments = 3;
    constexpr int64_t batches = 200;
    auto spool = std::make_shared<TCteSpool>(segments);
    TGatherConnection completion;
    completion.Resize(segments, 1);
    TCteSinkTask sink(spool, {0, 1, 2}, {{.Connection = &completion}});
    struct TLink {
        std::mutex Lock;
        std::deque<std::pair<uint32_t, TRowSet>> Batches;
        size_t Sent = 0;
        size_t SentEarly = 0;
        std::atomic<int> WritersLeft = segments;
        std::atomic<bool> Woken = false;
        bool Finished = false;
    };
    auto link = std::make_shared<TLink>();
    sink.BindCode(std::make_shared<const TCteSinkCode>(TCteSinkCode{
        .Write = [](void* state, const TRowSet& rows, uint32_t segment) {
            auto& link = *static_cast<TLink*>(state);
            // The sink releases its view after Write; the copy owns the reference taken here.
            auto& view = const_cast<TRowSet&>(rows);
            Retain(&view);
            TRowSet copy = view;
            copy.RefCount = 1;
            std::lock_guard lock(link.Lock);
            link.Batches.emplace_back(segment, copy);
            ++link.Sent;
            link.SentEarly += link.WritersLeft.load() > 0;
            return ETaskResult::OK;
        },
        .Finish = [](void* state) {
            auto& link = *static_cast<TLink*>(state);
            std::lock_guard lock(link.Lock);
            link.Finished = true;
            return ETaskResult::OK;
        },
    }), link, [&] {
        link->Woken.store(true);
    });
    auto copy = std::make_shared<TCteSpool>(segments);
    TCteSourceTask source(copy, true, {});
    source.BindCode(std::make_shared<const TCteSourceCode>(TCteSourceCode{
        .Next = [](void* state, TRowSet& rows, uint32_t& segment) {
            auto& link = *static_cast<TLink*>(state);
            std::lock_guard lock(link.Lock);
            if (link.Batches.empty()) {
                return link.Finished ? ETaskResult::FINISHED : ETaskResult::WAITING;
            }
            std::tie(segment, rows) = link.Batches.front();
            link.Batches.pop_front();
            return ETaskResult::OK;
        },
    }), link);

    std::vector<std::thread> writers;
    for (uint32_t writer = 0; writer < segments; ++writer) {
        writers.emplace_back([&, writer] {
            for (int64_t i = 0; i < batches; ++i) {
                // Distinct row counts tell the batches apart.
                spool->Append(static_cast<size_t>(writer + i) % segments,
                    TRowSet{.RowCount = writer * batches + i + 1, .RefCount = 1});
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
            TOutputPort{.Connection = &completion, .Lane = writer}.Finish();
            link->WritersLeft.fetch_sub(1);
        });
    }
    // Runs the sink as the scheduler would: again after a wake or an input lane's finish.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    bool stuck = false;
    while (!stuck) {
        const auto left = link->WritersLeft.load();
        const auto result = sink.Execute();
        if (result == ETaskResult::FINISHED) {
            break;
        }
        EXPECT_TRUE(result == ETaskResult::NEED_DATA || result == ETaskResult::WAITING);
        while (!link->Woken.exchange(false) && link->WritersLeft.load() == left && !stuck) {
            stuck = std::chrono::steady_clock::now() > deadline;
            std::this_thread::yield();
        }
        EXPECT_EQ(source.Execute(), ETaskResult::WAITING);
    }
    for (auto& writer : writers) {
        writer.join();
    }
    ASSERT_FALSE(stuck) << "the sink waits with batches or a finish unseen";
    EXPECT_EQ(source.Execute(), ETaskResult::FINISHED);
    EXPECT_EQ(link->Sent, segments * batches);
    EXPECT_GT(link->SentEarly, 0u);
    spool->Seal();
    for (uint32_t segment = 0; segment < segments; ++segment) {
        EXPECT_EQ(SegmentRows(*copy, segment), SegmentRows(*spool, segment)) << segment;
    }
}

// A CTE stream between two fragments in one process: the sink's batches go to
// the source in order, each with its segment.
struct TCteLink {
    std::deque<std::pair<uint32_t, TRowSet>> Batches;
    size_t Sent = 0;
    bool Finished = false;
};

std::shared_ptr<const TCteSinkCode> CteLinkSinkCode() {
    return std::make_shared<const TCteSinkCode>(TCteSinkCode{
        .Write = [](void* state, const TRowSet& rows, uint32_t segment) {
            auto& link = *static_cast<TCteLink*>(state);
            // The sink releases its view after Write; the copy owns the reference taken here.
            auto& view = const_cast<TRowSet&>(rows);
            Retain(&view);
            TRowSet copy = view;
            copy.RefCount = 1;
            link.Batches.emplace_back(segment, copy);
            ++link.Sent;
            return ETaskResult::OK;
        },
        .Finish = [](void* state) {
            static_cast<TCteLink*>(state)->Finished = true;
            return ETaskResult::OK;
        },
    });
}

std::shared_ptr<const TCteSourceCode> CteLinkSourceCode() {
    return std::make_shared<const TCteSourceCode>(TCteSourceCode{
        .Next = [](void* state, TRowSet& rows, uint32_t& segment) {
            auto& link = *static_cast<TCteLink*>(state);
            if (link.Batches.empty()) {
                return link.Finished ? ETaskResult::FINISHED : ETaskResult::WAITING;
            }
            std::tie(segment, rows) = link.Batches.front();
            link.Batches.pop_front();
            return ETaskResult::OK;
        },
    });
}

// A spool of 3 lanes read by two references, split as a cut would split it:
// fragment A writes segments for the publish fragment B and reads a copy
// (A == C), and D reads a copy for lane 2 of both references. Each reference
// reads every batch once, and each copy gets only the segments of its lanes,
// also when they are empty.
TEST(SchedulerRuntimeAdapter, CteFragmentsReadEachBatchOnceFromCopiesOfTheirLanes) {
    constexpr size_t lanes = 3;
    constexpr size_t refs = 2;
    // Batches of producer lanes 0 and 1 (in A) and 2 (in B): first two or more
    // in every segment, then none in segment 2.
    for (const auto& produced : {std::vector<int64_t>{5, 4, 3}, std::vector<int64_t>{2, 1, 0}}) {
        SCOPED_TRACE(produced[0]);
        std::vector<std::unique_ptr<ITask>> tasks;
        auto stateOf = [](const std::shared_ptr<TCteSpool>& spool, size_t lane) {
            auto state = std::make_shared<TCteConsumerState>(spool);
            state->AddLane(lane);
            return state;
        };
        TOneToOneConnection outputs[refs] = {TOneToOneConnection(64), TOneToOneConnection(64)};
        for (auto& output : outputs) {
            output.Resize(lanes, lanes);
        }
        auto consumer = [&](std::shared_ptr<TCteConsumerState> state, TInputPort completion, size_t ref, size_t lane) {
            tasks.push_back(std::make_unique<TCteConsumerTask>(
                std::move(state), completion, TOutputPort{.Connection = &outputs[ref], .Lane = lane}));
        };

        TOneToOneConnection input(16);
        input.Resize(lanes, lanes);
        std::vector<int64_t> all;
        for (size_t lane = 0; lane < lanes; ++lane) {
            for (int64_t i = 0; i < produced[lane]; ++i) {
                // Distinct row counts tell the batches apart.
                all.push_back(static_cast<int64_t>(lane) * 100 + i + 1);
                ASSERT_TRUE(input.Push(lane, TRowSet{.RowCount = all.back(), .RefCount = 1}));
            }
            input.Finish(lane);
        }

        auto a = std::make_shared<TCteSpool>(lanes);
        auto b = std::make_shared<TCteSpool>(lanes);
        auto copyA = std::make_shared<TCteSpool>(lanes);
        auto copyD = std::make_shared<TCteSpool>(lanes);
        TGatherConnection writtenA;
        writtenA.Resize(2, 1);
        TGatherConnection writtenB;
        writtenB.Resize(lanes, 1);
        TBroadcastConnection completionB;
        completionB.Resize(1, refs * lanes);
        TBroadcastConnection completionA;
        completionA.Resize(1, 2);
        TBroadcastConnection completionD;
        completionD.Resize(1, 2);
        auto toB = std::make_shared<TCteLink>();
        auto toA = std::make_shared<TCteLink>();
        auto toD = std::make_shared<TCteLink>();
        auto completion = [&](size_t ref, size_t lane) {
            return TInputPort{.Connection = &completionB, .Lane = ref * lanes + lane};
        };

        // A: producer lanes 0 and 1, every segment they write to B.
        for (size_t lane : {0, 1}) {
            tasks.push_back(std::make_unique<TCteProducerTask>(a, lane,
                TInputPort{.Connection = &input, .Lane = lane}, TOutputPort{.Connection = &writtenA, .Lane = lane}));
        }
        auto sinkA = std::make_unique<TCteSinkTask>(a, std::vector<uint32_t>{0, 1, 2},
            std::vector<TInputPort>{{.Connection = &writtenA}});
        sinkA->BindCode(CteLinkSinkCode(), toB);
        tasks.push_back(std::move(sinkA));

        // B: producer lane 2, A's segments into lanes 0 and 1 of the publish input.
        tasks.push_back(std::make_unique<TCteProducerTask>(b, 2,
            TInputPort{.Connection = &input, .Lane = 2}, TOutputPort{.Connection = &writtenB, .Lane = 2}));
        auto sourceB = std::make_unique<TCteSourceTask>(b, false, std::vector<TOutputPort>{
            {.Connection = &writtenB, .Lane = 0}, {.Connection = &writtenB, .Lane = 1}});
        sourceB->BindCode(CteLinkSourceCode(), toB);
        tasks.push_back(std::move(sourceB));
        tasks.push_back(std::make_unique<TCtePublishTask>(
            b, TInputPort{.Connection = &writtenB}, TOutputPort{.Connection = &completionB}));
        consumer(stateOf(b, 1), completion(0, 1), 0, 1);
        consumer(stateOf(b, 0), completion(1, 0), 1, 0);
        // To A: lane 0 of ref 0 and lane 1 of ref 1; to D: lane 2 of both.
        auto sinkToA = std::make_unique<TCteSinkTask>(b, std::vector<uint32_t>{0, 1},
            std::vector<TInputPort>{completion(0, 0), completion(1, 1)});
        sinkToA->BindCode(CteLinkSinkCode(), toA);
        tasks.push_back(std::move(sinkToA));
        auto sinkToD = std::make_unique<TCteSinkTask>(b, std::vector<uint32_t>{2},
            std::vector<TInputPort>{completion(0, 2), completion(1, 2)});
        sinkToD->BindCode(CteLinkSinkCode(), toD);
        tasks.push_back(std::move(sinkToD));

        // The copies in A and D.
        for (auto [copy, link, copyCompletion] :
            {std::tuple{copyA, toA, &completionA}, std::tuple{copyD, toD, &completionD}})
        {
            auto source = std::make_unique<TCteSourceTask>(
                copy, true, std::vector<TOutputPort>{{.Connection = copyCompletion}});
            source->BindCode(CteLinkSourceCode(), link);
            tasks.push_back(std::move(source));
        }
        consumer(stateOf(copyA, 0), {.Connection = &completionA, .Lane = 0}, 0, 0);
        consumer(stateOf(copyA, 1), {.Connection = &completionA, .Lane = 1}, 1, 1);
        consumer(stateOf(copyD, 2), {.Connection = &completionD, .Lane = 0}, 0, 2);
        consumer(stateOf(copyD, 2), {.Connection = &completionD, .Lane = 1}, 1, 2);

        // Runs every task in turn, as a scheduler might, until all have finished.
        std::vector<bool> finished(tasks.size());
        auto done = [&] {
            return std::ranges::find(finished, false) == finished.end();
        };
        for (size_t round = 0; round < 100 && !done(); ++round) {
            for (size_t i = 0; i < tasks.size(); ++i) {
                if (!finished[i]) {
                    finished[i] = tasks[i]->Execute() == ETaskResult::FINISHED;
                }
            }
        }
        ASSERT_TRUE(done());

        std::ranges::sort(all);
        for (auto& output : outputs) {
            std::vector<int64_t> read;
            for (size_t lane = 0; lane < lanes; ++lane) {
                TRowSet rows{};
                while (TInputPort{.Connection = &output, .Lane = lane}.Fetch(rows) == EFetchResult::OK) {
                    read.push_back(rows.RowCount);
                    Release(&rows);
                }
            }
            std::ranges::sort(read);
            EXPECT_EQ(read, all);
        }
        EXPECT_EQ(toB->Sent, static_cast<size_t>(produced[0] + produced[1]));
        EXPECT_EQ(toA->Sent, b->Batches(0).size() + b->Batches(1).size());
        EXPECT_EQ(toD->Sent, b->Batches(2).size());
        for (size_t segment = 0; segment < lanes; ++segment) {
            const auto rows = SegmentRows(*b, segment);
            EXPECT_EQ(SegmentRows(*copyA, segment), segment < 2 ? rows : std::vector<int64_t>{}) << segment;
            EXPECT_EQ(SegmentRows(*copyD, segment), segment == 2 ? rows : std::vector<int64_t>{}) << segment;
        }
    }
}

// A placeholder gets one port per lane; Apply binds them in turn.
TEST(SchedulerRuntimeAdapter, CtePlaceholdersBindTheirPortsInTurn) {
    TGatherConnection lanes;
    lanes.Resize(2, 1);
    TCteSinkTask sink(nullptr, {}, std::vector<TInputPort>(2));
    TCteSourceTask source(nullptr, false, std::vector<TOutputPort>(2));
    for (const size_t lane : {0, 1}) {
        EXPECT_TRUE(sink.RebindPort({.Kind = EPortKind::Input, .To = &lanes, .ToLane = lane}));
        EXPECT_TRUE(source.RebindPort({.Kind = EPortKind::Output, .To = &lanes, .ToLane = lane}));
    }
    EXPECT_FALSE(sink.RebindPort({.Kind = EPortKind::Input, .To = &lanes}));
    EXPECT_FALSE(source.RebindPort({.Kind = EPortKind::Output, .To = &lanes}));
    ExpectRebinds(sink, EPortKind::Input, lanes, 1);
    ExpectRebinds(source, EPortKind::Output, lanes, 1);
}

// A watermark follows the batch before it, also when the output first refuses it.
TEST_F(RuntimeFilterTask, PassesAWatermarkInOrder) {
    Push({11, 22}, {});
    EXPECT_EQ(Task_->Execute(), ETaskResult::OK);
    ASSERT_TRUE(Input_.PushWatermark(0, {.Time = 7}));
    EXPECT_EQ(Task_->Execute(), ETaskResult::BLOCKED_OUTPUT);
    EXPECT_EQ(LaneItems(Output_), (std::vector<std::string>{"r2"}));
    EXPECT_EQ(Task_->Execute(), ETaskResult::OK);
    EXPECT_EQ(LaneItems(Output_), (std::vector<std::string>{"w7"}));
    EXPECT_EQ(Task_->Execute(), ETaskResult::NEED_DATA);
}

TEST_F(RuntimeFilterTask, SparseSelectionProbesOnlySelectedRows) {
    Push({11, 33, 0, 22, 11, 44}, {1, 1, 0, 0xff, 0, 2});
    EXPECT_EQ(Task_->Execute(), ETaskResult::OK);

    const auto kept = FetchSelectedRows(Output_, 0);
    EXPECT_EQ(kept.Values, (std::vector<int64_t>{11, 22}));
    EXPECT_EQ(kept.Hashes, (std::vector<uint64_t>{11, 22}));
    const auto stats = Filter_->StatsSnapshot();
    EXPECT_EQ(stats.ProbeRows, 4u);
    EXPECT_EQ(stats.RejectedRows, 2u);
}

TEST_F(RuntimeFilterTask, EmptySelectionKeepsNothing) {
    Push({11, 0, 22}, {0, 0, 0});
    EXPECT_EQ(Task_->Execute(), ETaskResult::OK);

    EXPECT_TRUE(FetchSelectedRows(Output_, 0).Values.empty());
    const auto stats = Filter_->StatsSnapshot();
    EXPECT_EQ(stats.ProbeRows, 0u);
    EXPECT_EQ(stats.RejectedRows, 0u);
}

TEST_F(RuntimeFilterTask, FullSelectionMatchesNoSelection) {
    for (const auto& selection :
        {std::vector<uint8_t>{}, std::vector<uint8_t>{1, 0xff, 2, 1}}) {
        Push({11, 33, 0, 22}, selection);
        EXPECT_EQ(Task_->Execute(), ETaskResult::OK);
        const auto kept = FetchSelectedRows(Output_, 0);
        EXPECT_EQ(kept.Values, (std::vector<int64_t>{11, 0, 22}));
        EXPECT_EQ(kept.Hashes, (std::vector<uint64_t>{11, 0, 22}));
    }
    const auto stats = Filter_->StatsSnapshot();
    EXPECT_EQ(stats.ProbeRows, 8u);
    EXPECT_EQ(stats.RejectedRows, 2u);
}

// FilterBatch drops a batch the filter keeps no row of: the run releases it and pushes nothing.
TEST_F(RuntimeFilterTask, BatchWithNoKeptRowIsDropped) {
    Push({33, 44}, {});
    EXPECT_EQ(Task_->Execute(), ETaskResult::OK);

    TRowSet rowSet{};
    EXPECT_EQ(Output_.Fetch(0, rowSet), EFetchResult::NO_DATA);
    EXPECT_EQ(DestroyCount_, 1);
    EXPECT_EQ(Filter_->StatsSnapshot().RejectedRows, 2u);
}

TEST_F(RuntimeFilterTask, BlockedOutputProbesTheBatchOnce) {
    ASSERT_TRUE(Output_.Push(0, MakeInt64RowSet({7}, &DestroyCount_)));
    Push({11, 33, 0, 22}, {1, 1, 0, 1});
    EXPECT_EQ(Task_->Execute(), ETaskResult::BLOCKED_OUTPUT);
    EXPECT_EQ(Task_->Execute(), ETaskResult::BLOCKED_OUTPUT);

    TRowSet blocker{};
    ASSERT_EQ(Output_.Fetch(0, blocker), EFetchResult::OK);
    Release(&blocker);
    EXPECT_EQ(Task_->Execute(), ETaskResult::OK);

    const auto kept = FetchSelectedRows(Output_, 0);
    EXPECT_EQ(kept.Values, (std::vector<int64_t>{11, 22}));
    const auto stats = Filter_->StatsSnapshot();
    EXPECT_EQ(stats.ProbeRows, 3u);
    EXPECT_EQ(stats.RejectedRows, 1u);
}

} // namespace

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    NQumir::NCodeGen::TLLVMInitializer initializer;
    return RUN_ALL_TESTS();
}
