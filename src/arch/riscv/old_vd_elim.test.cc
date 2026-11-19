#include <gtest/gtest.h>

#include <cstdint>
#include <utility>
#include <vector>

#include "arch/riscv/old_vd_elim.hh"
#include "cpu/o3/issue_queue_dep_graph.hh"

namespace gem5::RiscvISA
{

TEST(OldVdElim, IgnoreWholeNeedsNonZeroVl)
{
    OldVdElimInfo info;
    info.allowElim = true;
    info.vstartIsZero = true;
    info.vm = true;
    info.vta = true;
    info.vlNonZero = false;

    EXPECT_FALSE(canIgnoreOldVd(info));
}

TEST(OldVdElim, IgnoreWholeAllowedWithoutVlmax)
{
    OldVdElimInfo info;
    info.allowElim = true;
    info.vstartIsZero = true;
    info.vm = true;
    info.vta = true;
    info.vlNonZero = true;
    info.vlIsVlmax = false;

    EXPECT_TRUE(canIgnoreOldVd(info));
}

TEST(OldVdElim, IgnoreTailNeedsVlmax)
{
    OldVdElimInfo info;
    info.allowElim = true;
    info.vstartIsZero = true;
    info.vma = true;
    info.vta = false;
    info.vlNonZero = true;
    info.vlIsVlmax = false;
    info.writePartVd = false;

    EXPECT_FALSE(canIgnoreOldVd(info));

    info.vlIsVlmax = true;
    EXPECT_TRUE(canIgnoreOldVd(info));
}

TEST(OldVdElim, DependOldVdBlocksElimination)
{
    OldVdElimInfo info;
    info.allowElim = true;
    info.vstartIsZero = true;
    info.vm = true;
    info.vta = true;
    info.vlNonZero = true;
    info.dependOldVd = true;

    EXPECT_FALSE(canIgnoreOldVd(info));
}

TEST(OldVdElim, WritePartVdBlocksWholeSliceElimination)
{
    OldVdElimInfo info;
    info.allowElim = true;
    info.vstartIsZero = true;
    info.vma = true;
    info.vlNonZero = true;
    info.vlIsVlmax = true;
    info.writePartVd = true;

    EXPECT_FALSE(canIgnoreOldVd(info));

    info.vta = true;
    EXPECT_FALSE(canIgnoreOldVd(info));
}

TEST(OldVdElim, LateIgnoreRemovesEdgeBeforeIssuedLoadCancel)
{
    struct FakeInst
    {
        bool oldVdReady = false;
        bool oldVdInvalid = false;
        bool issued = false;
        bool canceled = false;
    };

    FakeInst producer;
    FakeInst consumer;
    FakeInst otherConsumer;
    using Edge = std::pair<uint8_t, FakeInst *>;
    std::vector<Edge> oldVdEdges{
        {2, &consumer}, {2, &consumer}, {3, &consumer}, {2, &otherConsumer}};

    // C entered IQ before VL summary was known, so the old_vd edge exists.
    ASSERT_EQ(oldVdEdges.size(), 4u);

    // Late elimination must remove every matching edge before changing C's
    // source state.  The unrelated source and consumer edge must remain.
    const auto removed = gem5::o3::detail::eraseDependencyEdges(
        oldVdEdges, uint8_t{2}, &consumer);
    EXPECT_EQ(removed, 2u);
    consumer.oldVdReady = true;
    consumer.oldVdInvalid = true;
    consumer.issued = true;

    // A replay/loadCancel of the producer walks the remaining graph.  There
    // must be no stale old_vd edge that attempts to cancel an issued C.
    for (const auto &[src_idx, dependent] : oldVdEdges) {
        if (src_idx == 2 && dependent == &consumer && dependent->issued) {
            dependent->canceled = true;
        }
    }
    EXPECT_FALSE(consumer.canceled);
    EXPECT_EQ(oldVdEdges.size(), 2u);
    EXPECT_EQ(oldVdEdges[0].first, 3u);
    EXPECT_EQ(oldVdEdges[1].second, &otherConsumer);
    (void)producer;
}

TEST(OldVdElim, WritebackRechecksSpeculativelyReadyVlSource)
{
    // A speculative VL wake marks the source ready before the VL summary is
    // available.  The later non-speculative writeback must retry elimination
    // while the consumer is still pending in the IQ.
    EXPECT_TRUE(gem5::o3::detail::shouldRetryOldVdElimination(
        true, false, false));
    EXPECT_FALSE(gem5::o3::detail::shouldRetryOldVdElimination(
        false, false, false));
    EXPECT_FALSE(gem5::o3::detail::shouldRetryOldVdElimination(
        true, true, false));
    EXPECT_FALSE(gem5::o3::detail::shouldRetryOldVdElimination(
        true, false, true));
}

TEST(OldVdElim, MemoryPolicyKeepsPartialAndUnsupportedPaths)
{
    OldVdElimInfo unit_stride;
    unit_stride.allowElim = true;
    unit_stride.vstartIsZero = true;
    unit_stride.vm = true;
    unit_stride.vta = true;
    unit_stride.vlNonZero = true;
    EXPECT_TRUE(canIgnoreOldVd(unit_stride));

    OldVdElimInfo vl_zero = unit_stride;
    vl_zero.vlNonZero = false;
    EXPECT_FALSE(canIgnoreOldVd(vl_zero));

    OldVdElimInfo masked_tail_undisturbed = unit_stride;
    masked_tail_undisturbed.vm = false;
    masked_tail_undisturbed.vma = false;
    masked_tail_undisturbed.vlIsVlmax = true;
    EXPECT_FALSE(canIgnoreOldVd(masked_tail_undisturbed));

    OldVdElimInfo partial_unit_stride = unit_stride;
    partial_unit_stride.vta = false;
    partial_unit_stride.vlIsVlmax = true;
    partial_unit_stride.writePartVd = true;
    EXPECT_FALSE(canIgnoreOldVd(partial_unit_stride));

    OldVdElimInfo strided_or_indexed = unit_stride;
    strided_or_indexed.dependOldVd = true;
    EXPECT_FALSE(canIgnoreOldVd(strided_or_indexed));
}

TEST(OldVdElim, ClassifiesArithmeticAndMemoryOpClasses)
{
    EXPECT_EQ(classifyOldVdOpClass(enums::VectorIntegerArith),
              OldVdOpClassBucket::VectorIntegerArith);
    EXPECT_EQ(classifyOldVdOpClass(enums::VectorUnitStrideLoad),
              OldVdOpClassBucket::VectorUnitStrideLoad);
    EXPECT_EQ(classifyOldVdOpClass(enums::VectorStridedLoad),
              OldVdOpClassBucket::OtherVectorMemory);
    EXPECT_EQ(classifyOldVdOpClass(enums::IntAlu), OldVdOpClassBucket::Other);
}

TEST(OldVdElim, ScopeModesSelectStageAndClass)
{
    EXPECT_TRUE(oldVdElimModeAllows(
        "all", OldVdElimStage::Rename, enums::VectorIntegerArith));
    EXPECT_TRUE(oldVdElimModeAllows(
        "rename-only", OldVdElimStage::Rename,
        enums::VectorIntegerArith));
    EXPECT_FALSE(oldVdElimModeAllows(
        "rename-only", OldVdElimStage::IssueQueue,
        enums::VectorIntegerArith));
    EXPECT_TRUE(oldVdElimModeAllows(
        "iq-late-only", OldVdElimStage::IssueQueue,
        enums::VectorUnitStrideLoad));
    EXPECT_TRUE(oldVdElimModeAllows(
        "arithmetic-only", OldVdElimStage::IssueQueue,
        enums::VectorIntegerArith));
    EXPECT_FALSE(oldVdElimModeAllows(
        "unit-stride-load-only", OldVdElimStage::Rename,
        enums::VectorIntegerArith));
}


TEST(OldVdElim, RequiresZeroVstartProof)
{
    OldVdElimInfo info;
    info.allowElim = true;
    info.vm = true;
    info.vta = true;
    info.vlNonZero = true;
    info.vlIsVlmax = true;
    EXPECT_FALSE(canIgnoreOldVd(info));
    info.vstartIsZero = true;
    EXPECT_TRUE(canIgnoreOldVd(info));
}

TEST(OldVdElim, ArithmeticScopeIncludesFloatingPoint)
{
    EXPECT_TRUE(oldVdElimModeAllows("arithmetic-only",
        OldVdElimStage::IssueQueue, enums::VectorFloatArith));
    EXPECT_FALSE(oldVdElimModeAllows("arithmetic-only",
        OldVdElimStage::IssueQueue, enums::VectorUnitStrideLoad));
}

TEST(OldVdElim, MatrixPresetMAClassUsesFloatingPointScope)
{
    EXPECT_EQ(classifyOldVdOpClass(enums::VectorFloatMA),
              OldVdOpClassBucket::VectorFloatArith);
    EXPECT_TRUE(oldVdElimModeAllows("arithmetic-only",
        OldVdElimStage::IssueQueue, enums::VectorFloatMA));
}

TEST(OldVdElim, DispatchSelectiveKeepsArithmeticEarlyAndLate)
{
    for (const auto stage : {OldVdElimStage::Rename,
                             OldVdElimStage::IssueQueue}) {
        for (const auto op : {enums::VectorIntegerArith,
                              enums::VectorFloatArith,
                              enums::VectorFloatMA}) {
            EXPECT_TRUE(oldVdElimModeAllows("load-dispatch-only", stage, op));
        }
    }
}

TEST(OldVdElim, DispatchSelectiveLoadHasOnlyAdmissionOpportunity)
{
    EXPECT_FALSE(oldVdElimModeAllows("load-dispatch-only",
        OldVdElimStage::Rename, enums::VectorUnitStrideLoad));
    EXPECT_FALSE(oldVdElimModeAllows("load-dispatch-only",
        OldVdElimStage::IssueQueue, enums::VectorUnitStrideLoad));
    EXPECT_TRUE(oldVdElimModeAllows("load-dispatch-only",
        OldVdElimStage::Dispatch, enums::VectorUnitStrideLoad));
}

} // namespace gem5::RiscvISA
