#include <gtest/gtest.h>

#include "cpu/o3/vector_vlsu_front.hh"

namespace gem5::o3
{
TEST(VectorVlsuFront, SplitCreditWaitsForS1AndRetriesWithoutLosingTheLane)
{
    VectorVlsuFront<unsigned> front(8, 8, 2, 1);
    ASSERT_TRUE(front.reserve(1, 0, true, 1, 0, true));
    ASSERT_TRUE(front.reserve(2, 0, true, 2, 0, false));
    ASSERT_TRUE(front.arrive(1, 2));
    ASSERT_TRUE(front.arrive(2, 2));
    unsigned grants = 0;
    auto step = [&](unsigned cycle) {
        front.advanceLoadStages(cycle, cycle + 1, cycle + 2,
            [&](unsigned sn) { return sn == 1 || cycle >= 3; },
            [&](unsigned sn) {
                if (sn == 1 && cycle < 4)
                    return false;
                ++grants;
                return true;
            });
    };
    auto take = [&](unsigned cycle) {
        return front.takeReady(true, cycle, [](unsigned) { return true; }, true);
    };
    step(2);
    step(3);
    EXPECT_EQ(grants, 0);
    EXPECT_FALSE(take(3));
    step(4);
    EXPECT_EQ(grants, 2);
    EXPECT_FALSE(take(5));
    EXPECT_EQ(take(6), 1);
    EXPECT_EQ(take(6), 2);
    EXPECT_TRUE(front.empty());
}

TEST(VectorVlsuFront, OneSharedGrantWidthAcrossDirectionsAndIqs)
{
    VectorVlsuFront<unsigned> front(8, 8, 2, 1);
    EXPECT_TRUE(front.reserve(10, 0, true, 110, 100, true));
    EXPECT_TRUE(front.reserve(11, 0, false, 111, 100, true));
    EXPECT_FALSE(front.reserve(12, 0, true, 112, 100, true));
    EXPECT_TRUE(front.reserve(12, 0, true, 112, 101, true));
    EXPECT_EQ(front.occupancy(true), 2u);
    EXPECT_EQ(front.occupancy(false), 1u);
}
TEST(VectorVlsuFront, SchedulingFlightCountsAndArrivalHasRealDeadline)
{
    VectorVlsuFront<unsigned> front(2, 2, 2, 1);
    ASSERT_TRUE(front.reserve(10, 0, true, 110, 100, false));
    EXPECT_FALSE(front.reserve(11, 0, true, 111, 101, false));
    ASSERT_TRUE(front.reserve(9, 0, true, 109, 101, true));
    EXPECT_FALSE(front.reserve(8, 0, true, 108, 102, true));
    EXPECT_FALSE(front.takeReady(true, 200, [](unsigned) { return true; }));
    EXPECT_TRUE(front.arrive(10, 203));
    EXPECT_FALSE(front.arrive(10, 204));
    EXPECT_FALSE(front.takeReady(true, 202, [](unsigned) { return true; }));
    EXPECT_EQ(front.takeReady(true, 203, [](unsigned) { return true; }).value(),110u);
    EXPECT_EQ(front.occupancy(true), 1u);
}
TEST(VectorVlsuFront, CapacityOneProtectsActualHeadWithoutOverflow)
{
    VectorVlsuFront<unsigned> front(1, 1, 2, 1);
    EXPECT_FALSE(front.reserve(970, 0, true, 1970, 100, false));
    EXPECT_TRUE(front.reserve(927, 0, true, 1927, 100, true));
    EXPECT_FALSE(front.reserve(951, 0, true, 1951, 101, true));
    front.arrive(927, 103);
    EXPECT_EQ(front.takeReady(true,103,[](unsigned) { return true; }).value(),1927u);
    EXPECT_TRUE(front.reserve(951,0,true,1951,103,true));
}
TEST(VectorVlsuFront, DuplicateReservationDoesNotSpendAnotherGrant)
{
    VectorVlsuFront<unsigned> front(4,4,2,1);
    EXPECT_TRUE(front.reserve(1,0,true,101,100,true));
    EXPECT_TRUE(front.reserve(1,0,true,101,100,true));
    EXPECT_TRUE(front.reserve(2,0,false,102,100,true));
    EXPECT_EQ(front.occupancy(true),1u);
    EXPECT_EQ(front.occupancy(false),1u);
}
TEST(VectorVlsuFront, NativeBusyKeepsOwnerAndCanSelectOtherReadyPipe)
{
    VectorVlsuFront<unsigned> front(4,4,2,1);
    front.reserve(1,0,true,0,100,true);
    front.reserve(2,0,true,1,100,true);
    front.arrive(1,103);front.arrive(2,103);
    EXPECT_EQ(front.takeReady(true,103,[](unsigned pipe) { return pipe==1; }).value(),1u);
    EXPECT_TRUE(front.contains(1));
    EXPECT_EQ(front.occupancy(true),1u);
    EXPECT_FALSE(front.takeReady(true,103,[](unsigned) { return false; }));
    EXPECT_EQ(front.takeReady(true,104,[](unsigned) { return true; }).value(),0u);
    EXPECT_TRUE(front.empty());
}
TEST(VectorVlsuFront, SquashIsThreadAndSequenceScopedAndStaleArrivalIgnored)
{
    VectorVlsuFront<unsigned> front(4,4,2,1);
    front.reserve(1,0,true,101,100,true);
    front.reserve(2,1,true,102,100,true);
    front.reserve(3,0,false,103,101,true);
    front.arrive(3,104);
    EXPECT_EQ(front.removeIf([](auto const& entry) { return entry.tid==0 && entry.sequence>1; }),1u);
    EXPECT_FALSE(front.arrive(3,105));
    EXPECT_TRUE(front.contains(1));EXPECT_TRUE(front.contains(2));
    EXPECT_FALSE(front.erase(3));
    front.clear();EXPECT_TRUE(front.empty());
    EXPECT_TRUE(front.reserve(4,0,true,104,100,true));
}
TEST(VectorVlsuFront, HeadroomDoesNotDependOnReadyCandidateAge)
{
    VectorVlsuFront<unsigned> front(2,2,2,1);
    EXPECT_TRUE(front.reserve(30,0,true,130,100,false));
    EXPECT_FALSE(front.reserve(20,0,true,120,101,false));
    EXPECT_TRUE(front.reserve(10,0,true,110,101,true));
    EXPECT_EQ(front.occupancy(true),2u);
}
TEST(VectorVlsuFront, WatermarkAndOrderedPolicyUsesTrueHead)
{
    EXPECT_TRUE(vectorVlsuLoadBlocked(6,6,false,false));
    EXPECT_FALSE(vectorVlsuLoadBlocked(7,6,false,false));
    EXPECT_FALSE(vectorVlsuLoadBlocked(0,6,false,true));
    EXPECT_TRUE(vectorVlsuLoadBlocked(16,6,true,false));
    EXPECT_FALSE(vectorVlsuLoadBlocked(16,6,true,true));
    EXPECT_TRUE(vectorVlsuLoadBlocked(1,6,false,false));
    EXPECT_FALSE(vectorVlsuLoadBlocked(1,6,false,true));
}
TEST(VectorVlsuFront, CancelAtEveryPreNativeStateRequiresFreshArrival)
{
    VectorVlsuFront<unsigned> front(4,4,2,1);
    ASSERT_TRUE(front.reserve(1,0,true,101,100,true));
    const auto reserved = front.generation(1);
    EXPECT_TRUE(front.erase(1));
    ASSERT_TRUE(front.reserve(1,0,true,101,101,true));
    EXPECT_FALSE(front.arrive(1,102,reserved));
    const auto preparing = front.generation(1);
    EXPECT_TRUE(front.arrive(1,104,preparing));
    EXPECT_TRUE(front.erase(1));
    ASSERT_TRUE(front.reserve(1,0,true,101,102,true));
    EXPECT_FALSE(front.takeReady(true,200,[](unsigned) { return true; }));
    EXPECT_FALSE(front.arrive(1,103,preparing));
    EXPECT_TRUE(front.arrive(1,203,front.generation(1)));
    EXPECT_FALSE(front.takeReady(true,202,[](unsigned) { return true; }));
    EXPECT_TRUE(front.erase(1)); // Cancel after preparation, before native take.
    EXPECT_TRUE(front.empty());
    ASSERT_TRUE(front.reserve(1,0,true,101,204,true));
    EXPECT_FALSE(front.takeReady(true,205,[](unsigned) { return true; }));
}
TEST(VectorVlsuFront, NativeBudgetIncludesScalarAndReplayWithoutExtraWidthCap)
{
    VectorVlsuNativeBudget budget(3,2,2);
    budget.begin(100);
    EXPECT_TRUE(budget.take(true,0,std::nullopt)); // Native scalar.
    EXPECT_TRUE(budget.take(true,1,std::nullopt)); // Existing replay.
    EXPECT_TRUE(budget.take(true,2,0)); // One staged first issue fits.
    EXPECT_FALSE(budget.take(true,0,1));
    budget.begin(100); // Repeated getInstToFU must not reset the budget.
    EXPECT_FALSE(budget.canTake(true,0,1));
    EXPECT_TRUE(budget.take(false,0,std::nullopt));
    EXPECT_TRUE(budget.take(false,0,1));
    EXPECT_FALSE(budget.take(false,0,0));
    budget.begin(101);
    EXPECT_TRUE(budget.take(true,0,0));
    EXPECT_FALSE(budget.take(true,1,0)); // Same split lane cannot emit twice.
    EXPECT_TRUE(budget.take(true,1,1));
    EXPECT_TRUE(budget.take(true,2,std::nullopt)); // Third native replay allowed.
    EXPECT_FALSE(budget.take(true,0,std::nullopt));
}
TEST(VectorVlsuFront, BlockedMemoryDoesNotDelayComputeOrOtherNativePorts)
{
    // 0/1 represent two compute grants for distinct fixed resources, 10 a
    // blocked load port, and 11 a load on a different available port.
    std::vector<unsigned> ready{0,11,1,10};
    auto canTake = [](unsigned item) { return item != 10; };
    EXPECT_EQ(takeLastEligibleVlsuCandidate(ready,canTake).value(),1u);
    EXPECT_EQ(takeLastEligibleVlsuCandidate(ready,canTake).value(),11u);
    EXPECT_EQ(takeLastEligibleVlsuCandidate(ready,canTake).value(),0u);
    EXPECT_FALSE(takeLastEligibleVlsuCandidate(ready,canTake));
    ASSERT_EQ(ready.size(),1u);
    EXPECT_EQ(ready.front(),10u);
    EXPECT_EQ(takeLastEligibleVlsuCandidate(ready,[](unsigned) { return true; }).value(),10u);
    EXPECT_TRUE(ready.empty());
}
} // namespace gem5::o3
