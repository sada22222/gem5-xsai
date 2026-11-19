#include <gtest/gtest.h>

#include "arch/riscv/vector_timing.hh"

namespace gem5::RiscvISA
{
constexpr uint32_t op(unsigned f3, unsigned f6, unsigned vs1 = 0)
{ return (f6 << 26) | (vs1 << 15) | (f3 << 12) | 0x57; }

TEST(VectorTiming, FixedSemanticClasses)
{
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(0, 0))), 1U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(2, 0x25))), 2U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(4, 0x27))), 2U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(1, 0))), 1U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(1, 0x24))), 3U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(5, 0x2c))), 3U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(1, 0x12, 3))), 2U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(1, 0x13, 4))), 2U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(1, 0x13, 16))), 1U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(0, 0x30))), 2U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(1, 7))), 1U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(4, 0x0e))), 2U);
    EXPECT_EQ(vectorFixedResultCycles(classifyVectorTiming(op(3, 0x27))), 2U);
}

TEST(VectorTiming, ScalarMemoryConfigAndHelpersRetainNative)
{
    EXPECT_EQ(classifyVectorTiming(0x13), VectorTimingFU::None);
    EXPECT_EQ(classifyVectorTiming(0x07), VectorTimingFU::None);
    EXPECT_EQ(classifyVectorTiming(op(7, 0, 1)), VectorTimingFU::None);
    EXPECT_EQ(selectVectorTimingOpLatency(false, true, op(1, 0x24), 1), 1U);
    EXPECT_EQ(selectVectorTimingOpLatency(true, false, op(1, 0x24), 1), 1U);
    EXPECT_EQ(selectVectorTimingOpLatency(true, true, op(1, 0x24), 1), 4U);
    EXPECT_EQ(selectVectorTimingOpLatency(true, true, op(1, 0), 1), 2U);
}

TEST(VectorTiming, KeepVlImmediateConfigUsesAZeroResultCycleVectorClass)
{
    // VSETVLI x0,x0 consumes old VL for every immediate vtype. Other
    // configuration forms retain their existing integer execution class.
    for (unsigned vtype = 0; vtype < 2048; ++vtype) {
        const uint32_t keep = (vtype << 20) | 0x7057;
        const auto fu = classifyVectorTiming(keep);
        ASSERT_NE(fu, VectorTimingFU::None) << std::hex << keep;
        EXPECT_EQ(vectorFixedResultCycles(fu), 0U);
        EXPECT_EQ(classifyVectorTiming(keep | (1U << 7)), VectorTimingFU::None);
        EXPECT_EQ(classifyVectorTiming(keep | (1U << 15)), VectorTimingFU::None);
        EXPECT_EQ(classifyVectorTiming(keep | (1U << 31)), VectorTimingFU::None);
    }
}

TEST(VectorTiming, UnarySqrtReadsVs2InsteadOfOldDestination)
{
    EXPECT_EQ(vectorTimingDividendSource(VectorTimingFU::FpSqrt), 0U);
    EXPECT_EQ(vectorTimingDividendSource(VectorTimingFU::IntDiv), 1U);
    EXPECT_EQ(vectorTimingDividendSource(VectorTimingFU::FpDiv), 1U);
}

TEST(VectorTiming, IntegerDivisionDataAndPhysicalLaneDependence)
{
    EXPECT_EQ(vectorIntegerDivideLaneCycles(100, 0, 32, false, 0), 6U);
    EXPECT_EQ(vectorIntegerDivideLaneCycles(0, 3, 16, false, 8), 6U);
    EXPECT_EQ(vectorIntegerDivideLaneCycles(0, 3, 32, false, 8), 6U);
    EXPECT_EQ(vectorIntegerDivideLaneCycles(0, 3, 64, false, 8), 6U);
    EXPECT_EQ(vectorIntegerDivideLaneCycles(100, 1, 32, false, 0), 6U);
    EXPECT_EQ(vectorIntegerDivideLaneCycles(1, 100, 32, false, 0), 6U);
    EXPECT_EQ(vectorIntegerDivideLaneCycles(100, 3, 32, false, 0), 8U);
    EXPECT_EQ(vectorIntegerDivideLaneCycles(0x7fffffff, 3, 32, false, 0), 14U);
    EXPECT_EQ(vectorIntegerDivideLaneCycles(uint32_t(-100), 3, 32, true, 0), 8U);
    EXPECT_EQ(vectorIntegerDivideLaneCycles(100, 3, 8, false, 0), 9U);
    EXPECT_EQ(vectorIntegerDivideLaneCycles(100, 3, 8, false, 8), 8U);
    EXPECT_EQ(vectorIntegerDivideLaneCycles(0, 3, 8, false, 0), 5U);
}

TEST(VectorTiming, IntegerDividerWaitsForUnselectedPhysicalBlocks)
{
    // The low I8 subunits impose nine cycles although the selected SRT32
    // element needs only eight. Masked/inactive lanes are not skipped.
    const std::array<uint64_t, 2> a = {0x0000006400000064, 0x0000006400000064};
    const std::array<uint64_t, 2> b = {0x0000000300000003, 0x0000000300000003};
    EXPECT_EQ(vectorIntegerDivideResultCycles(a, b, 32, false), 9U);
    EXPECT_EQ(vectorIntegerDivideResultCycles({0, 0}, b, 32, false), 6U);
    EXPECT_EQ(vectorIntegerDivideResultCycles(a, {0, 0}, 32, false), 6U);
    EXPECT_EQ(vectorIntegerDivideResultCycles(a, {1, 1}, 64, false), 9U);
}

TEST(VectorTiming, VectorFpDivDoesNotUseScalarFastPaths)
{
    EXPECT_EQ(vectorFloatDivideResultCycles(16), 6U);
    EXPECT_EQ(vectorFloatDivideResultCycles(32), 8U);
    EXPECT_EQ(vectorFloatDivideResultCycles(64), 13U);
    EXPECT_EQ(vectorSqrtLaneCycles(0x3f800000, 32), 8U);
    EXPECT_EQ(vectorSqrtLaneCycles(0, 32), 8U);
    EXPECT_EQ(vectorSqrtLaneCycles(0x3ff0000000000000, 64), 14U);
    EXPECT_EQ(vectorSqrtLaneCycles(0x7ff0000000000000, 64), 14U);
    EXPECT_EQ(vectorSqrtLaneCycles(1, 64), 15U);
    EXPECT_EQ(vectorSqrtLaneCycles(0, 64), 15U);
    EXPECT_TRUE(vectorTimingVariable(classifyVectorTiming(op(2, 0x20))));
    EXPECT_TRUE(vectorTimingVariable(classifyVectorTiming(op(1, 0x20))));
    EXPECT_TRUE(vectorTimingVariable(classifyVectorTiming(op(1, 0x13))));
    EXPECT_FALSE(vectorTimingVariable(classifyVectorTiming(op(1, 0x24))));
}
} // namespace gem5::RiscvISA
