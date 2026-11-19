#include <cassert>
#include <iostream>

#include "arch/riscv/insts/reduction_tree.hh"

using namespace gem5::RiscvISA;
int main()
{
    for (unsigned chunks : {1u, 2u, 4u, 8u}) {
        for (unsigned elems : {2u, 4u, 8u}) {
            const auto stages = reductionTree(chunks, elems);
            unsigned folds = 0;
            for (unsigned n = elems; n > 1; n /= 2) ++folds;
            assert(stages.size() == chunks + folds);
            bool defined[8] = {};
            for (const auto &s : stages) {
                for (auto src : {s.lhs, s.rhs}) {
                    if (src.temporary) assert(defined[src.index]);
                    else assert(src.index < chunks);
                }
                if (s.kind != ReductionStage::Final) {
                    assert(s.dest < 8);
                    defined[s.dest] = true;
                }
            }
            assert(stages.back().kind == ReductionStage::Final);
        }
    }
    const auto m8e32 = reductionTree(8, 4);
    assert(m8e32.size() == 10);
    for (unsigned i = 0; i < 4; ++i) {
        assert(!m8e32[i].lhs.temporary && !m8e32[i].rhs.temporary);
        assert(m8e32[i].lhs.index == 2*i);
        assert(m8e32[i].rhs.index == 2*i+1);
    }
    assert(m8e32[4].lhs.temporary && m8e32[4].lhs.index == 0);
    assert(m8e32[6].lhs.index == 4 && m8e32[6].rhs.index == 5);
    assert(m8e32[7].width == 2 && m8e32[8].width == 1);
    std::cout << "PASS reduction topology: LMUL1/2/4/8, SEW16/32/64\n";
}
