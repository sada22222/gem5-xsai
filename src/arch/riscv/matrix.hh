#ifndef __ARCH_RISCV_MATRIX_HH__
#define __ARCH_RISCV_MATRIX_HH__

#include <cstdint>

#include "arch/riscv/regs/misc.hh"
#include "arch/riscv/regs/renameable_misc.hh"
#include "arch/riscv/types.hh"
#include "cpu/reg_class.hh"

namespace gem5
{

namespace RiscvISA
{

enum class MatrixElemKind : uint8_t
{
    None,
    Int8,
    Fp16,
    Int32,
};

struct MatrixStaticInfo
{
    bool valid = false;
    uint8_t funct7 = 0;
    uint8_t rd = 0;
    bool loadLike = false;
    bool storeLike = false;
    bool needAmuCtrlCandidate = false;

    bool lsuIsA = false;
    bool lsuIsB = false;
    bool lsuIsAcc = false;
    bool lsuTranspose = false;
    uint8_t lsuWidths = 0;
    MatrixElemKind lsuElemKind = MatrixElemKind::None;
    uint8_t lsuAccessSize = 0;
};

namespace matrix_static_info
{

static constexpr uint8_t MatrixOpcode7 = 0x2b;
static constexpr uint8_t SystemOpcode7 = 0x73;
static constexpr uint8_t MatrixSewE8 = 0;
static constexpr uint8_t MatrixSewE16 = 1;
static constexpr uint8_t MatrixSewE32 = 2;

inline bool
lsuEncodingLegal(const MatrixStaticInfo &info)
{
    return (info.rd & 0x18) == 0 &&
           (info.lsuIsAcc ? (info.rd & 4) != 0 : (info.rd & 4) == 0) &&
           info.lsuElemKind != MatrixElemKind::None &&
           (info.lsuIsAcc ? info.lsuWidths == MatrixSewE32 :
            (info.lsuWidths == MatrixSewE8 || info.lsuWidths == MatrixSewE16));
}

inline bool
isMatrixTileCsr(uint16_t csr_idx)
{
    return csr_idx == CSR_MTILEM ||
           csr_idx == CSR_MTILEN ||
           csr_idx == CSR_MTILEK;
}

inline void
setLsu(MatrixStaticInfo &info, bool is_b, bool is_acc)
{
    info.valid = true;
    info.storeLike = info.funct7 & 1;
    info.loadLike = !info.storeLike;
    info.needAmuCtrlCandidate = true;
    info.lsuIsA = !is_b && !is_acc;
    info.lsuIsB = is_b;
    info.lsuIsAcc = is_acc;
    info.lsuTranspose = info.funct7 & 0x20;
    info.lsuWidths = is_acc ? MatrixSewE32 : MatrixSewE8;
    info.lsuElemKind = is_acc ? MatrixElemKind::Int32 : MatrixElemKind::Int8;
    info.lsuAccessSize = is_acc ? 4 : 1;
}

} // namespace matrix_static_info

inline MatrixStaticInfo
matrixStaticInfoFromMachInst(ExtMachInst mach_inst)
{
    using namespace matrix_static_info;

    MatrixStaticInfo info;
    info.funct7 = mach_inst.funct7;
    info.rd = mach_inst.rd;

    const bool is_matrix_opcode = mach_inst.opcode7 == MatrixOpcode7;
    const bool is_csr =
        mach_inst.opcode7 == SystemOpcode7 && mach_inst.funct3 != 0;
    const auto csr_idx = static_cast<uint16_t>(mach_inst.funct12);
    const bool is_matrix_csr = is_csr && isMatrixTileCsr(csr_idx);

    if (is_matrix_csr) {
        info.valid = true;
        return info;
    }

    if (!is_matrix_opcode) {
        return info;
    }

    info.valid = false;
    switch (mach_inst.funct3) {
      case 0x0:
        switch (mach_inst.funct7) {
          case 0x00:
          case 0x08:
          case 0x09:
          case 0x10:
          case 0x11:
          case 0x18:
          case 0x19:
          case 0x21:
          case 0x28:
            info.valid = true;
            break;
          default:
            break;
        }
        break;

      case 0x1:
        switch (mach_inst.funct7) {
          case 0x00: // MLA.
          case 0x20: // MLAT.
          case 0x01: // MSA.
          case 0x21: // MSAT.
            setLsu(info, false, false);
            break;
          case 0x08: // MLB.
          case 0x28: // MLBT.
          case 0x09: // MSB.
          case 0x29: // MSBT.
            setLsu(info, true, false);
            break;
          case 0x10: // MLC.
          case 0x30: // MLCT.
          case 0x11: // MSC.
          case 0x31: // MSCT.
            setLsu(info, false, true);
            break;
          default:
            break;
        }
        break;

      case 0x2:
      case 0x3:
        if (mach_inst.funct7 == 0x00) {
            info.valid = true;
            info.needAmuCtrlCandidate = true;
        }
        break;

      case 0x4:
        if (mach_inst.funct7 == 0x40 ||
            mach_inst.funct7 == 0x48 ||
            mach_inst.funct7 == 0x50) {
            info.valid = true;
            info.needAmuCtrlCandidate = mach_inst.funct7 == 0x48;
        }
        break;

      default:
        break;
    }

    return info;
}

inline const auto MatrixRenamedTileMReg =
    RegId(RMiscRegClass, rmisc_reg::_MtilemIdx);
inline const auto MatrixRenamedTileNReg =
    RegId(RMiscRegClass, rmisc_reg::_MtilenIdx);
inline const auto MatrixRenamedTileKReg =
    RegId(RMiscRegClass, rmisc_reg::_MtilekIdx);

} // namespace RiscvISA
} // namespace gem5

#endif // __ARCH_RISCV_MATRIX_HH__
