#include <gtest/gtest.h>

#include "cpu/o3/vector_merge.hh"

namespace gem5::o3
{

TEST(VectorMerge, RegisteredLoadCreditsReturnOncePerBankAndSurviveSquash)
{
    VectorMergeQueue<unsigned> queue(4, 1, 2);
    for (unsigned sn = 0; sn < 4; ++sn)
        ASSERT_TRUE(queue.admit(sn, true, sn, true));
    EXPECT_EQ(queue.removeIf([](unsigned sn) { return sn % 2 == 0; }), 2);
    ASSERT_TRUE(queue.complete(1, 10));
    EXPECT_EQ(queue.popReady(true, 10), 1);
    EXPECT_EQ(queue.freeCount(true), 0);
    queue.advanceReturns();
    EXPECT_EQ(queue.freeCount(true), 0);
    queue.advanceReturns();
    EXPECT_EQ(queue.freeCount(true), 2);
    queue.advanceReturns();
    EXPECT_EQ(queue.freeCount(true), 3);
    EXPECT_TRUE(queue.admit(4, true, 4, true));
    queue.clear();
    EXPECT_TRUE(queue.empty());
    EXPECT_EQ(queue.freeCount(true), 4);
}

TEST(VectorMerge, CapacityIsHeldUntilResultRelease)
{
    VectorMergeQueue<unsigned> queue(2);
    EXPECT_TRUE(queue.admit(10, true, 100, true));
    EXPECT_TRUE(queue.admit(11, true, 101, true));
    EXPECT_TRUE(queue.admit(10, true, 100, true)); // Replay reuses its entry.
    EXPECT_FALSE(queue.admit(12, true, 102, true));
    EXPECT_TRUE(queue.complete(10, 8));
    EXPECT_FALSE(queue.complete(10, 9));
    EXPECT_FALSE(queue.popReady(true, 7).has_value());
    EXPECT_FALSE(queue.admit(12, true, 102, true));
    ASSERT_TRUE(queue.popReady(true, 8).has_value());
    EXPECT_TRUE(queue.admit(12, true, 102, true));
}

TEST(VectorMerge, LoadAndStorePoolsAndReadyOrdering)
{
    VectorMergeQueue<unsigned> queue(2);
    EXPECT_TRUE(queue.admit(1, true, 11, true));
    EXPECT_TRUE(queue.admit(2, true, 12, true));
    EXPECT_TRUE(queue.admit(3, false, 13, true));
    EXPECT_TRUE(queue.complete(1, 20));
    EXPECT_TRUE(queue.complete(2, 10));
    EXPECT_TRUE(queue.complete(3, 10));
    EXPECT_EQ(queue.popReady(true, 10).value(), 12u);
    EXPECT_EQ(queue.popReady(false, 10).value(), 13u);
    EXPECT_FALSE(queue.popReady(true, 19).has_value());
    EXPECT_EQ(queue.popReady(true, 20).value(), 11u);
    EXPECT_TRUE(queue.empty());
}

TEST(VectorMerge, SquashReleasesReservedAndCompletedEntries)
{
    VectorMergeQueue<unsigned> queue(2);
    queue.admit(1, true, 11, true);
    queue.admit(2, true, 12, true);
    queue.complete(2, 10);
    EXPECT_EQ(queue.removeIf([](unsigned item) { return item >= 11; }), 2u);
    EXPECT_TRUE(queue.empty());
    EXPECT_TRUE(queue.admit(3, true, 13, true));
    EXPECT_FALSE(queue.popReady(true, 100).has_value());
    queue.clear();
    EXPECT_TRUE(queue.empty());
}

TEST(VectorMerge, NonHeadsPreserveExistingCapacityForLsqHead)
{
    VectorMergeQueue<unsigned> queue(3);
    EXPECT_TRUE(queue.admit(20, true, 120, false));
    EXPECT_TRUE(queue.admit(21, true, 121, false));
    EXPECT_FALSE(queue.admit(22, true, 122, false));
    EXPECT_EQ(queue.occupancy(true), 2u);
    EXPECT_TRUE(queue.admit(10, true, 110, true));
    EXPECT_EQ(queue.occupancy(true), 3u);
    EXPECT_FALSE(queue.admit(9, true, 109, true));
    EXPECT_FALSE(queue.admit(23, true, 123, false));
}

TEST(VectorMerge, CapacityOneAdmitsOnlyLsqHeadsAndReusesReplay)
{
    VectorMergeQueue<unsigned> queue(1);
    // The RED trace's younger whole load must not reserve ahead of the
    // older indexed load and then replay behind an intervening store.
    EXPECT_FALSE(queue.admit(970, true, 1970, false));
    ASSERT_TRUE(queue.admit(927, true, 1927, true));
    EXPECT_TRUE(queue.admit(927, true, 1927, false));
    EXPECT_EQ(queue.occupancy(true), 1u);
    EXPECT_TRUE(queue.complete(927, 16));
    EXPECT_FALSE(queue.complete(927, 17));
    EXPECT_FALSE(queue.popReady(true, 15).has_value());
    ASSERT_EQ(queue.popReady(true, 16).value(), 1927u);
    EXPECT_FALSE(queue.admit(970, true, 1970, false));
    EXPECT_TRUE(queue.admit(951, true, 1951, true));
    queue.complete(951, 32);
    EXPECT_EQ(queue.popReady(true, 32).value(), 1951u);
    EXPECT_TRUE(queue.admit(970, true, 1970, true));
    EXPECT_EQ(queue.occupancy(true), 1u);
}

TEST(VectorMerge, HeadroomIsIndependentForLoadAndStorePools)
{
    VectorMergeQueue<unsigned> queue(2);
    EXPECT_TRUE(queue.admit(20, true, 120, false));
    EXPECT_FALSE(queue.admit(21, true, 121, false));
    EXPECT_TRUE(queue.admit(30, false, 130, false));
    EXPECT_FALSE(queue.admit(31, false, 131, false));
    EXPECT_TRUE(queue.admit(10, true, 110, true));
    EXPECT_TRUE(queue.admit(11, false, 111, true));
    EXPECT_EQ(queue.occupancy(true), 2u);
    EXPECT_EQ(queue.occupancy(false), 2u);
    EXPECT_EQ(queue.removeIf([](unsigned) { return true; }), 4u);
    EXPECT_TRUE(queue.empty());
    EXPECT_TRUE(queue.admit(40, false, 140, false));
    EXPECT_FALSE(queue.admit(41, false, 141, false));
    queue.clear();
    EXPECT_TRUE(queue.admit(12, false, 112, true));
    EXPECT_FALSE(queue.empty());
}

TEST(VectorMerge, ConfigurableReserveRemainsInsideCapacity)
{
    VectorMergeQueue<unsigned> queue(4, 2);
    EXPECT_TRUE(queue.admit(10, true, 110, false));
    EXPECT_TRUE(queue.admit(11, true, 111, false));
    EXPECT_FALSE(queue.admit(12, true, 112, false));
    EXPECT_TRUE(queue.admit(1, true, 101, true));
    EXPECT_TRUE(queue.admit(2, true, 102, true));
    EXPECT_EQ(queue.occupancy(true), 4u);
    EXPECT_FALSE(queue.admit(3, true, 103, true));
    EXPECT_TRUE(queue.admit(10, true, 110, false));
    EXPECT_EQ(queue.occupancy(true), 4u);
    queue.clear();
    EXPECT_TRUE(queue.admit(4, true, 104, true));
    EXPECT_TRUE(queue.admit(5, true, 105, false));
    EXPECT_FALSE(queue.admit(6, true, 106, false));
}

TEST(VectorMerge, FullReserveIsHeadOnlyAndDisabledIgnoresReserve)
{
    VectorMergeQueue<unsigned> queue(2, 2);
    EXPECT_FALSE(queue.admit(10, false, 110, false));
    EXPECT_TRUE(queue.admit(1, false, 101, true));
    EXPECT_TRUE(queue.admit(2, false, 102, true));
    EXPECT_FALSE(queue.admit(3, false, 103, true));
    VectorMergeQueue<unsigned> disabled(0, 999);
    EXPECT_FALSE(disabled.admit(1, true, 101, true));
    EXPECT_FALSE(disabled.admit(2, false, 102, false));
    EXPECT_TRUE(disabled.empty());
}

TEST(VectorMerge, EnabledReserveRejectsZeroAndOverflow)
{
    EXPECT_DEATH((VectorMergeQueue<unsigned>(2, 0)), "oldestReserve");
    EXPECT_DEATH((VectorMergeQueue<unsigned>(2, 3)), "oldestReserve");
}

} // namespace gem5::o3
