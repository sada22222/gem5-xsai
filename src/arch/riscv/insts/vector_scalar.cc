#include "arch/riscv/insts/vector_scalar.hh"

#include <array>
#include <vector>

#include "arch/riscv/insts/vector.hh"
#include "arch/riscv/pcstate.hh"
#include "arch/riscv/regs/vector.hh"
#include "arch/riscv/utility.hh"
#include "cpu/exec_context.hh"

namespace gem5::RiscvISA
{

namespace
{

class ScalarToVectorMicroInst : public RiscvMicroInst
{
    RegId srcRegIdxArr[1];
    RegId destRegIdxArr[1];

  public:
    ScalarToVectorMicroInst(ExtMachInst mi, const RegId &source,
                            const RegId &temporary)
        : RiscvMicroInst(source.is(IntRegClass) ? "i2v" : "f2v", mi,
                         source.is(IntRegClass) ? VectorI2VOp : VectorF2VOp)
    {
        setRegIdxArrays(
            reinterpret_cast<RegIdArrayPtr>(
                &ScalarToVectorMicroInst::srcRegIdxArr),
            reinterpret_cast<RegIdArrayPtr>(
                &ScalarToVectorMicroInst::destRegIdxArr));
        setSrcRegIdx(_numSrcRegs++, source);
        setDestRegIdx(_numDestRegs++, temporary);
        _numTypedDestRegs[VecRegClass] = 1;
        scalarToVectorHelper = true;
        flags[IsVector] = true;
        flags[IsDelayedCommit] = true;
    }

    Fault
    execute(ExecContext *xc, Trace::InstRecord *) const override
    {
        VecRegContainer value;
        value.zero();
        value.as<RegVal>()[0] = xc->getRegOperand(this, 0);
        xc->setRegOperand(this, 0, &value);
        return NoFault;
    }

    std::string
    generateDisassembly(Addr, const loader::SymbolTable *) const override
    {
        return std::string(mnemonic) + " " + registerName(destRegIdx(0)) +
               ", " + registerName(srcRegIdx(0));
    }
};

class PreparedVectorMacroInst : public RiscvMacroInst
{
    StaticInstPtr original;

  public:
    PreparedVectorMacroInst(const StaticInstPtr &data,
                            const std::vector<StaticInstPtr> &helpers,
                            ExtMachInst mi)
        : RiscvMacroInst("vector_scalar_macro", mi, data->opClass()),
          original(data)
    {
        microops = helpers;
        microops.push_back(data);
        flags = data->getFlags();
        flags[IsMacroop] = true;
        flags[IsMicroop] = false;
        flags[IsFirstMicroop] = false;
        flags[IsLastMicroop] = false;
        microops.front()->setFirstMicroop();
        data->setFlag(IsMicroop);
        data->setLastMicroop();
    }

    std::string
    generateDisassembly(Addr pc, const loader::SymbolTable *symbols) const override
    {
        return original->disassemble(pc, symbols);
    }
};

// Fetch/decode/commit inspect VConfOp metadata even for a macro instruction.
class PreparedVectorConfigMacroInst : public VConfOp
{
    StaticInstPtr original;
    std::vector<StaticInstPtr> microops;

  public:
    PreparedVectorConfigMacroInst(const StaticInstPtr &data,
                                  const std::vector<StaticInstPtr> &helpers,
                                  ExtMachInst mi)
        : VConfOp("vector_config_scalar_macro", mi, data->opClass()),
          original(data), microops(helpers)
    {
        const auto *configuration = static_cast<const VConfOp *>(data.get());
        vtypeIsImm = configuration->vtypeIsImm;
        earlyVtype = configuration->earlyVtype;
        microops.push_back(data);
        flags = data->getFlags();
        flags[IsMacroop] = true;
        flags[IsMicroop] = false;
        flags[IsFirstMicroop] = false;
        flags[IsLastMicroop] = false;
        microops.front()->setFirstMicroop();
        data->setFlag(IsMicroop);
        data->setLastMicroop();
    }

    StaticInstPtr fetchMicroop(MicroPC upc) const override
    {
        return microops.at(upc);
    }

    Fault execute(ExecContext *, Trace::InstRecord *) const override
    {
        panic("Execute vector-configuration data micro-op instead of macro");
    }

    std::string
    generateDisassembly(Addr pc, const loader::SymbolTable *symbols) const override
    {
        return original->disassemble(pc, symbols);
    }
};

} // anonymous namespace

StaticInstPtr
prepareVectorScalarSources(const StaticInstPtr &inst)
{
    if (!inst->isVector() && !inst->isVectorConfig())
        return inst;
    const auto *riscv = dynamic_cast<const RiscvStaticInst *>(inst.get());
    assert(riscv);
    std::vector<StaticInstPtr> data;
    RiscvMacroInst *macro = nullptr;
    if (inst->isMacroop()) {
        macro = dynamic_cast<RiscvMacroInst *>(inst.get());
        panic_if(!macro, "Unsupported vector macro-op type");
        for (size_t i = 0; i < macro->numMicroops(); ++i)
            data.push_back(inst->fetchMicroop(i));
    } else {
        data.push_back(inst);
    }

    std::array<RegId, NumVecScalarRegs> sources;
    size_t count = 0;
    std::vector<StaticInstPtr> helpers;
    for (const auto &micro : data) {
        for (int slot = 0; slot < micro->numSrcRegs(); ++slot) {
            const RegId source = micro->srcRegIdx(slot);
            if (!source.is(IntRegClass) && !source.is(FloatRegClass))
                continue;
            size_t index = 0;
            while (index < count && sources[index] != source)
                ++index;
            if (index == count) {
                panic_if(count == sources.size(),
                         "Vector instruction has too many scalar sources");
                sources[count++] = source;
                helpers.push_back(new ScalarToVectorMicroInst(
                    riscv->machInst, source,
                    RegId(VecRegClass, VecScalarReg0 + index)));
            }
            micro->prepareScalarSource(
                slot, RegId(VecRegClass, VecScalarReg0 + index));
        }
    }
    if (helpers.empty())
        return inst;
    if (macro) {
        macro->prependMicroops(helpers);
        return inst;
    }
    if (inst->isVectorConfig()) {
        return new PreparedVectorConfigMacroInst(
            inst, helpers, riscv->machInst);
    }
    return new PreparedVectorMacroInst(inst, helpers, riscv->machInst);
}

} // namespace gem5::RiscvISA
