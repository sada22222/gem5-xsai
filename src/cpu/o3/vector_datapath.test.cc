#include <gtest/gtest.h>

#include "cpu/o3/vector_datapath.hh"

using namespace gem5::o3;
TEST(VectorDatapath, VlSlotIsIndependentOfDataAndSharedByVfPriority)
{
    VectorDatapath d;
    d.begin(10);
    const unsigned vl = 1U << 3;
    // A keep-VL config on VFEX1 loses to VFEX0's VL read, even when older.
    d.plan({{1, 0, 1, vl, -1, 0}, {2, 0, 0, vl, -1, 0},
            {3, 0, 2, vl, -1, 0}}, true, false);
    EXPECT_FALSE(d.allowed(1));
    EXPECT_TRUE(d.allowed(2));
    EXPECT_TRUE(d.allowed(3));
    d.plan({{1, 0, 1, vl, -1, 0}, {2, 0, 0, 7, -1, 0}}, true, false);
    EXPECT_TRUE(d.allowed(1));
    EXPECT_TRUE(d.allowed(2));
    // A forwarded VL needs no RF slot; disabling RF also preserves progress.
    d.plan({{1, 0, 1, 0, -1, 0}, {2, 0, 0, vl, -1, 0}}, true, false);
    EXPECT_TRUE(d.allowed(1));
}
TEST(VectorDatapath, VlReadPriorityDistinguishesVfex3AndDivider)
{
    VectorDatapath d;
    d.begin(10);
    const unsigned vl = 1U << 3;
    d.plan({{1, 0, 4, vl, -1, 0}, {2, 0, 3, vl, -1, 0}}, true, false, true);
    EXPECT_FALSE(d.allowed(1));
    EXPECT_TRUE(d.allowed(2));
    // Existing data-only priority remains unchanged when VL sharing is off.
    d.plan({{1, 0, 4, 1, -1, 0}, {2, 0, 3, 1, -1, 0}}, true, false);
    EXPECT_TRUE(d.allowed(1));
    EXPECT_FALSE(d.allowed(2));
    // Adding an independent group's VL request cannot change this winner.
    d.plan({{1, 0, 4, 1, -1, 0}, {2, 0, 3, 1, -1, 0},
            {3, 0, 1, vl, -1, 0}}, true, false);
    EXPECT_TRUE(d.allowed(1));
    EXPECT_FALSE(d.allowed(2));
    d.plan({{1, 0, 4, 1, -1, 0}, {2, 0, 3, 1, -1, 0}}, true, false, true);
    EXPECT_FALSE(d.allowed(1));
    EXPECT_TRUE(d.allowed(2));
    d.plan({{1, 0, 4, 1, -1, 0}, {2, 0, 3, 1, -1, 0},
            {3, 0, 1, vl, -1, 0}}, true, false, true);
    EXPECT_FALSE(d.allowed(1));
    EXPECT_TRUE(d.allowed(2));
}
TEST(VectorDatapath, ReadSlotsAreSharedBySourceGroup)
{
    VectorDatapath d;
    d.begin(10);
    d.plan({{1, 0, 0, 1, -1, 0}, {2, 0, 1, 1, -1, 0}}, true, false);
    EXPECT_TRUE(d.allowed(1));
    EXPECT_FALSE(d.allowed(2));
}
TEST(VectorDatapath, NonoverlappingSlotsAndDifferentGroupsProceed)
{
    VectorDatapath d;
    d.begin(10);
    d.plan({{1, 0, 0, 1, -1, 0}, {2, 0, 1, 2, -1, 0}, {3, 0, 2, 1, -1, 0}}, true, false);
    EXPECT_TRUE(d.allowed(1));
    EXPECT_TRUE(d.allowed(2));
    EXPECT_TRUE(d.allowed(3));
}
TEST(VectorDatapath, ForwardedInputsNeedNoReadSlot)
{
    VectorDatapath d;
    d.begin(10);
    d.plan({{1, 0, 0, 1, -1, 0}, {2, 0, 1, 0, -1, 0}}, true, false);
    EXPECT_TRUE(d.allowed(2));
}
TEST(VectorDatapath, WbFutureSlotUsesArrivalNotLatencyAlone)
{
    VectorDatapath d;
    d.begin(10);
    d.plan({{1, 0, 0, 0, 0, 16}}, false, true);
    ASSERT_TRUE(d.commit(1));
    d.begin(11);
    d.plan({{2, 0, 1, 0, 0, 16}, {3, 0, 1, 0, 0, 17}}, false, true);
    EXPECT_FALSE(d.allowed(2));
    EXPECT_TRUE(d.allowed(3));
}
TEST(VectorDatapath, ReadRegisteredWriteSlotWithoutConsumingIt)
{
    VectorDatapath d;
    d.begin(10);
    d.plan({{1, 0, 1, 0, 0, 16}}, false, true);
    ASSERT_TRUE(d.commit(1));
    EXPECT_FALSE(d.writeAvailable(2, 0, 16));
    EXPECT_TRUE(d.writeAvailable(2, 1, 16));
    EXPECT_TRUE(d.writeAvailable(2, 0, 17));
    EXPECT_TRUE(d.writeAvailable(1, 0, 16));
    EXPECT_TRUE(d.takeWrite(1, 0, 0, 16));
    EXPECT_FALSE(d.writeAvailable(1, 0, 16));
}

TEST(VectorDatapath, SharedWritePortsAndIndependentPorts)
{
    VectorDatapath d;
    d.begin(10);
    d.plan({{1, 0, 0, 0, 0, 16}, {2, 0, 1, 0, 0, 16}, {3, 0, 3, 0, 2, 16}}, false, true);
    EXPECT_TRUE(d.allowed(1));
    EXPECT_FALSE(d.allowed(2));
    EXPECT_TRUE(d.allowed(3));
}
TEST(VectorDatapath, FailedGrantDoesNotReserveFutureWrite)
{
    VectorDatapath d;
    d.begin(10);
    d.plan({{1, 0, 0, 0, 0, 16}}, false, true);
    d.begin(11);
    d.plan({{2, 0, 1, 0, 0, 16}}, false, true);
    EXPECT_TRUE(d.allowed(2));
}
TEST(VectorDatapath, CancelAndThreadSquashReleaseExactOwners)
{
    VectorDatapath d;
    d.begin(10);
    d.plan({{1, 0, 0, 0, 0, 16}, {2, 1, 2, 0, 1, 16}}, false, true);
    ASSERT_TRUE(d.commit(1));
    ASSERT_TRUE(d.commit(2));
    EXPECT_TRUE(d.cancel(1));
    EXPECT_EQ(d.eraseIf([](const auto &s) { return s.tid == 0; }), 0u);
    EXPECT_EQ(d.eraseIf([](const auto &s) { return s.tid == 1; }), 1u);
    EXPECT_EQ(d.outstanding(), 0u);
}
TEST(VectorDatapath, ActualVariableWriteRespectsFutureSlot)
{
    VectorDatapath d;
    d.begin(10);
    d.plan({{1, 0, 0, 0, 3, 16}}, false, true);
    ASSERT_TRUE(d.commit(1));
    EXPECT_FALSE(d.takeWrite(2, 0, 3, 16));
    EXPECT_TRUE(d.takeWrite(1, 0, 3, 16));
    EXPECT_FALSE(d.takeWrite(2, 0, 3, 16));
    EXPECT_TRUE(d.takeWrite(2, 0, 3, 17));
}
TEST(VectorDatapath, CancellationCannotReleaseConsumedPort)
{
    VectorDatapath d;
    d.begin(10);
    EXPECT_TRUE(d.takeWrite(1, 0, 2, 10));
    EXPECT_FALSE(d.cancel(1));
    EXPECT_FALSE(d.takeWrite(2, 0, 2, 10));
}
TEST(VectorDatapath, RingEpochDoesNotAliasOldWrites)
{
    VectorDatapath d;
    d.begin(10);
    EXPECT_TRUE(d.takeWrite(1, 0, 0, 10));
    d.begin(10 + VectorDatapath::Window);
    EXPECT_TRUE(d.takeWrite(2, 0, 0, 10 + VectorDatapath::Window));
}
TEST(VectorDatapath, PriorityFollowsFixedUnitBeforeAge)
{
    VectorDatapath d;
    d.begin(10);
    d.plan({{1, 0, 1, 7, -1, 0}, {2, 0, 0, 1, -1, 0}}, true, false);
    EXPECT_FALSE(d.allowed(1));
    EXPECT_TRUE(d.allowed(2));
}
TEST(VectorDatapath, DefaultsCanIndependentlyDisableEachResource)
{
    VectorDatapath d;
    d.begin(10);
    d.plan({{1, 0, 0, 7, 0, 16}, {2, 0, 1, 7, 0, 16}}, false, false);
    EXPECT_TRUE(d.allowed(1));
    EXPECT_TRUE(d.allowed(2));
}
TEST(VectorDatapath, UnaryAndImmediateUseVs2Slot)
{
    EXPECT_EQ(vectorReadSlot(0x57, 0, 1, -1, false, false), 1);
    EXPECT_EQ(vectorReadSlot(0x57, 1, 1, -1, false, false), 2);
}
TEST(VectorDatapath, BroadcastDoesNotChargeUnusedVs2)
{
    const uint32_t mv = 0x57 | (4u << 12) | (0x17u << 26);
    EXPECT_EQ(vectorReadSlot(mv, 0, 2, -1, false, false), 0);
    EXPECT_EQ(vectorReadSlot(mv, 1, 2, -1, false, false), -1);
    EXPECT_EQ(vectorReadSlot(mv, 2, 2, -1, false, false), 2);
}
TEST(VectorDatapath, MemoryDataAndPreservationHaveTargetSlots)
{
    EXPECT_EQ(vectorReadSlot(0x07, 2, 2, -1, true, false), 2);
    EXPECT_EQ(vectorReadSlot(0x27, 1, -1, -1, true, true), 2);
    EXPECT_EQ(vectorReadSlot(0x27 | (1u << 26), 1, -1, -1, true, true), 1);
    EXPECT_EQ(vectorReadSlot(0x27 | (1u << 26), 2, -1, -1, true, true), 2);
}
TEST(VectorDatapath, MaskAndVlNeverChargeDataRegisterSlots)
{
    EXPECT_EQ(vectorReadSlot(0x57, 4, 2, 4, false, false), -1);
    EXPECT_EQ(vectorReadSlot(0x57, 3, 2, -1, false, false), -1);
}
TEST(VectorDatapath, ExplicitForwardExpiresAndWbAloneDoesNotBypass)
{
    EXPECT_TRUE(vectorNeedsRf(false, 100, 101));
    EXPECT_FALSE(vectorNeedsRf(true, 100, 101));
    EXPECT_TRUE(vectorNeedsRf(true, 102, 101));
}
