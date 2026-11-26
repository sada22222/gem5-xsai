#include <gtest/gtest.h>

#include <vector>

#include "cpu/o3/vector_divide_queue.hh"

namespace gem5::o3 {
using Queue = VectorDivideQueue<int>;

TEST(VectorDivideQueue, ReservationCapacityIncludesSchedulingPipeline)
{
    Queue q(2);
    EXPECT_TRUE(q.reserve(1, 0, 10));
    EXPECT_TRUE(q.reserve(2, 0, 20));
    EXPECT_TRUE(q.reserve(2, 0, 20));
    EXPECT_FALSE(q.reserve(3, 0, 30));
    EXPECT_EQ(q.size(), 2U);
    EXPECT_FALSE(q.runnable());
}

TEST(VectorDivideQueue, BufferedMixedFamilyStartsOnNextEdge)
{
    Queue q(2);
    ASSERT_TRUE(q.reserve(1, 0, 100)); // IntDiv
    ASSERT_TRUE(q.arrive(1));
    ASSERT_TRUE(q.start(1));
    ASSERT_TRUE(q.take(1));
    ASSERT_TRUE(q.reserve(2, 0, 200)); // FPDiv on the SAME resource
    ASSERT_TRUE(q.arrive(2));
    EXPECT_FALSE(q.runnable());
    EXPECT_FALSE(q.start(2));
    ASSERT_TRUE(q.finish(1, 101));
    q.advance(100);
    EXPECT_FALSE(q.runnable());
    q.advance(101);
    ASSERT_TRUE(q.runnable());
    EXPECT_EQ(q.front()->owner, 2U);
    EXPECT_EQ(q.front()->payload, 200);
    EXPECT_TRUE(q.start(2));
    EXPECT_TRUE(q.take(2));
    EXPECT_FALSE(q.take(2));
}

TEST(VectorDivideQueue, ArrivalsRespectGrantOrder)
{
    Queue q(2);
    ASSERT_TRUE(q.reserve(1, 0, 10));
    ASSERT_TRUE(q.reserve(2, 0, 20));
    ASSERT_TRUE(q.arrive(2));
    EXPECT_FALSE(q.runnable());
    ASSERT_TRUE(q.arrive(1));
    EXPECT_TRUE(q.runnable());
    EXPECT_EQ(q.front()->owner, 1U);
    EXPECT_FALSE(q.arrive(1));
}

TEST(VectorDivideQueue, CancelAndSelectiveSquashReleaseOnce)
{
    Queue q(2);
    ASSERT_TRUE(q.reserve(1, 0, 10));
    ASSERT_TRUE(q.reserve(2, 1, 20));
    ASSERT_TRUE(q.arrive(1));
    ASSERT_TRUE(q.start(1));
    ASSERT_TRUE(q.take(1));
    ASSERT_TRUE(q.arrive(2));
    EXPECT_EQ(q.eraseIf([](const auto& s) { return s.tid == 0; }), 1U);
    EXPECT_TRUE(q.runnable());
    EXPECT_FALSE(q.finish(1, 99)); // stale completion cannot free next owner
    EXPECT_FALSE(q.cancel(1));
    EXPECT_EQ(q.front()->owner, 2U);
    EXPECT_TRUE(q.cancel(2));
    EXPECT_TRUE(q.empty());
    EXPECT_EQ(q.eraseIf([](const auto&) { return true; }), 0U);
}

TEST(VectorDivideQueue, CompletionMustFollowRealFuStart)
{
    Queue q(2);
    ASSERT_TRUE(q.reserve(1, 0, 10));
    ASSERT_TRUE(q.arrive(1));
    EXPECT_FALSE(q.finish(1, 2));
    ASSERT_TRUE(q.start(1));
    EXPECT_FALSE(q.finish(1, 2));
    ASSERT_TRUE(q.take(1));
    EXPECT_TRUE(q.finish(1, 2));
    EXPECT_FALSE(q.finish(1, 2));
    q.advance(1);
    EXPECT_EQ(q.size(), 1U);
    q.advance(2);
    EXPECT_TRUE(q.empty());
}

TEST(VectorDivideQueue, AllocationUsesBothExecutionUnitsBeforeInputSlots)
{
    std::vector<Queue> pool(2, Queue(2));
    auto* first = selectVectorDivideResource(pool, 1);
    ASSERT_NE(first, nullptr);
    ASSERT_TRUE(first->reserve(1, 0, 10));
    auto* second = selectVectorDivideResource(pool, 2);
    ASSERT_NE(second, nullptr);
    EXPECT_NE(first, second);
    ASSERT_TRUE(second->reserve(2, 0, 20));
    ASSERT_TRUE(first->arrive(1));
    ASSERT_TRUE(second->arrive(2));
    EXPECT_TRUE(first->start(1));
    EXPECT_TRUE(second->start(2));
    EXPECT_TRUE(first->take(1));
    EXPECT_TRUE(second->take(2));
    // Repeated admission retains the original owner, not the emptiest unit.
    EXPECT_EQ(selectVectorDivideResource(pool, 2), second);
    auto* third = selectVectorDivideResource(pool, 3);
    ASSERT_NE(third, nullptr);
    ASSERT_TRUE(third->reserve(3, 0, 30));
    auto* fourth = selectVectorDivideResource(pool, 4);
    ASSERT_NE(fourth, nullptr);
    EXPECT_NE(third, fourth);
    ASSERT_TRUE(fourth->reserve(4, 0, 40));
    EXPECT_EQ(selectVectorDivideResource(pool, 5), nullptr);
}

TEST(VectorDivideQueue, BusyObservationStartsAtRealTakeAndEndsAtReady)
{
    Queue q(2);
    ASSERT_TRUE(q.reserve(1, 0, 10));
    EXPECT_FALSE(q.executionBusy());
    ASSERT_TRUE(q.arrive(1));
    EXPECT_FALSE(q.executionBusy());
    ASSERT_TRUE(q.start(1));
    EXPECT_FALSE(q.executionBusy()); // promoted but not taken into real FU
    ASSERT_TRUE(q.take(1));
    EXPECT_TRUE(q.executionBusy());
    ASSERT_TRUE(q.finish(1, 9));
    EXPECT_TRUE(q.executionBusy()); // output handshake / cooling owns unit
    q.advance(8);
    EXPECT_TRUE(q.executionBusy());
    q.advance(9);
    EXPECT_FALSE(q.executionBusy());
}

TEST(VectorDivideQueue, PruningAttributesOneRemovalPerOwner)
{
    Queue q(2);
    ASSERT_TRUE(q.reserve(1, 0, 3)); // both squash and cancel: squash wins
    ASSERT_TRUE(q.reserve(2, 1, 2)); // cancel only
    const auto is_squashed = [](const auto& s) { return s.payload & 1; };
    const auto is_canceled = [](const auto& s) { return s.payload & 2; };
    const auto first = pruneVectorDivideResource(q, is_squashed, is_canceled);
    EXPECT_EQ(first.squashed, 1U);
    EXPECT_EQ(first.canceled, 1U);
    const auto second = pruneVectorDivideResource(q, is_squashed, is_canceled);
    EXPECT_EQ(second.squashed, 0U);
    EXPECT_EQ(second.canceled, 0U);
    EXPECT_FALSE(q.cancel(1)); // later explicit callback cannot recount it
    EXPECT_EQ(q.eraseIf([](const auto&) { return true; }), 0U);
}

TEST(VectorDivideQueue, NoInputBufferLimitsCapacityToActiveOwner)
{
    Queue q(1);
    EXPECT_TRUE(q.reserve(1, 0, 10));
    EXPECT_FALSE(q.reserve(2, 0, 20));
    EXPECT_TRUE(q.cancel(1));
    EXPECT_TRUE(q.reserve(2, 0, 20));
}
} // namespace gem5::o3
