#ifndef __ARCH_RISCV_OLD_VD_ELIM_HH__
#define __ARCH_RISCV_OLD_VD_ELIM_HH__

#include <cstdint>
#include <string>

#include "enums/OpClass.hh"

namespace gem5
{

namespace RiscvISA
{

enum class OldVdOpClassBucket : uint8_t
{
    VectorIntegerArith,
    VectorFloatArith,
    VectorUnitStrideLoad,
    OtherVectorMemory,
    Other,
};

enum class OldVdElimStage : uint8_t
{
    Rename,
    IssueQueue,
    Dispatch,
};

inline OldVdOpClassBucket
classifyOldVdOpClass(enums::OpClass op_class)
{
    if (op_class == enums::VectorIntegerArith) {
        return OldVdOpClassBucket::VectorIntegerArith;
    }
    if (op_class == enums::VectorFloatArith ||
        op_class == enums::VectorFloatMA) {
        return OldVdOpClassBucket::VectorFloatArith;
    }
    if (op_class == enums::VectorUnitStrideLoad) {
        return OldVdOpClassBucket::VectorUnitStrideLoad;
    }

    switch (op_class) {
      case enums::VectorSegUnitStrideLoad:
      case enums::VectorUnitStrideMaskLoad:
      case enums::VectorSegUnitStrideMaskLoad:
      case enums::VectorStridedLoad:
      case enums::VectorSegStridedLoad:
      case enums::VectorIndexedLoad:
      case enums::VectorSegIndexedLoad:
      case enums::VectorUnitStrideFaultOnlyFirstLoad:
      case enums::VectorWholeRegisterLoad:
      case enums::VectorUnitStrideStore:
      case enums::VectorSegUnitStrideStore:
      case enums::VectorUnitStrideMaskStore:
      case enums::VectorStridedStore:
      case enums::VectorIndexedStore:
      case enums::VectorWholeRegisterStore:
        return OldVdOpClassBucket::OtherVectorMemory;
      default:
        return OldVdOpClassBucket::Other;
    }
}

inline bool
oldVdElimModeAllows(const std::string &mode, OldVdElimStage stage,
                    enums::OpClass op_class)
{
    if (mode == "all") {
        return true;
    }
    if (mode == "load-dispatch-only") {
        // MemIQ has no late VL-summary elimination. Only the dispatch-to-IQ
        // handoff may remove a unit-stride load's old destination source.
        // Keep the established early/late behavior for other instructions.
        return classifyOldVdOpClass(op_class) !=
                   OldVdOpClassBucket::VectorUnitStrideLoad ||
               stage == OldVdElimStage::Dispatch;
    }
    if (mode == "rename-only") {
        return stage == OldVdElimStage::Rename;
    }
    if (mode == "iq-late-only") {
        return stage == OldVdElimStage::IssueQueue;
    }
    if (mode == "arithmetic-only") {
        return classifyOldVdOpClass(op_class) ==
               OldVdOpClassBucket::VectorIntegerArith ||
               classifyOldVdOpClass(op_class) ==
               OldVdOpClassBucket::VectorFloatArith;
    }
    if (mode == "unit-stride-load-only") {
        return classifyOldVdOpClass(op_class) ==
               OldVdOpClassBucket::VectorUnitStrideLoad;
    }
    return false;
}

struct OldVdElimInfo
{
    bool allowElim = false;
    bool vstartIsZero = false;
    bool dependOldVd = false;
    bool writePartVd = false;
    bool vm = false;
    bool vma = false;
    bool vta = false;
    bool vlNonZero = false;
    bool vlIsVlmax = false;
};

inline bool
canIgnoreOldVd(const OldVdElimInfo &info)
{
    if (!info.allowElim || !info.vstartIsZero ||
        !info.vlNonZero || info.dependOldVd ||
        info.writePartVd) {
        return false;
    }

    const bool vmOrVma = info.vm || info.vma;
    const bool ignoreWhole = vmOrVma && info.vta;
    const bool ignoreTail = info.vlIsVlmax && vmOrVma;

    return ignoreWhole || ignoreTail;
}

} // namespace RiscvISA
} // namespace gem5

#endif // __ARCH_RISCV_OLD_VD_ELIM_HH__
