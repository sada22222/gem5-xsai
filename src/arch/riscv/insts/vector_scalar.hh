#ifndef __ARCH_RISCV_INSTS_VECTOR_SCALAR_HH__
#define __ARCH_RISCV_INSTS_VECTOR_SCALAR_HH__

#include "cpu/static_inst.hh"

namespace gem5::RiscvISA
{

// Called once for a new helper-enabled decode-cache entry. Original data
// micro-op types and operand slot indexes are preserved.
StaticInstPtr prepareVectorScalarSources(const StaticInstPtr &inst);

} // namespace gem5::RiscvISA

#endif
