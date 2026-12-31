#include <gtest/gtest.h>

#include <qdb/io/rowset.h>
#include <qdb/scheduler/connection.h>
#include <qdb/scheduler/connections/local.h>
#include <qdb/scheduler/slot.h>

#include "test_util.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace NQdb;
using namespace NQdb::NScheduler;

namespace {

TEST(SchedulerConnection, OneToOneTransfersRowSets) {
    TOneToOneConnection conn(1);
    conn.Resize(2, 2);

    auto input = MakeRowSet(11);
    ASSERT_TRUE(conn.CanPush(0));
    ASSERT_TRUE(conn.Push(0, std::move(input)));
    EXPECT_EQ(input.RowCount, 0);
    EXPECT_FALSE(conn.CanPush(0));

    TRowSet out{};
    EXPECT_EQ(conn.Fetch(1, out), EFetchResult::NO_DATA);
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::OK);
    EXPECT_EQ(out.RowCount, 11);
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::NO_DATA);
}

TEST(SchedulerConnection, OneToOneReportsFinishAfterQueueIsDrained) {
    TOneToOneConnection conn(1);
    auto input = MakeRowSet(7);
    ASSERT_TRUE(conn.Push(0, std::move(input)));
    conn.Finish(0);

    TRowSet out{};
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::OK);
    EXPECT_EQ(out.RowCount, 7);
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::FINISHED);
}

TEST(SchedulerConnection, TracksDebugNameAndCounters) {
    TOneToOneConnection conn(1);
    conn.SetDebugName("test-edge");
    conn.SetStatsEnabled(true);

    auto input = MakeRowSet(7);
    ASSERT_TRUE(conn.Push(0, std::move(input)));
    conn.Finish(0);

    TRowSet out{};
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::OK);
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::FINISHED);

    auto stats = conn.Stats();
    EXPECT_EQ(conn.DebugName(), "test-edge");
    EXPECT_EQ(stats.Pushed, 1u);
    EXPECT_EQ(stats.Popped, 1u);
    EXPECT_EQ(stats.Finished, 1u);
    EXPECT_EQ(stats.FinishedFetch, 1u);
}

TEST(SchedulerConnection, OneToOnePreservesInputWhenPushIsBlocked) {
    TOneToOneConnection conn(1);
    auto first = MakeRowSet(1);
    auto second = MakeRowSet(2);

    ASSERT_TRUE(conn.Push(0, std::move(first)));
    EXPECT_FALSE(conn.Push(0, std::move(second)));
    EXPECT_EQ(second.RowCount, 2);
}

TEST(SchedulerConnection, GatherPollsProducerLanesAndFinishes) {
    TGatherConnection conn(1);
    conn.Resize(3, 1);

    auto first = MakeRowSet(10);
    auto second = MakeRowSet(20);
    ASSERT_TRUE(conn.Push(0, std::move(first)));
    ASSERT_TRUE(conn.Push(2, std::move(second)));

    TRowSet out{};
    std::vector<int64_t> rows;
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::OK);
    rows.push_back(out.RowCount);
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::OK);
    rows.push_back(out.RowCount);
    std::ranges::sort(rows);
    EXPECT_EQ(rows, (std::vector<int64_t>{10, 20}));
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::NO_DATA);

    conn.Finish(0);
    conn.Finish(1);
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::NO_DATA);
    conn.Finish(2);
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::FINISHED);
}

TEST(SchedulerConnection, BroadcastFeedsOpenLanesAndBlocksWhenAllAreClosed) {
    std::atomic<int> destroyCount = 0;
    {
        TBroadcastConnection conn(1);
        conn.Resize(1, 2);
        ASSERT_TRUE(conn.Push(0, MakeRowSet(1, &destroyCount)));
        conn.Close(0);
        TRowSet out{};
        ASSERT_EQ(conn.Fetch(1, out), EFetchResult::OK);
        Release(&out);
        // Lane 0 is still full, but closed.
        ASSERT_TRUE(conn.Push(0, MakeRowSet(2, &destroyCount)));
        ASSERT_EQ(conn.Fetch(1, out), EFetchResult::OK);
        EXPECT_EQ(out.RowCount, 2);
        Release(&out);

        conn.Close(1);
        auto blocked = MakeRowSet(3, &destroyCount);
        EXPECT_FALSE(conn.CanPush(0));
        EXPECT_FALSE(conn.Push(0, std::move(blocked)));
        EXPECT_EQ(blocked.RowCount, 3);
        Release(&blocked);
        EXPECT_EQ(destroyCount.load(), 2);
    }
    // The first rowset's copy in the closed lane goes with the connection.
    EXPECT_EQ(destroyCount.load(), 3);
}

TEST(SchedulerConnection, LaneTellsOnceWhomToWake) {
    TRowSet out{};
    TOneToOneConnection oneToOne(1);
    oneToOne.Resize(2, 2);
    EXPECT_FALSE(oneToOne.TakeNews(0, 0));
    ASSERT_TRUE(oneToOne.Push(0, MakeRowSet(1)));
    EXPECT_TRUE(oneToOne.TakeNews(0, 0));
    EXPECT_FALSE(oneToOne.TakeNews(0, 0));
    EXPECT_FALSE(oneToOne.TakeNews(1, 1));
    // The producer waits for room once it was refused, and gets it when the lane is empty.
    EXPECT_FALSE(oneToOne.CanPush(0));
    EXPECT_FALSE(oneToOne.TakeNews(0, 0));
    EXPECT_FALSE(oneToOne.TakeRoom(0, 0));
    ASSERT_EQ(oneToOne.Fetch(0, out), EFetchResult::OK);
    Release(&out);
    EXPECT_TRUE(oneToOne.TakeRoom(0, 0));
    EXPECT_FALSE(oneToOne.TakeRoom(0, 0));
    EXPECT_FALSE(oneToOne.TakeRoom(1, 1));
    oneToOne.Finish(1);
    EXPECT_TRUE(oneToOne.TakeNews(1, 1));

    // A gather lane belongs to one producer. A watermark is news and takes room like a rowset.
    TGatherConnection gather(1);
    gather.Resize(2, 1);
    ASSERT_TRUE(gather.PushWatermark(1, {.Time = 5}));
    EXPECT_FALSE(gather.PushWatermark(1, {.Time = 6}));
    EXPECT_FALSE(gather.TakeNews(0, 0));
    EXPECT_TRUE(gather.TakeNews(1, 0));
    TWatermark watermark;
    EXPECT_EQ(gather.Fetch(0, out, &watermark), EFetchResult::NO_DATA);
    EXPECT_FALSE(gather.TakeRoom(0, 0));
    EXPECT_TRUE(gather.TakeRoom(1, 0));
    gather.Finish(0);
    EXPECT_TRUE(gather.TakeNews(0, 0));

    // A broadcast lane belongs to one consumer; a push and the finish cover them all.
    TBroadcastConnection broadcast(1);
    broadcast.Resize(1, 2);
    ASSERT_TRUE(broadcast.Push(0, MakeRowSet(1)));
    EXPECT_TRUE(broadcast.TakeNews(0, 0));
    EXPECT_TRUE(broadcast.TakeNews(0, 1));
    ASSERT_EQ(broadcast.Fetch(0, out), EFetchResult::OK);
    Release(&out);
    EXPECT_FALSE(broadcast.CanPush(0));
    EXPECT_FALSE(broadcast.TakeRoom(0, 0));
    // The producer waits at the lane that closes.
    EXPECT_FALSE(broadcast.Close(0));
    EXPECT_TRUE(broadcast.Close(1));
    broadcast.Finish(0);
    EXPECT_TRUE(broadcast.TakeNews(0, 0));
    EXPECT_TRUE(broadcast.TakeNews(0, 1));
}

TEST(SchedulerConnection, QueuedRowSetsAreReleasedOnConnectionDestroy) {
    std::atomic<int> destroyCount = 0;
    {
        TOneToOneConnection conn(2);
        auto first = MakeRowSet(1, &destroyCount);
        auto second = MakeRowSet(2, &destroyCount);
        ASSERT_TRUE(conn.Push(0, std::move(first)));
        ASSERT_TRUE(conn.Push(0, std::move(second)));
    }

    EXPECT_EQ(destroyCount.load(std::memory_order_relaxed), 2);
}

TEST(SchedulerConnection, FetchedRowSetOwnershipMovesToConsumer) {
    std::atomic<int> destroyCount = 0;
    TOneToOneConnection conn(1);
    auto input = MakeRowSet(1, &destroyCount);
    ASSERT_TRUE(conn.Push(0, std::move(input)));

    TRowSet out{};
    ASSERT_EQ(conn.Fetch(0, out), EFetchResult::OK);
    EXPECT_EQ(destroyCount.load(std::memory_order_relaxed), 0);

    Release(&out);
    EXPECT_EQ(destroyCount.load(std::memory_order_relaxed), 1);
}

size_t Position(const std::vector<std::string>& items, const std::string& item) {
    return std::ranges::find(items, item) - items.begin();
}

TEST(SchedulerConnection, RowSetsAreNotWatermarks) {
    EXPECT_FALSE(TSlot{}.IsWatermark());
    EXPECT_FALSE(TSlot{.RowSet = TRowSet{}}.IsWatermark());
    EXPECT_FALSE(TSlot{.RowSet = MakeRowSet(0)}.IsWatermark());
    EXPECT_FALSE(TSlot{.RowSet = MakeRowSet(5)}.IsWatermark());
    EXPECT_TRUE(TSlot{.Watermark = {.Time = 0}}.IsWatermark());
    EXPECT_TRUE(TSlot{.Watermark = {.Time = 7}}.IsWatermark());
}

TEST(SchedulerConnection, OneToOneKeepsWatermarksInOrderWithRowSets) {
    TOneToOneConnection conn(5);
    ASSERT_TRUE(conn.Push(0, MakeRowSet(1)));
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 100}));
    ASSERT_TRUE(conn.Push(0, MakeRowSet(2)));
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 100}));
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 120}));
    conn.Finish(0);

    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"r1", "w100", "r2", "w100", "w120"}));
    TRowSet out{};
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::FINISHED);
}

TEST(SchedulerConnection, FetchWithoutAWatermarkThrowsOnOne) {
    TOneToOneConnection conn(2);
    conn.SetDebugName("stream");
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 10}));
    TRowSet out{};
    try {
        conn.Fetch(0, out);
        FAIL() << "a reader that takes no watermark got one";
    } catch (const std::logic_error& e) {
        EXPECT_NE(std::string(e.what()).find("connection stream"), std::string::npos) << e.what();
    }
}

// Lane 0 brings 180, lane 1 then 150: the gather sends min = 150 once both are known,
// after the row sets before them, and later only a rise, dated when its last lane passed it.
TEST(SchedulerConnection, GatherSendsTheMinimumWatermarkWhenItRises) {
    TGatherConnection conn(4);
    conn.Resize(2, 1);
    ASSERT_TRUE(conn.Push(0, MakeRowSet(1)));
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 180}));
    ASSERT_TRUE(conn.Push(0, MakeRowSet(2)));
    ASSERT_TRUE(conn.Push(1, MakeRowSet(3)));
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 150}));

    auto items = LaneItems(conn);
    ASSERT_EQ(items.size(), 4u);
    EXPECT_EQ(std::ranges::count(items, "w150"), 1);
    EXPECT_GT(Position(items, "w150"), Position(items, "r1"));
    EXPECT_GT(Position(items, "w150"), Position(items, "r3"));
    EXPECT_NE(Position(items, "r2"), items.size());

    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 200}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"w180"}));
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 190}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"w190"}));
    // Neither moves the minimum.
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 190}));
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 210}));
    EXPECT_EQ(LaneItems(conn), std::vector<std::string>{});

    using namespace std::chrono_literals;
    const std::chrono::steady_clock::time_point t;
    TRowSet out{};
    TWatermark watermark;
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 250, .Reached = t + 5s}));
    ASSERT_EQ(conn.Fetch(0, out, &watermark), EFetchResult::WATERMARK);
    EXPECT_EQ(watermark.Time, 210u);
    EXPECT_EQ(watermark.Reached, t + 5s);
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 260, .Reached = t + 10s}));
    ASSERT_EQ(conn.Fetch(0, out, &watermark), EFetchResult::WATERMARK);
    EXPECT_EQ(watermark.Time, 250u);
    EXPECT_EQ(watermark.Reached, t + 10s);

    // Lane 0 passes 120 at t + 8s, though its mark comes before lane 1's of t + 6s.
    conn.Resize(3, 1);
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 50, .Reached = t + 1s}));
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 50, .Reached = t + 1s}));
    ASSERT_TRUE(conn.PushWatermark(2, {.Time = 120, .Reached = t + 2s}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"w50"}));
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 300, .Reached = t + 8s}));
    EXPECT_EQ(LaneItems(conn), std::vector<std::string>{});
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 150, .Reached = t + 6s}));
    ASSERT_EQ(conn.Fetch(0, out, &watermark), EFetchResult::WATERMARK);
    EXPECT_EQ(watermark.Time, 120u);
    EXPECT_EQ(watermark.Reached, t + 8s);
}

// A lane that finished leaves the minimum once its consumer drained it.
TEST(SchedulerConnection, GatherLeavesAFinishedLaneOutOfTheMinimum) {
    TGatherConnection conn(4);
    conn.Resize(3, 1);
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 100}));
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 50}));
    // Lane 2 has sent no watermark: it holds the minimum at 0.
    EXPECT_EQ(LaneItems(conn), std::vector<std::string>{});
    ASSERT_TRUE(conn.Push(2, MakeRowSet(5)));
    conn.Finish(2);
    auto items = LaneItems(conn);
    EXPECT_EQ(items, (std::vector<std::string>{"r5", "w50"}));

    conn.Finish(1);
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"w100"}));
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 120}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"w120"}));
    conn.Finish(0);
    TRowSet out{};
    EXPECT_EQ(conn.Fetch(0, out), EFetchResult::FINISHED);
}

// An idle lane leaves the minimum, so the others close windows; with every lane idle the
// watermark stays, and the consumer's lane is idle too ("i"). A lane back with rows holds the
// minimum at its own watermark again, and the watermark sent never goes down.
TEST(SchedulerConnection, GatherLeavesIdleLanesOutOfTheMinimum) {
    constexpr auto Idle = TWatermark::IdleTag;
    TGatherConnection conn(4);
    conn.Resize(2, 1);
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 100}));
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 50}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"w50"}));
    ASSERT_TRUE(conn.PushWatermark(1, {.Tag = Idle, .Time = 50}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"w100"}));
    ASSERT_TRUE(conn.PushWatermark(0, {.Tag = Idle, .Time = 100}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"i100"}));
    // Back without rows, at the same watermark: so is the consumer's lane.
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 100}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"w100"}));
    ASSERT_TRUE(conn.PushWatermark(0, {.Tag = Idle, .Time = 100}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"i100"}));
    // Back with rows below the watermark sent: they pass, and lane 1's 60 does not lower it.
    ASSERT_TRUE(conn.Push(1, MakeRowSet(3)));
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 60}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"r3"}));
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 120}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"w120"}));
    // Lane 0 back at 100 holds the minimum until both pass 120.
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 100}));
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 130}));
    EXPECT_EQ(LaneItems(conn), std::vector<std::string>{});
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 140}));
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"w130"}));
    // Lane 0 alone holds the minimum at 130; once it ends, every lane left is idle.
    ASSERT_TRUE(conn.PushWatermark(1, {.Tag = Idle, .Time = 140}));
    EXPECT_EQ(LaneItems(conn), std::vector<std::string>{});
    conn.Finish(0);
    EXPECT_EQ(LaneItems(conn), (std::vector<std::string>{"i130"}));
}

// Also a watermark that does not raise the minimum, which a reader that takes them would
// not see.
TEST(SchedulerConnection, GatherPlainFetchThrowsOnAnyWatermark) {
    TGatherConnection conn(4);
    conn.Resize(2, 1);
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 10}));
    TRowSet out{};
    EXPECT_THROW(conn.Fetch(0, out), std::logic_error);
}

TEST(SchedulerConnection, GatherThrowsOnALaneWatermarkThatGoesDown) {
    TGatherConnection conn(4);
    conn.Resize(2, 1);
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 100}));
    ASSERT_TRUE(conn.PushWatermark(1, {.Time = 90}));
    EXPECT_THROW(LaneItems(conn), std::logic_error);
}

TEST(SchedulerConnection, BroadcastCopiesWatermarksToItsOpenLanes) {
    std::atomic<int> destroyCount = 0;
    TBroadcastConnection conn(2);
    conn.Resize(1, 3);
    conn.Close(2);
    ASSERT_TRUE(conn.Push(0, MakeRowSet(1, &destroyCount)));
    ASSERT_TRUE(conn.PushWatermark(0, {.Time = 70}));
    conn.Finish(0);

    EXPECT_EQ(LaneItems(conn, 0), (std::vector<std::string>{"r1", "w70"}));
    EXPECT_EQ(LaneItems(conn, 1), (std::vector<std::string>{"r1", "w70"}));
    EXPECT_EQ(LaneItems(conn, 2), std::vector<std::string>{});
    EXPECT_EQ(destroyCount.load(), 1);
}

TEST(SchedulerConnection, LanesDestroyedWithQueuedWatermarksReleaseOnlyRowSets) {
    std::atomic<int> destroyCount = 0;
    {
        TOneToOneConnection oneToOne(4);
        ASSERT_TRUE(oneToOne.Push(0, MakeRowSet(1, &destroyCount)));
        ASSERT_TRUE(oneToOne.PushWatermark(0, {.Time = 10}));
        ASSERT_TRUE(oneToOne.Push(0, MakeRowSet(2, &destroyCount)));
        ASSERT_TRUE(oneToOne.PushWatermark(0, {.Time = 20}));

        TBroadcastConnection broadcast(2);
        broadcast.Resize(1, 2);
        ASSERT_TRUE(broadcast.PushWatermark(0, {.Time = 10}));
        ASSERT_TRUE(broadcast.Push(0, MakeRowSet(3, &destroyCount)));
    }
    EXPECT_EQ(destroyCount.load(), 3);
}

} // namespace

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
