/*
 * Copyright (c) 2012 Google
 * Copyright (c) The University of Virginia
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "arch/riscv/decoder.hh"

#include <unordered_map>

#include "arch/riscv/insts/vector_scalar.hh"
#include "arch/riscv/isa.hh"
#include "arch/riscv/types.hh"
#include "base/bitfield.hh"
#include "debug/Decode.hh"

namespace gem5
{

namespace RiscvISA
{

GenericISA::BasicDecodeCache<Decoder, ExtMachInst> Decoder::defaultCache;

Decoder::Decoder(const RiscvDecoderParams &p)
    : InstDecoder(p, &machInst),
      vectorReductionTree(p.vectorReductionTree),
      vectorVidPrefix(p.vectorVidPrefix),
      vectorReductionOldVdControl(p.vectorReductionOldVdControl),
      enableVfexp2(p.enableVfexp2),
      vectorFloatMAClass(p.vectorFloatMAClass),
      vlenbReadOverlap(p.vlenbReadOverlap),
      vectorScalarHelpers(p.vectorScalarHelpers),
      vectorKeepVlVf(p.vectorKeepVlVf)
#if GEM5_ENABLE_MATRIX
    , isa(static_cast<const ISA *>(p.isa))
#endif
{
    reset();
}

void Decoder::reset()
{
    machInst = 0;
    emi = 0;
    instDone = false;
    outOfBytes = true;
}

void
Decoder::moreBytes(const PCStateBase &pc, Addr fetchPC)
{
    // Get the instruction from machInst buffer
    auto inst = letoh(machInst);

    DPRINTF(Decode, "Requesting bytes 0x%08x from address %#x\n", inst,
        fetchPC);

    // We assume fetchPC is always the actual instruction address,
    // so we can directly work with the instruction
    emi.instBits = inst;

    // For compressed instruction, we only need the lower 16 bits
    if (compressed(inst)) {
        constexpr size_t mid_bit = sizeof(machInst) * 4 - 1; // 15 for 32-bit machInst
        emi.instBits = bits(inst, mid_bit, 0);
    }

    // For any instruction (compressed or not), we've received enough data
    instDone = true;    // decoder->instReady() is always true

    // For 32-bit instructions, we still need all 4 bytes
    // For 16-bit instructions, we already have enough bytes
    outOfBytes = !compressed(emi); // not used !!!
}

StaticInstPtr
Decoder::decode(ExtMachInst mach_inst, Addr addr)
{
    DPRINTF(Decode, "Decoding instruction 0x%08x at address %#x\n",
            mach_inst.instBits, addr);

    StaticInstPtr si = defaultCache.decode(this, mach_inst, addr);
    if (mach_inst.vectorScalarHelpers &&
        (si->isVector() || si->isVectorConfig())) {
        // The underlying decode cache is shared by all decoders. Keep the
        // transformed macro paired with its original cache entry as well.
        static std::unordered_map<const StaticInst *, StaticInstPtr> prepared;
        auto found = prepared.find(si.get());
        if (found == prepared.end()) {
            const auto transformed = prepareVectorScalarSources(si);
            found = prepared.emplace(si.get(), transformed).first;
        }
        si = found->second;
    }

    DPRINTF(Decode, "Decode: Decoded %s instruction: %#x\n",
            si->getName(), mach_inst);
    return si;
}

StaticInstPtr
Decoder::decode(PCStateBase &_next_pc)
{
    if (!instDone)
        return nullptr;
    instDone = false;

    auto &next_pc = _next_pc.as<PCState>();

    if (compressed(emi)) {
        next_pc.npc(next_pc.instAddr() + sizeof(machInst) / 2);
        next_pc.compressed(true);
    } else {
        next_pc.npc(next_pc.instAddr() + sizeof(machInst));
        next_pc.compressed(false);
    }

#if GEM5_ENABLE_MATRIX
    // Include the ISA capability in the shared decode-cache key.
    emi.matrixEnabled = isa && isa->isMatrixEnabled();
#endif
    emi.vtype8 = this->machVtype & 0xff;
    emi.vill = this->machVtype.vill;
    emi.vectorReductionTree = vectorReductionTree;
    emi.vectorVidPrefix = vectorVidPrefix;
    emi.vectorReductionOldVdControl = vectorReductionOldVdControl;
    emi.enableVfexp2 = enableVfexp2;
    emi.vectorFloatMAClass = vectorFloatMAClass;
    emi.vlenbReadOverlap = vlenbReadOverlap;
    emi.vectorScalarHelpers = vectorScalarHelpers;
    emi.vectorKeepVlVf = vectorKeepVlVf;
    StaticInstPtr inst = decode(emi, next_pc.instAddr());
    if (inst->isVectorConfig()) {
        auto vset = static_cast<VConfOp*>(inst.get());
        if (vset->vtypeIsImm) {
            this->setVtype(vset->earlyVtype);
        }
        else {
            this->clearVtype();
        }
    }

    return inst;
}

void
Decoder::setPCStateWithInstDesc(const bool &compressed, PCStateBase &_next_pc)
{
    auto &next_pc = _next_pc.as<PCState>();
    if (compressed) {
        next_pc.npc(next_pc.instAddr() + sizeof(machInst) / 2);
        next_pc.compressed(true);
    } else {
        next_pc.npc(next_pc.instAddr() + sizeof(machInst));
        next_pc.compressed(false);
    }
}

void
Decoder::setVtype(VTYPE vtype) {
    vtypeReady = true;
    this->machVtype = vtype;
}

void
Decoder::clearVtype() {
    vtypeReady = false;
}

bool
Decoder::stall() {
    return !vtypeReady;
}

} // namespace RiscvISA
} // namespace gem5
