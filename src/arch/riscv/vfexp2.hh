#ifndef __ARCH_RISCV_VFEXP2_HH__
#define __ARCH_RISCV_VFEXP2_HH__

#include <cstdint>

namespace gem5::RiscvISA
{

enum class Vfexp2Format : uint8_t { Fp16, Bf16, Fp32 };

struct Vfexp2Result
{
    uint32_t bits;
    uint8_t flags;
};

// Evaluate one active XSAI vector lane. The 16-bit formats use the low half.
Vfexp2Result vfexp2(uint32_t input, Vfexp2Format format, uint8_t rm);

} // namespace gem5::RiscvISA

#endif // __ARCH_RISCV_VFEXP2_HH__
