#include "arch/riscv/vfexp2.hh"

#include <gtest/gtest.h>

namespace gem5::RiscvISA
{

namespace
{

void
expectLane(Vfexp2Format format, uint32_t value, uint8_t rm,
           uint32_t expectedBits, uint8_t expectedFlags)
{
    const auto result = vfexp2(value, format, rm);
    EXPECT_EQ(result.bits, expectedBits);
    EXPECT_EQ(result.flags, expectedFlags);
}

TEST(Vfexp2, PolynomialAndFormatSelection)
{
    // RTL polynomial coefficients and intermediate truncation are visible
    // at the result precision, including close to the negative wrap at 0.
    expectLane(Vfexp2Format::Fp32, 0x3fc00000, 0, 0x403504f4, 1);
    expectLane(Vfexp2Format::Fp32, 0xb2000000, 0, 0x3f7fffff, 1);
    expectLane(Vfexp2Format::Fp32, 0xbf2aaaab, 0, 0x3f214517, 1);
    expectLane(Vfexp2Format::Fp16, 0x38a3, 1, 0x3dfa, 1);
    expectLane(Vfexp2Format::Bf16, 0xbf2a, 0, 0x3f22, 1);
}

TEST(Vfexp2, ExceptionalInputs)
{
    expectLane(Vfexp2Format::Fp16, 0x7c01, 0, 0x7e00, 16);
    expectLane(Vfexp2Format::Fp32, 0xffc00123, 0, 0x7fc00000, 0);
    expectLane(Vfexp2Format::Bf16, 0xff80, 0, 0, 0);
    expectLane(Vfexp2Format::Fp32, 0x80000001, 3, 0x3f800000, 1);
    expectLane(Vfexp2Format::Fp32, 0x80000000, 3, 0x3f800000, 0);
}

TEST(Vfexp2, DirectedRoundingAndRange)
{
    expectLane(Vfexp2Format::Fp32, 0x3fc00000, 2, 0x403504f3, 1);
    expectLane(Vfexp2Format::Fp16, 0xc1a1, 3, 0x308d, 1);
    expectLane(Vfexp2Format::Bf16, 0x4300, 2, 0x7f7f, 5);
    // Exact least subnormal versus halfway to zero in RNE and RMM.
    expectLane(Vfexp2Format::Fp32, 0xc3150000, 0, 1, 0);
    expectLane(Vfexp2Format::Fp32, 0xc3160000, 0, 0, 3);
    expectLane(Vfexp2Format::Fp32, 0xc3160000, 4, 1, 3);
}

} // anonymous namespace
} // namespace gem5::RiscvISA
