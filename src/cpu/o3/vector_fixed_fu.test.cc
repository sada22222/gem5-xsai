#include <gtest/gtest.h>

#include "cpu/o3/vector_fixed_fu.hh"

namespace gem5::o3 {
using F = RiscvISA::VectorTimingFU;
using A = VectorFixedFuAllocator;

TEST(VectorFixedFU, KeepVlCompetesWithConvertAndCanRematchFpAlu)
{
    const auto keep = RiscvISA::classifyVectorTiming(0x0d307057);
    ASSERT_EQ(vectorFixedFuMask(keep), 2U);
    A a;
    a.plan({{1, F::FpAlu}, {2, keep}, {3, F::FpConvert}});
    EXPECT_EQ(a.unit(1), 3);
    EXPECT_EQ(a.unit(2), 1);
    EXPECT_EQ(a.unit(3), -1);
    ASSERT_TRUE(a.commit(2, 10));
    EXPECT_EQ(a.consume(2), 1);
    EXPECT_EQ(a.outstanding(), 0U);
}

TEST(VectorFixedFU, BankOutputsKeepTheirConnectedUnits)
{
    A a;
    a.plan({{1, F::FpMul, 0, 1U << 2}, {2, F::IntMul, 0, 1U << 0},
            {3, F::KeepVl, 0, 1U << 1}, {4, F::FpAlu, 0, 1U << 3}});
    EXPECT_EQ(a.planned(), 4U);
    EXPECT_EQ(a.unit(1), 2);
    EXPECT_EQ(a.unit(2), 0);
    EXPECT_EQ(a.unit(3), 1);
    EXPECT_EQ(a.unit(4), 3);

    a.plan({{5, F::Permute, 0, 1U << 2}, {6, F::FpConvert, 0, 1U << 3},
            {7, F::FpSqrt, 0, 1U << 4}, {8, F::IntDiv, 0, 1U << 4}});
    EXPECT_EQ(a.planned(), 0U);
}

TEST(VectorFixedFU, SharesIntegerAluAndFmaLaunches)
{
    A a;
    a.plan({{1,F::IntAlu},{2,F::FpMul},{3,F::IntAlu}});
    EXPECT_EQ(a.planned(), 2U);
    EXPECT_NE(a.unit(1), a.unit(2));
    EXPECT_EQ(a.unit(3), -1);
    ASSERT_TRUE(a.commit(1,10));
    ASSERT_TRUE(a.commit(2,10));
    EXPECT_FALSE(a.commit(3,10));
    EXPECT_EQ(a.consume(1), 0);
    EXPECT_EQ(a.consume(2), 2);
    EXPECT_EQ(a.consume(1), -1);
}
TEST(VectorFixedFU, RematchesFlexibleOlderForRestrictiveYounger)
{
    A a;
    a.plan({{1,F::IntAlu},{2,F::IntMul},{3,F::Permute}});
    EXPECT_EQ(a.planned(),2U);
    EXPECT_EQ(a.unit(1),2);
    EXPECT_EQ(a.unit(2),0);
    EXPECT_EQ(a.unit(3),-1);
    a.plan({{4,F::FpAlu},{5,F::FpConvert},{6,F::Misc}});
    EXPECT_EQ(a.unit(4),3);
    EXPECT_EQ(a.unit(5),1);
    EXPECT_EQ(a.unit(6),-1);
}
TEST(VectorFixedFU, CapacityAndPipelineRenewEveryGrantCycle)
{
    A a;
    a.plan({{1,F::IntMul},{2,F::IntMul}});
    EXPECT_EQ(a.planned(),1U);
    EXPECT_TRUE(a.commit(1,0));
    a.plan({{3,F::IntMul}});
    EXPECT_TRUE(a.commit(3,1));
    EXPECT_EQ(a.unit(3),0);
    EXPECT_EQ(a.outstanding(),2U); // result latency never holds launch token
    EXPECT_EQ(a.consume(1),0);
    EXPECT_EQ(a.consume(3),0);
    EXPECT_EQ(a.outstanding(),0U);
}
TEST(VectorFixedFU, CancelSquashAndRetryReleaseExactOwner)
{
    A a;
    a.plan({{1,F::IntAlu},{2,F::FpMul}});
    ASSERT_TRUE(a.commit(1,0));
    ASSERT_TRUE(a.commit(2,0));
    EXPECT_TRUE(a.cancel(1));
    EXPECT_FALSE(a.cancel(1));
    EXPECT_EQ(a.consume(1),-1);
    EXPECT_EQ(a.consume(2),2);
    a.plan({{1,F::IntAlu}}); // same dynamic instruction reselects after cancel
    EXPECT_TRUE(a.commit(1,2));
    EXPECT_EQ(a.consume(1),0);
}
TEST(VectorFixedFU, ExhaustiveFourCandidateMatchingHasMaximumCapacity)
{
    const std::array<F,9> types = {F::IntAlu,F::FpMul,F::IntMul,F::Permute,
                                 F::FpAlu,F::FpConvert,F::Misc,F::FpExp,F::KeepVl};
    for (unsigned pattern = 0; pattern < 6561; ++pattern) {
        std::array<A::Request,4> req{};
        unsigned value = pattern;
        for (unsigned i = 0; i < 4; ++i) {
            req[i] = {i+1U, types[value % types.size()], i % 2};
            value /= types.size();
        }
        // Independent subset oracle: enumerate every legal unit choice and
        // skip choice, rather than reproducing augmenting-path matching.
        const auto maximum = [&](auto&& self, unsigned index, unsigned used) -> unsigned {
            if (index == 4) return 0;
            unsigned best = self(self,index+1,used);
            for (unsigned u = 0; u < 4; ++u)
                if ((vectorFixedFuMask(req[index].fu) & (1U << u)) &&
                    !(used & (1U << u)))
                    best = std::max(best,1+self(self,index+1,used|(1U << u)));
            return best;
        };
        A a;
        a.plan(req,4);
        ASSERT_EQ(a.planned(),maximum(maximum,0,0)) << pattern;
        unsigned used = 0;
        for (const auto& r : req) {
            const int unit = a.unit(r.owner);
            if (unit < 0) continue;
            ASSERT_TRUE(vectorFixedFuMask(r.fu) & (1U << unit));
            ASSERT_FALSE(used & (1U << unit));
            used |= 1U << unit;
        }
    }
}

TEST(VectorFixedFU, BoundedOwnershipAndThreadSelectiveSquash)
{
    A a;
    std::array<A::Request,4> req = {{{1,F::IntAlu,0},{2,F::FpAlu,1},
                                   {3,F::FpMul,0},{4,F::FpAlu,1}}};
    a.plan(req,4);
    for (const auto& r : req) ASSERT_TRUE(a.commit(r.owner,10));
    EXPECT_FALSE(a.commit(1,10));
    EXPECT_EQ(a.eraseIf([](const auto& g) { return g.tid==0; }),2U);
    EXPECT_EQ(a.outstanding(),2U);
    EXPECT_EQ(a.eraseIf([](const auto& g) { return g.tid==0; }),0U);
    EXPECT_EQ(a.consume(1),-1);
    EXPECT_GE(a.consume(2),0);
    EXPECT_GE(a.consume(4),0);
    EXPECT_EQ(a.outstanding(),0U);
}

TEST(VectorFixedFU, ExcludesVariableAndNonComputingTypes)
{
    EXPECT_EQ(vectorFixedFuMask(F::IntDiv),0U);
    EXPECT_EQ(vectorFixedFuMask(F::FpDiv),0U);
    EXPECT_EQ(vectorFixedFuMask(F::FpSqrt),0U);
    EXPECT_EQ(vectorFixedFuMask(F::None),0U);
    EXPECT_EQ(vectorFixedFuMask(F::Permute),1U);
    EXPECT_EQ(vectorFixedFuMask(F::Misc),2U);
    EXPECT_EQ(vectorFixedFuMask(F::FpExp),2U);
}
} // namespace gem5::o3
