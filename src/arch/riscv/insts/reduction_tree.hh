#ifndef __ARCH_RISCV_INSTS_REDUCTION_TREE_HH__
#define __ARCH_RISCV_INSTS_REDUCTION_TREE_HH__
#include <cassert>
#include <utility>
#include <vector>

namespace gem5::RiscvISA
{
struct ReductionSource
{
    bool temporary;
    unsigned index;
};
struct ReductionStage
{
    enum Kind
    {
        Pair, Fold, Final
    } kind;
    ReductionSource lhs, rhs;
    unsigned dest, width;
};
// Pair registers, fold within VLEN, then merge the scalar seed.
// Reusing consumed temporaries is safe through normal register renaming.
inline std::vector<ReductionStage>
reductionTree(unsigned chunks, unsigned elements)
{
    assert(chunks == 1 || chunks == 2 || chunks == 4 || chunks == 8);
    assert(elements >= 1 && (elements & (elements - 1)) == 0);
    std::vector<ReductionStage> stages;
    std::vector<ReductionSource> level;
    for (unsigned i = 0; i < chunks; ++i) level.push_back({false, i});
    unsigned next = 0;
    while (level.size() > 1) {
        std::vector<ReductionSource> parents;
        for (unsigned i = 0; i < level.size(); i += 2) {
            stages.push_back({ReductionStage::Pair, level[i], level[i+1], next, elements});
            parents.push_back({true, next++});
        }
        level = std::move(parents);
    }
    auto root = level.front();
    for (unsigned width = elements / 2; width; width /= 2) {
        const unsigned dest = next++ % 8;
        stages.push_back({ReductionStage::Fold, root, root, dest, width});
        root = {true, dest};
    }
    stages.push_back({ReductionStage::Final, root, root, 0, 1});
    return stages;
}
}
#endif
