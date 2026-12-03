#include "cpu/o3/issue_queue.hh"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <limits>
#include <queue>
#include <stack>
#include <string>
#include <vector>

#include "arch/riscv/insts/vector.hh"
#include "base/logging.hh"
#include "base/stats/group.hh"
#include "base/stats/info.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "config/gem5_enable_matrix.hh"
#include "cpu/func_unit.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dip.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/iew.hh"
#include "cpu/o3/inst_queue.hh"
#include "cpu/o3/issue_queue_dep_graph.hh"
#include "cpu/reg_class.hh"
#include "debug/Counters.hh"
#include "debug/Dispatch.hh"
#include "debug/EgDiff.hh"
#include "debug/Schedule.hh"
#include "debug/VectorFixedTiming.hh"
#include "debug/VectorOldVd.hh"
#include "enums/OpClass.hh"
#include "params/BaseO3CPU.hh"
#include "sim/eventq.hh"
#include "sim/sim_object.hh"

#define POPINST(x)                        \
    do {                                  \
        assert(instNum != 0);             \
        assert((*instNumClassify[x->opClass()]) != 0); \
        (*instNumClassify[x->opClass()])--;            \
        if (xsaiVectorFirstUnit >= 0)     \
            updateXsaiPortEntries((x), false); \
        instNum--;                        \
        assert(threadEntries[x->threadNumber] != 0);   \
        threadEntries[x->threadNumber]--;              \
        selector->deallocate(x);          \
    } while (0)

#define READYQ_PUSH(x)                                                                    \
    do {                                                                                  \
        (x)->setInReadyQ();                                                               \
        auto& readyQ = readyQclassify[(x)->opClass()];                                    \
        auto it = std::lower_bound(readyQ->begin(), readyQ->end(), (x), select_policy()); \
        readyQ->insert(it, (x));                                                          \
    } while (0)

// must be consistent with FUScheduler.py
// rfTypePortId = regfile typeid + portid
#define MAXVAL_TYPEPORTID (1 << (2 + 4))  // [5:4] is typeid, [3:0] is portid
#define RF_GET_PRIORITY(x) ((x)&0b11)
#define RF_GET_TYPEPORTID(x) (((x) >> 2) & 0b111111)
#define RF_GET_PORTID(x) (((x) >> 2) & 0b1111)
#define RF_GET_TYPEID(x) (((x) >> 6) & 0b11)
#define RF_GET_RDWR(x) (((x) >> 8) & 0b1)

#define RF_MAKE_TYPEPORTID(t, p) (((t) << 4) | (p))

#define RF_INTID 0
#define RF_FPID 1
#if GEM5_ENABLE_MATRIX
#define RF_RMISCID 2
#endif

namespace gem5
{

namespace o3
{

namespace
{

struct FdivFormat
{
    unsigned width;
    unsigned exponentBits;
    unsigned fractionBits;
    int exponentBias;
    int minNormalExponent;
    uint32_t normalLatency;
};

struct FdivLatency
{
    uint32_t cycles;
    const char* latencyClass;
};

constexpr FdivFormat FdivF64 = {64, 11, 52, 1023, -1022, 12};
constexpr FdivFormat FdivF32 = {32, 8, 23, 127, -126, 7};
constexpr FdivFormat FdivF16 = {16, 5, 10, 15, -14, 5};
constexpr uint32_t FdivFastLatency = 4;

const FdivFormat*
fdivFormat(unsigned width)
{
    switch (width) {
      case 64:
        return &FdivF64;
      case 32:
        return &FdivF32;
      case 16:
        return &FdivF16;
      default:
        return nullptr;
    }
}

uint64_t
lowBitsMask(unsigned width)
{
    return width == 64 ? ~uint64_t{0} : (uint64_t{1} << width) - 1;
}

bool
isNanBoxed(uint64_t value, const FdivFormat& format)
{
    if (format.width == 64) {
        return true;
    }
    const uint64_t upperMask = ~lowBitsMask(format.width);
    return (value & upperMask) == upperMask;
}

struct NormalizedFdivOperand
{
    int exponent;
    uint64_t significand;
};

NormalizedFdivOperand
normalizeFdivOperand(uint64_t exponent, uint64_t fraction,
                     const FdivFormat& format)
{
    if (exponent != 0) {
        return {
            static_cast<int>(exponent) - format.exponentBias,
            (uint64_t{1} << format.fractionBits) | fraction
        };
    }

    assert(fraction != 0);
    const unsigned leadingBit = 63 - __builtin_clzll(fraction);
    const unsigned shift = format.fractionBits - leadingBit;
    return {
        format.minNormalExponent - static_cast<int>(shift),
        fraction << shift
    };
}

FdivLatency
classifyFdivLatency(uint64_t rawOpa, uint64_t rawOpb,
                    const FdivFormat& format)
{
    const uint64_t valueMask = lowBitsMask(format.width);
    const uint64_t exponentMask = lowBitsMask(format.exponentBits);
    const uint64_t fractionMask = lowBitsMask(format.fractionBits);
    const uint64_t opa = rawOpa & valueMask;
    const uint64_t opb = rawOpb & valueMask;
    const uint64_t opaExp = (opa >> format.fractionBits) & exponentMask;
    const uint64_t opbExp = (opb >> format.fractionBits) & exponentMask;
    const uint64_t opaFrac = opa & fractionMask;
    const uint64_t opbFrac = opb & fractionMask;
    const bool opaBoxed = isNanBoxed(rawOpa, format);
    const bool opbBoxed = isNanBoxed(rawOpb, format);

    const bool opaZero = opaBoxed && opaExp == 0 && opaFrac == 0;
    const bool opbZero = opbBoxed && opbExp == 0 && opbFrac == 0;
    const bool opaInf = opaBoxed && opaExp == exponentMask && opaFrac == 0;
    const bool opbInf = opbBoxed && opbExp == exponentMask && opbFrac == 0;
    const bool opaNan = !opaBoxed ||
                        (opaExp == exponentMask && opaFrac != 0);
    const bool opbNan = !opbBoxed ||
                        (opbExp == exponentMask && opbFrac != 0);
    const bool invalid = (opaInf && opbInf) || (opaZero && opbZero);
    const bool earlyFinish = opaNan || opbNan || invalid ||
                             opaInf || opbZero || opaZero || opbInf;

    // The RTL bypasses the iterative path for special results and for a
    // finite normal divisor whose fraction is zero.
    if (earlyFinish || opbFrac == 0) {
        return {FdivFastLatency, "fast"};
    }

    const bool inputSubnormal = opaExp == 0 || opbExp == 0;
    const auto normalizedOpa =
        normalizeFdivOperand(opaExp, opaFrac, format);
    const auto normalizedOpb =
        normalizeFdivOperand(opbExp, opbFrac, format);
    int quotientExponent = normalizedOpa.exponent - normalizedOpb.exponent;
    if (normalizedOpa.significand < normalizedOpb.significand) {
        --quotientExponent;
    }
    const bool resultSubnormal =
        quotientExponent < format.minNormalExponent;

    const uint32_t latency = format.normalLatency + inputSubnormal +
                             resultSubnormal;
    const char* latencyClass =
        inputSubnormal && resultSubnormal ? "input+result-subnormal" :
        inputSubnormal ? "input-subnormal" :
        resultSubnormal ? "result-subnormal" : "normal";
    return {latency, latencyClass};
}

} // anonymous namespace

IssueQue::OldVdIgnoreResult
IssueQue::tryIgnoreVectorOldVd(const DynInstPtr &inst, bool at_admission)
{
    OldVdIgnoreResult result;

    if (!cpu || !cpu->enableVectorOldVdElim ||
        inst->isSquashed() || inst->isIssued()) {
        return result;
    }

    auto *vec_inst =
        dynamic_cast<const RiscvISA::VectorMicroInst *>(inst->staticInst.get());
    if (!vec_inst || vec_inst->oldDstIdx < 0 || vec_inst->vlsrcIdx < 0 ||
        vec_inst->oldDstIdx >= inst->numSrcRegs() ||
        vec_inst->vlsrcIdx >= inst->numSrcRegs()) {
        return result;
    }

    const bool dispatch_load = at_admission &&
        cpu->vectorOldVdElimMode == "load-dispatch-only" &&
        inst->opClass() == enums::VectorUnitStrideLoad;
    const auto stage = dispatch_load ? RiscvISA::OldVdElimStage::Dispatch :
                                      RiscvISA::OldVdElimStage::IssueQueue;
    if (!RiscvISA::oldVdElimModeAllows(
            cpu->vectorOldVdElimMode, stage, inst->opClass())) {
        return result;
    }

    auto vl_reg = inst->renamedSrcIdx(vec_inst->vlsrcIdx);
    auto old_vd_reg = inst->renamedSrcIdx(vec_inst->oldDstIdx);
    if (vl_reg->is(InvalidRegClass) || old_vd_reg->is(InvalidRegClass)) {
        return result;
    }
    if (!cpu->hasVlSummary(vl_reg)) {
        if (dispatch_load) {
            DPRINTF(VectorOldVd,
                    "decision stage=dispatch sn=%llu pc=%#x "
                    "uop=%u ignore=0 vl_summary=0 vl_p=%u old_p=%u "
                    "old_ready=%d\n",
                    inst->seqNum, inst->pcState().instAddr(),
                    inst->pcState().microPC(), vl_reg->flatIndex(),
                    old_vd_reg->flatIndex(),
                    inst->readySrcIdx(vec_inst->oldDstIdx));
        }
        return result;
    }

    const bool vl_is_nonzero = cpu->vlIsNonZero(vl_reg);
    const bool vl_is_vlmax = cpu->vlIsVlmax(vl_reg);
    const bool ignore = vec_inst->canIgnoreOldVd(
        vl_is_nonzero, vl_is_vlmax, inst->vectorVstartIsZero());
    DPRINTF(VectorOldVd,
            "decision stage=%s sn=%llu pc=%#x ignore=%d vstart_zero=%d "
            "vl_nonzero=%d vlmax=%d old_ready=%d\n",
            dispatch_load ? "dispatch" : "iq",
            inst->seqNum, inst->pcState().instAddr(), ignore,
            inst->vectorVstartIsZero(), vl_is_nonzero, vl_is_vlmax,
            inst->readySrcIdx(vec_inst->oldDstIdx));
    if (!ignore) {
        return result;
    }

    // The IQ owns the physical-register dependency edges.  Remove every
    // matching old_vd edge before changing the source's ready/identity state;
    // otherwise a later loadCancel/replay can reach an already-issued
    // consumer through a stale edge.
    const auto removed = removeDependencyEdges(
        old_vd_reg, vec_inst->oldDstIdx, inst);
    const bool old_vd_ready = inst->readySrcIdx(vec_inst->oldDstIdx);
    result.oldVdWasUnready = !old_vd_ready;
    result.oldVdWasLastSrc =
        result.oldVdWasUnready &&
        (inst->getNumSrcRegReady() + 1 == inst->numSrcRegs());

    if (!old_vd_ready) {
        inst->markSrcRegReady(vec_inst->oldDstIdx);
    }
    inst->renameSrcReg(vec_inst->oldDstIdx,
        VirtRegId(UnifiedRenameMap::getInvalid()));

    DPRINTF(Schedule,
            "[sn:%llu] ignore old_vd src%d in issue queue when "
            "vl_nonzero=%d vl_is_vlmax=%d.\n",
            inst->seqNum, vec_inst->oldDstIdx,
            vl_is_nonzero, vl_is_vlmax);
    DPRINTF(Schedule,
            "[sn:%llu] removed %u old_vd dependency edge(s).\n",
            inst->seqNum, static_cast<unsigned>(removed));

    inst->eliminateVectorOldVd(vec_inst->oldDstIdx);
    result.ignored = true;
    result.opClass = inst->opClass();
    return result;
}

IssuePort::IssuePort(const IssuePortParams& params) : SimObject(params), rp(params.rp), fu(params.fu)
{
    for (auto it0 : params.fu) {
        for (auto it1 : it0->opDescList) {
            opbits.set(it1->opClass);
        }
    }
}

ReadyQue::iterator
BaseSelector::select(ReadyQue::iterator begin, int portid)
{
    // return the oldest
    return begin;
}

void
PAgeSelector::setparent(Scheduler* scheduler, IssueQue* iq)
{
    BaseSelector::setparent(scheduler, iq);

    panic_if(iq->iqsize % numInstperGroup != 0,
             "POldSelector: IssueQue size % numInstperGroup != 0, "
             "size: %d, numInstperGroup: %d\n",
             iq->iqsize, numInstperGroup);
    iqselectQ = &iq->selectQ;
    for (int i = 0; i < iq->iqsize; i++) {
        freelist.push_back(i);
    }
}

void
PAgeSelector::allocate(const DynInstPtr& inst)
{
    assert(!freelist.empty());
    inst->iqtag = freelist.front();
    freelist.pop_front();
}

void
PAgeSelector::deallocate(const DynInstPtr& inst)
{
    assert(inst->iqtag >= 0 && inst->iqtag < (int)freelist.size());
    freelist.push_back(inst->iqtag);
    inst->iqtag = -1;  // reset
}

ReadyQue::iterator
PAgeSelector::select(ReadyQue::iterator begin, int portid)
{
    if (iqselectQ->empty()) {
        // first one is oldest
        return begin;
    } else {
        // TODO: speed the searching up
        for (auto it = begin; it != end; it++) {
            auto& inst = *it;

            bool no_group_conflict = true;
            for (auto sit = iqselectQ->begin(); sit != iqselectQ->end(); sit++) {
                // check group conflict
                if ((inst->iqtag % numInstperGroup) == (sit->second->iqtag % numInstperGroup)) {
                    no_group_conflict = false;
                    break;
                }
            }

            if (no_group_conflict) {
                return it;
            }
        }
        return end;
    }
}

bool
IssueQue::select_policy::operator()(const DynInstPtr& a, const DynInstPtr& b) const
{
    if (a->ageCtr != b->ageCtr) {
        return a->ageCtr < b->ageCtr;
    }
    return a->seqNum < b->seqNum;
}

void
IssueQue::IssueStream::push(const DynInstPtr& inst)
{
    assert(size < 8);
    attempts[size] = inst->fpWakeAttempt;
    insts[size++] = inst;
}

DynInstPtr
IssueQue::IssueStream::pop()
{
    assert(size > 0);
    --size;
    auto inst = std::move(insts[size]);
    if (inst && inst->fpWakeAttempt != attempts[size])
        return nullptr;
    return inst;
}

IssueQue::IssueQueStats::IssueQueStats(statistics::Group* parent, IssueQue* que, std::string name)
    : Group(parent, name.c_str()),
      ADD_STAT(retryMem, statistics::units::Count::get(), "count of load/store retry"),
      ADD_STAT(canceledInst, statistics::units::Count::get(), "count of canceled insts"),
      ADD_STAT(loadmiss, statistics::units::Count::get(), "count of load miss"),
      ADD_STAT(arbFailed, statistics::units::Count::get(), "count of arbitration failed"),
      ADD_STAT(tagRefillBlock, statistics::units::Count::get(), "count of blocked due to tag refill"),
      ADD_STAT(issueOccupy, statistics::units::Count::get(), "count of replayQ blocked"),
      ADD_STAT(lateLoadCancel, statistics::units::Count::get(),
               "late load-cancel recoveries found during issue selection"),
      ADD_STAT(insertDist, statistics::units::Count::get(), "distruibution of insert"),
      ADD_STAT(issueDist, statistics::units::Count::get(), "distruibution of issue"),
      ADD_STAT(portissued, statistics::units::Count::get(), "count each port issues"),
      ADD_STAT(portBusy, statistics::units::Count::get(), "count each port busy cycles"),
      ADD_STAT(avgInsts, statistics::units::Count::get(), "average insts"),
      ADD_STAT(instsNum, statistics::units::Count::get(), "insts per thread"),
      ADD_STAT(vecOldVdIgnores, statistics::units::Count::get(),
               "Number of vector old_vd operands ignored in issue queue"),
      ADD_STAT(vecOldVdUnreadyIgnores, statistics::units::Count::get(),
               "Number of unready vector old_vd operands ignored in issue queue"),
      ADD_STAT(vecOldVdLastSrcIgnores, statistics::units::Count::get(),
               "Number of vector old_vd operands that were the last unready "
               "source ignored in issue queue"),
      ADD_STAT(vecOldVdVectorIntegerArithIgnores,
               statistics::units::Count::get(),
               "Number of vector integer arithmetic old_vd operands ignored "
               "in issue queue"),
      ADD_STAT(vecOldVdVectorFloatArithIgnores, statistics::units::Count::get(),
               "Number of floating-point arithmetic old_vd operands ignored"),
      ADD_STAT(vecOldVdVectorUnitStrideLoadIgnores,
               statistics::units::Count::get(),
               "Number of vector unit-stride load old_vd operands ignored "
               "in issue queue"),
      ADD_STAT(vecOldVdOtherVectorMemoryIgnores,
               statistics::units::Count::get(),
               "Number of other vector memory old_vd operands ignored in "
               "issue queue"),
      ADD_STAT(vecOldVdOtherOpClassIgnores, statistics::units::Count::get(),
               "Number of other-opclass old_vd operands ignored in issue "
               "queue"),
      ADD_STAT(vectorFixedIssueDelayedInsts, statistics::units::Count::get(),
               "Vector instructions charged a fixed first-ready delay"),
      ADD_STAT(vectorFixedIssueDelayedLoads, statistics::units::Count::get(),
               "Vector loads charged a fixed first-ready delay"),
      ADD_STAT(vectorFixedIssueDelayedStores, statistics::units::Count::get(),
               "Vector stores charged a fixed first-ready delay"),
      ADD_STAT(vectorFixedIssueDelayedScalarFP, statistics::units::Count::get(),
               "Vector arithmetic micro-ops charged scalar FP preparation"),
      ADD_STAT(vectorFixedIssueDelayCycles, statistics::units::Cycle::get(),
               "Sum of configured first-ready delays, not exposed stall cycles"),
      ADD_STAT(vectorFixedIssueSquashedInsts, statistics::units::Count::get(),
               "Pending fixed issue delays removed by squash"),
      ADD_STAT(vectorFixedIssueQueueOccupancy, statistics::units::Count::get(),
               "Sum of pending fixed issue delay entries per IQ tick")
{
    insertDist.init(que->inports + 1).flags(statistics::nozero);
    issueDist.init(que->outports + 1).flags(statistics::nozero);
    portissued.init(que->outports).flags(statistics::nozero);
    portBusy.init(que->outports).flags(statistics::nozero);
    retryMem.flags(statistics::nozero);
    canceledInst.flags(statistics::nozero);
    loadmiss.flags(statistics::nozero);
    arbFailed.flags(statistics::nozero);
    issueOccupy.flags(statistics::nozero);
    instsNum.flags(statistics::nozero);
}

IssueQue::IssueQue(const IssueQueParams& params)
    : SimObject(params),
      inports(params.inports),
      outports(params.oports.size()),
      iqsize(params.size),
      scheduleToExecDelay(params.scheduleToExecDelay),
      deferNewEnqueueSelection(params.deferNewEnqueueSelection),
      iqname(params.name),
      xsaiVectorFirstUnit(params.xsaiVectorFirstUnit),
      vectorSplitUnits(params.vectorSplitUnits),
      nextVectorLoadSplitUnit(0),
      nextVectorStoreSplitUnit(0),
      inflightIssues(scheduleToExecDelay, 0),
      vectorLoadSplitStates(params.vectorSplitUnits),
      vectorStoreSplitStates(params.vectorSplitUnits),
      vectorReadyQEvent([this]() { processVectorReadyQ(); },
                        csprintf("%s.vectorReadyQEvent", params.name)),
      vectorFixedIssueEvent([this]() { processFixedVectorIssueQ(); },
                            csprintf("%s.vectorFixedIssueEvent", params.name)),
      selector(params.sel)
{
    panic_if(vectorSplitUnits == 0,
             "%s: vectorSplitUnits must be greater than 0\n", iqname);
    if (xsaiVectorFirstUnit >= 0) {
        const bool fixed_bank = (xsaiVectorFirstUnit == 0 ||
                                 xsaiVectorFirstUnit == 2) && outports == 2;
        const bool divide_bank = xsaiVectorFirstUnit == 4 && outports == 1;
        panic_if(!fixed_bank && !divide_bank,
                 "%s: invalid XSAI vector output connection", iqname);
    }
    smtIQWatermark = params.smtIQWatermark;

    if (deferNewEnqueueSelection || xsaiVectorFirstUnit >= 0) {
        deferredSelections.reserve(inports + outports);
    }

    toIssue = inflightIssues.getWire(0);
    toFu = inflightIssues.getWire(-scheduleToExecDelay);
    if (outports > 8) {
        panic("%s: outports > 8 is not supported\n", iqname);
    }

    portBusy.resize(outports, 0);

    intRdRfTPI.resize(outports);
    fpRdRfTPI.resize(outports);
#if GEM5_ENABLE_MATRIX
    rMiscRdRfTPI.resize(outports);
#endif
    intWrRfTPI.resize(outports);
#if GEM5_ENABLE_MATRIX
    rMiscWrRfTPI.resize(outports);
#endif

    readyQs.resize(outports, nullptr);

    readyQclassify.resize(Num_OpClasses, nullptr);
    instNumClassify.resize(enums::Num_OpClass, nullptr);
    opPipelined.resize(Num_OpClasses, false);

    std::unordered_map<std::bitset<Num_OpClasses>, std::pair<ReadyQue*, uint8_t*>> readyQmap;
    for (int i = 0; i < outports; i++) {
        auto oport = params.oports[i];

        int wr_pri = -1;
        for (auto rfp : oport->rp) {
            int rf_type = RF_GET_TYPEID(rfp);
            int rf_portPri = RF_GET_PRIORITY(rfp);
            int is_wr = RF_GET_RDWR(rfp);
            int rf_typeportid = RF_GET_TYPEPORTID(rfp);

            assert(rf_portPri < (1 << 2));     // 2 bits for priority
            assert(rf_typeportid < (1 << 6));  // 6 bits for typeportid

            auto rf_typeportid_pair = std::make_pair(rf_typeportid, rf_portPri);

            if (is_wr) {
                if (rf_type == RF_INTID) {
                    intWrRfTPI[i].push_back(rf_typeportid_pair);
#if GEM5_ENABLE_MATRIX
                } else if (rf_type == RF_RMISCID) {
                    rMiscWrRfTPI[i].push_back(rf_typeportid_pair);
#endif
                } else {
                    panic("%s: Unknown write RF type %d\n", iqname, rf_type);
                }
                if (rf_portPri > 1) {
                    panic("Num of write arbitration RF port greater than 2 are not supported \n");
                }

                wr_pri = rf_portPri;
            } else {
                if (rf_type == RF_INTID) {
                    intRdRfTPI[i].push_back(rf_typeportid_pair);
                } else if (rf_type == RF_FPID) {
                    fpRdRfTPI[i].push_back(rf_typeportid_pair);
#if GEM5_ENABLE_MATRIX
                } else if (rf_type == RF_RMISCID) {
                    rMiscRdRfTPI[i].push_back(rf_typeportid_pair);
#endif
                } else {
                    panic("%s: Unknown RF type %d\n", iqname, rf_type);
                }
            }

            if (wr_pri != -1 && wr_pri != rf_portPri) {
                // if has write RF, all read RF must have the same priority
                panic("%s: Found write RF priority with different other's priority\n", iqname);
            }
        }

        // safety check for outports
        for (int j = i + 1; j < outports; j++) {
            if ((oport->opbits != params.oports[j]->opbits) && (oport->opbits & params.oports[j]->opbits).any()) {
                panic("%s: Found the same opClass in different FU, portid: %d and %d\n", iqname, i, j);
            }
        }
        fuDescs.insert(fuDescs.begin(), oport->fu.begin(), oport->fu.end());
        portFuDescs.push_back(oport->opbits);

        auto it = readyQmap.find(oport->opbits);
        ReadyQue* readyQ = nullptr;
        uint8_t* counter = nullptr;
        if (it == readyQmap.end()) {
            // create a new ReadyQue
            readyQ = new ReadyQue;
            counter = new uint8_t(0);
            readyQmap[oport->opbits] = std::make_pair(readyQ, counter);
        } else {
            // use the existing one
            readyQ = it->second.first;
            counter = it->second.second;
        }
        readyQs[i] = readyQ;

        bool storePipeAcc = false, loadPipeAcc = false;
        for (auto fu : oport->fu) {
            for (auto op : fu->opDescList) {
                readyQclassify[op->opClass] = readyQ;
                instNumClassify[op->opClass] = counter;
                opPipelined[op->opClass] = op->pipelined;

                if (op->opClass >= MemReadOp && op->opClass <= VectorWholeRegisterLoadOp) {
                    loadPipeAcc = true;
                }
                if (op->opClass >= MemWriteOp && op->opClass <= VectorWholeRegisterStoreOp) {
                    storePipeAcc = true;
                }
            }
        }

        if (loadPipeAcc)
            numLoadPipe++;
        if (storePipeAcc)
            numStorePipe++;
    }

    //Init InstsCounter
    instsCounter = new InstsCounter();
}

void
IssueQue::setCPU(CPU* cpu)
{
    this->cpu = cpu;
    const auto& params =
        dynamic_cast<const BaseO3CPUParams&>(cpu->params());
    vectorAddressPrepareDelay = params.vectorAddressPrepareDelay;
    vectorLoadIssueDelay = params.vectorLoadIssueDelay;
    vectorStoreIssueDelay = params.vectorStoreIssueDelay;
    vectorScalarPrepareDelay = params.vectorScalarPrepareDelay;
    _name = cpu->name() + ".scheduler." + getName();
    iqstats = new IssueQueStats(cpu, this, "scheduler." + this->getName());
    iqstats->instsNum.init(cpu->numThreads);

    smtIQPolicy = scheduler->smtIQPolicy;
    numThreads = cpu->numThreads;
    for (int t = 0; t < MaxThreads; ++t) {
        threadEntries[t] = 0;
    }

    if (smtIQWatermark < 0) {
        warn("%s: negative SMT IQ watermark %d; using Dynamic sharing",
             iqname, smtIQWatermark);
        smtIQPolicy = SMTQueuePolicy::Dynamic;
    } else if (static_cast<uint64_t>(numThreads) *
                   static_cast<uint64_t>(smtIQWatermark) >
               static_cast<uint64_t>(iqsize)) {
        warn("%s: %d threads * watermark %d exceeds IQ size %d; "
             "using Dynamic sharing",
             iqname, numThreads, smtIQWatermark, iqsize);
        smtIQPolicy = SMTQueuePolicy::Dynamic;
    } else if (smtIQPolicy != SMTQueuePolicy::Dynamic &&
               smtIQPolicy != SMTQueuePolicy::Watermark) {
        warn("%s: SMT IQ policy %d is unsupported; using Dynamic sharing",
             iqname, static_cast<int>(smtIQPolicy));
        smtIQPolicy = SMTQueuePolicy::Dynamic;
    }
}

std::size_t
IssueQue::removeDependencyEdges(const PhysRegIdPtr &phys_reg,
                                uint8_t src_idx,
                                const DynInstPtr &consumer)
{
    if (!phys_reg || phys_reg->isFixedMapping() ||
        phys_reg->flatIndex() >= subDepGraph.size()) {
        return 0;
    }

    return detail::eraseDependencyEdges(subDepGraph[phys_reg->flatIndex()],
                                        src_idx, consumer);
}

void
IssueQue::recordOldVdIgnore(const OldVdIgnoreResult &result)
{
    if (!result.ignored) {
        return;
    }

    ++iqstats->vecOldVdIgnores;
    if (result.oldVdWasUnready) {
        ++iqstats->vecOldVdUnreadyIgnores;
    }
    if (result.oldVdWasLastSrc) {
        ++iqstats->vecOldVdLastSrcIgnores;
    }
    switch (RiscvISA::classifyOldVdOpClass(result.opClass)) {
      case RiscvISA::OldVdOpClassBucket::VectorIntegerArith:
        ++iqstats->vecOldVdVectorIntegerArithIgnores;
        break;
      case RiscvISA::OldVdOpClassBucket::VectorFloatArith:
        ++iqstats->vecOldVdVectorFloatArithIgnores;
        break;
      case RiscvISA::OldVdOpClassBucket::VectorUnitStrideLoad:
        ++iqstats->vecOldVdVectorUnitStrideLoadIgnores;
        break;
      case RiscvISA::OldVdOpClassBucket::OtherVectorMemory:
        ++iqstats->vecOldVdOtherVectorMemoryIgnores;
        break;
      case RiscvISA::OldVdOpClassBucket::Other:
        ++iqstats->vecOldVdOtherOpClassIgnores;
        break;
    }
}

void
IssueQue::resetDepGraph(int numPhysRegs)
{
    subDepGraph.resize(numPhysRegs);
}

bool
IssueQue::checkScoreboard(const DynInstPtr& inst)
{
    for (int i = 0; i < inst->numSrcRegs(); i++) {
        auto src = inst->renamedSrcIdx(i);
        if (scheduler->fpBound(inst, i))
            continue;
        if (src->isFixedMapping()) [[unlikely]] {
            continue;
        }
        // check bypass data ready or not
        if (!scheduler->bypassScoreboard[src->flatIndex()]) [[unlikely]] {
            auto dst_inst = scheduler->getInstByDstReg(src->flatIndex(),
                                                       inst->threadNumber,
                                                       inst->seqNum);
            assert(dst_inst);
            if (!dst_inst->isLoad()) panic("dst[sn:%llu] is not load, src[sn:%llu]", dst_inst->seqNum, inst->seqNum);
            iqstats->lateLoadCancel++;
            warn_once(
                "Tt's should not happen on classic cache, it may be wrong delay of load wake or missed loadcancel in "
                "lsq\n");
            DPRINTF(Schedule, "[sn:%llu] %s can't get data from bypassNetwork, dst inst: %s\n", inst->seqNum,
                    inst->srcRegIdx(i), dst_inst->genDisassembly());
            scheduler->loadCancel(dst_inst);
            return false;
        }
    }
    return true;
}

void
IssueQue::addToFu(const DynInstPtr& inst)
{
    if (inst->isIssued()) [[unlikely]] {
        panic("%s [sn:%llu] has alreayd been issued\n", enums::OpClassStrings[inst->opClass()], inst->seqNum);
    }
    if (scheduler->enableFpSpecWakeup && scheduler->fpRecords.count(inst->seqNum))
        DPRINTF(Schedule, "FPA release tid=%u seq=%llu attempt=%llu\n",
            inst->threadNumber, inst->seqNum, inst->fpWakeAttempt);
    inst->setIssued();
    POPINST(inst);
    if (hasInstsCounter()) {
        decInIQInstsCounter(inst->threadNumber);
    }
    if (!buffersIntDiv(inst)) {
        scheduler->addToFU(inst);
    }
}

bool
IssueQue::isVectorNonContinuousMemInst(const DynInstPtr& inst) const
{
    return !scheduler->usesSharedVectorVlsu() &&
           inst && inst->isVector() && inst->isMemRef() && !inst->isSquashed() &&
           inst->opClass() != enums::VectorUnitStrideLoad;
}

IssueQue::VectorSplitKind
IssueQue::vectorSplitKind(const DynInstPtr& inst) const
{
    panic_if(!inst || !inst->isVector() || !inst->isMemRef() ||
                 (!inst->isLoad() && !inst->isStore()),
             "Unsupported vector split instruction [sn:%llu]\n",
             inst ? inst->seqNum : 0);
    return inst->isLoad() ? VectorSplitKind::Load : VectorSplitKind::Store;
}

const char*
IssueQue::vectorSplitKindName(VectorSplitKind kind) const
{
    return kind == VectorSplitKind::Load ? "VLSplit" : "VSSplit";
}

std::vector<IssueQue::VectorSplitUnitState>&
IssueQue::vectorSplitStatesFor(VectorSplitKind kind)
{
    return kind == VectorSplitKind::Load ? vectorLoadSplitStates :
                                           vectorStoreSplitStates;
}

const std::vector<IssueQue::VectorSplitUnitState>&
IssueQue::vectorSplitStatesFor(VectorSplitKind kind) const
{
    return kind == VectorSplitKind::Load ? vectorLoadSplitStates :
                                           vectorStoreSplitStates;
}

unsigned&
IssueQue::nextVectorSplitUnitFor(VectorSplitKind kind)
{
    return kind == VectorSplitKind::Load ? nextVectorLoadSplitUnit :
                                           nextVectorStoreSplitUnit;
}

bool
IssueQue::isBlockingVectorSplitInst(const DynInstPtr& inst) const
{
    return isVectorNonContinuousMemInst(inst);
}

bool
IssueQue::hasAvailableVectorSplitUnit(VectorSplitKind kind) const
{
    for (const auto& unit : vectorSplitStatesFor(kind)) {
        if (!unit.blocked()) {
            return true;
        }
    }

    return false;
}

int
IssueQue::selectVectorSplitUnit(VectorSplitKind kind)
{
    auto& states = vectorSplitStatesFor(kind);
    if (states.empty()) {
        return -1;
    }

    auto& next_unit = nextVectorSplitUnitFor(kind);
    for (unsigned offset = 0; offset < states.size(); ++offset) {
        const unsigned idx = (next_unit + offset) % states.size();
        if (!states[idx].blocked()) {
            next_unit = (idx + 1) % states.size();
            return idx;
        }
    }

    return -1;
}

Tick
IssueQue::nextVectorSplitReleaseTick(VectorSplitKind kind) const
{
    Tick next_tick = MaxTick;

    for (const auto& unit : vectorSplitStatesFor(kind)) {
        if (!unit.splitQ.empty() && !unit.splitQReleaseTicks.empty()) {
            next_tick = std::min(next_tick, unit.splitQReleaseTicks.front());
        }
    }

    return next_tick;
}

Tick
IssueQue::nextVectorSplitReleaseTick() const
{
    return std::min(nextVectorSplitReleaseTick(VectorSplitKind::Load),
                    nextVectorSplitReleaseTick(VectorSplitKind::Store));
}

void
IssueQue::eraseVectorSplitBlocker(InstSeqNum seq_num)
{
    for (auto& unit : vectorLoadSplitStates) {
        unit.blockingSeqs.erase(seq_num);
    }
    for (auto& unit : vectorStoreSplitStates) {
        unit.blockingSeqs.erase(seq_num);
    }
}

void
IssueQue::scheduleVectorReadyQEvent()
{
    if (!cpu) {
        return;
    }

    Tick next_tick = MaxTick;
    const bool load_can_start = !vectorLoadReadyQ.empty() &&
        hasAvailableVectorSplitUnit(VectorSplitKind::Load);
    const bool store_can_start = !vectorStoreReadyQ.empty() &&
        hasAvailableVectorSplitUnit(VectorSplitKind::Store);
    if (load_can_start || store_can_start) {
        next_tick = curTick();
    } else {
        next_tick = nextVectorSplitReleaseTick();
    }

    if (next_tick == MaxTick) {
        return;
    }

    if (vectorReadyQEvent.scheduled()) {
        cpu->reschedule(vectorReadyQEvent, next_tick, true);
    } else {
        cpu->schedule(vectorReadyQEvent, next_tick);
    }
}

void
IssueQue::enqueueVectorMemDelay(const DynInstPtr& inst, bool replay)
{
    if (!isVectorNonContinuousMemInst(inst) || (!replay && inst->canceled())) {
        return;
    }

    if (!vectorReadyQSeqs.insert(inst->seqNum).second) {
        return;
    }

    if (vectorSplitKind(inst) == VectorSplitKind::Load) {
        vectorLoadReadyQ.push(inst);
        vectorLoadReadyQReplay.push(replay);
    } else {
        vectorStoreReadyQ.push(inst);
        vectorStoreReadyQReplay.push(replay);
    }
    DPRINTF(Schedule,
            "[sn:%llu] add to vectorReadyQ, replay:%d\n",
            inst->seqNum, replay);

    scheduleVectorReadyQEvent();
}

void
IssueQue::tryStartVectorMemSplit(VectorSplitKind kind)
{
    auto& ready_q = kind == VectorSplitKind::Load ? vectorLoadReadyQ :
                                                    vectorStoreReadyQ;
    auto& replay_q = kind == VectorSplitKind::Load ? vectorLoadReadyQReplay :
                                                     vectorStoreReadyQReplay;
    assert(ready_q.size() == replay_q.size());

    while (!ready_q.empty() && !replay_q.empty()) {
        auto inst = ready_q.front();
        const bool replay = replay_q.front();

        if (!inst || inst->isSquashed() || (!replay && inst->canceled())) {
            ready_q.pop();
            replay_q.pop();
            if (inst) {
                vectorReadyQSeqs.erase(inst->seqNum);
                eraseVectorSplitBlocker(inst->seqNum);
            }
            continue;
        }

        const int split_unit = selectVectorSplitUnit(kind);
        if (split_unit < 0) {
            return;
        }

        ready_q.pop();
        replay_q.pop();

        assert(cpu);
        const Tick releaseTick = cpu->clockEdge(Cycles(3));
        auto& unit = vectorSplitStatesFor(kind)[split_unit];
        unit.splitQ.push(inst);
        unit.splitQReleaseTicks.push(releaseTick);
        unit.splitQReplay.push(replay);
        if (isBlockingVectorSplitInst(inst)) {
            unit.blockingSeqs.insert(inst->seqNum);
        }

        DPRINTF(Schedule,
                "[%s:%d] [sn:%llu] enter vector split, replay:%d, release "
                "at %llu, blocking:%d\n",
                vectorSplitKindName(kind), split_unit, inst->seqNum,
                replay, releaseTick,
                isBlockingVectorSplitInst(inst));
    }
}

void
IssueQue::tryStartVectorMemSplit()
{
    tryStartVectorMemSplit(VectorSplitKind::Load);
    tryStartVectorMemSplit(VectorSplitKind::Store);
}

void
IssueQue::releaseVectorDelayedReadyQ()
{
    assert(vectorDelayedReadyQ.size() == vectorDelayedReadyQReplay.size());
    while (!vectorDelayedReadyQ.empty() && !vectorDelayedReadyQReplay.empty()) {
        auto inst = vectorDelayedReadyQ.front();
        const bool replay = vectorDelayedReadyQReplay.front();
        vectorDelayedReadyQ.pop();
        vectorDelayedReadyQReplay.pop();

        if (!inst || inst->isSquashed() || (!replay && inst->canceled())) {
            if (inst) {
                vectorReadyQSeqs.erase(inst->seqNum);
                eraseVectorSplitBlocker(inst->seqNum);
            }
            continue;
        }

        vectorReadyQSeqs.erase(inst->seqNum);
        eraseVectorSplitBlocker(inst->seqNum);
        if (replay) {
            replayQ.push(inst);
            DPRINTF(Schedule, "[sn:%llu] released to replayQ after vector delay\n",
                    inst->seqNum);
        } else {
            inst->clearCancel();
            if (!inst->inReadyQ()) {
                READYQ_PUSH(inst);
                DPRINTF(Schedule,
                        "[sn:%llu] released to readyQ after vector delay\n",
                        inst->seqNum);
            }
        }
    }
}

void
IssueQue::releaseVectorSplitUnits(VectorSplitKind kind)
{
    auto& states = vectorSplitStatesFor(kind);
    for (auto& unit : states) {
        assert(unit.splitQ.size() == unit.splitQReleaseTicks.size());
        assert(unit.splitQ.size() == unit.splitQReplay.size());
        while (!unit.splitQ.empty() && !unit.splitQReleaseTicks.empty() &&
               !unit.splitQReplay.empty() &&
               unit.splitQReleaseTicks.front() <= curTick()) {
            auto inst = unit.splitQ.front();
            const bool replay = unit.splitQReplay.front();
            unit.splitQ.pop();
            unit.splitQReleaseTicks.pop();
            unit.splitQReplay.pop();

            if (!inst || inst->isSquashed() || (!replay && inst->canceled())) {
                if (inst) {
                    vectorReadyQSeqs.erase(inst->seqNum);
                    eraseVectorSplitBlocker(inst->seqNum);
                }
                continue;
            }

            vectorDelayedReadyQ.push(inst);
            vectorDelayedReadyQReplay.push(replay);
            DPRINTF(Schedule,
                    "[%s:%d] [sn:%llu] moved to vectorDelayedReadyQ, "
                    "replay:%d\n",
                    vectorSplitKindName(kind),
                    static_cast<int>(&unit - states.data()), inst->seqNum,
                    replay);
        }
    }
}

void
IssueQue::processVectorReadyQ()
{
    // Fast path for issue queues with no vector-split work in flight, which is
    // all of them on scalar-only workloads. With the per-kind ready queues, the
    // delayed-ready queue and every per-unit split queue empty, each step below
    // is a no-op and scheduleVectorReadyQEvent() resolves to MaxTick and
    // schedules nothing. Returning early is therefore bit-identical, including
    // host-side event scheduling, while dropping the per-cycle vector
    // bookkeeping every issue queue would otherwise run.
    if (vectorLoadReadyQ.empty() && vectorStoreReadyQ.empty() &&
        vectorDelayedReadyQ.empty() &&
        nextVectorSplitReleaseTick() == MaxTick) {
        return;
    }

    tryStartVectorMemSplit();

    releaseVectorSplitUnits(VectorSplitKind::Load);
    releaseVectorSplitUnits(VectorSplitKind::Store);

    releaseVectorDelayedReadyQ();
    tryStartVectorMemSplit();
    scheduleVectorReadyQEvent();
}

void
IssueQue::issueToFu()
{
    int size = toFu->size;
    int replayed = 0;
    int issued = 0;

    int issuedLoad = 0;
    int issuedStore = 0;

    bool incTagRefillBlockStats = false;

    for (; !replayQ.empty() && replayed < outports; replayed++) {
        auto& inst = replayQ.front();

        // Do not let replay requests starve the older issuing requests
        if (issueHasOlderInsts(inst)) {
            DPRINTF(Schedule,
                    "replay [sn:%llu] detected an older issuing request, delay this replay.\n",
                    inst->seqNum);
            break;
        }

        if (inst->isLoad()) {
            // Loads selected here enter loadpipe S0 next cycle, so block on
            // the mainpipe tag-write state predicted for that admission point.
            if (scheduler->lsq->willDcacheRefillTagWriteNextCycle()) {
                incTagRefillBlockStats = true;
                break;
            }
            if (issuedLoad >= numLoadPipe) {
                break;
            }
            issuedLoad++;
        }
        if (inst->isStore()) {
            if (issuedStore >= numStorePipe) {
                break;
            }
            issuedStore++;
        }

        scheduler->addToFU(inst);
        DPRINTF(Schedule, "[sn:%llu] replayed to FU\n", inst->seqNum);
        replayQ.pop();
        issued++;
    }

    for (int i = 0; i < size; i++) {
        auto inst = toFu->pop();
        if (!inst) {
            continue;
        }
        // Loads selected here enter loadpipe S0 next cycle, so block on
        // the mainpipe tag-write state predicted for that admission point.
        bool blockLoad = inst->isLoad() &&
            scheduler->lsq->willDcacheRefillTagWriteNextCycle();
        if (blockLoad) {
            incTagRefillBlockStats = true;
        }

        const bool issueOccupied =
            (issued >= outports) ||
            (inst->isLoad() && (issuedLoad >= numLoadPipe)) ||
            (inst->isStore() && (issuedStore >= numStorePipe)) || blockLoad;
        if (issueOccupied) {
            if (buffersIntDiv(inst)) {
                releaseNonPipelinedPort(inst);
            }
            scheduler->releaseFixedVectorFu(inst);
            scheduler->cancelVectorDatapath(inst);
            if (scheduler->enableFpSpecWakeup &&
                scheduler->fpRecords.count(inst->seqNum)) {
                scheduler->fpCancel(inst);
                addIfReady(inst);
            } else {
                inst->clearScheduled();
                // Only load/store queues normally encounter occupied issues.
                READYQ_PUSH(inst);
            }
            DPRINTF(Schedule, "[sn:%llu] issue failed due to being occupied\n",
                    inst->seqNum);
            continue;
        }
        if (!scheduler->fpAdmission(inst) || !checkScoreboard(inst)) {
            scheduler->releaseFixedVectorFu(inst);
            scheduler->cancelVectorDatapath(inst);
            continue;
        }

        if (inst->isLoad()) {
            issuedLoad++;
        }
        if (inst->isStore()) {
            issuedStore++;
        }
        addToFu(inst);
        cpu->perfCCT->updateInstPos(inst->seqNum, PerfRecord::AtIssueReadReg);
        issued++;
    }

    // Bypass has already released this cycle's result. Forward a waiting
    // input to the next FU edge without traversing the issue pipeline again.
    for (auto& divider : intDivPorts) {
        const auto& input = divider.input;
        if (input && input->isIssued() && !input->isSquashed() &&
            !input->canceled() && !divider.executing) {
            divider.executing = input->seqNum;
            scheduler->addToFU(input);
            divider.input = nullptr;
        }
    }

    if (issued > 0) {
        iqstats->issueDist[issued]++;
    }
    if (replayed) {
        iqstats->issueOccupy += replayed;
    }
    if (incTagRefillBlockStats) {
        iqstats->tagRefillBlock++;
    }
}

void
IssueQue::retryMem(const DynInstPtr& inst)
{
    assert(!inst->isNonSpeculative());
    iqstats->retryMem++;
    if (inst->isLoad()) {
        const auto replay_type = inst->getReplayType();
        const bool is_fast_replay = replay_type &&
            (*replay_type == LdStReplayType::BankConflictReplay ||
             *replay_type == LdStReplayType::MshrArbFailReplay ||
             *replay_type == LdStReplayType::MshrAliasFailReplay ||
             *replay_type == LdStReplayType::HitInWriteBufferReplay ||
             *replay_type == LdStReplayType::NukeReplay);

        inst->setLoadPipeSource(is_fast_replay ?
            DynInst::LoadPipeSource::FastReplay :
            DynInst::LoadPipeSource::ReplayQueue);
    }
    DPRINTF(Schedule, "retry %s [sn:%llu]\n", enums::OpClassStrings[inst->opClass()], inst->seqNum);
    if (isVectorNonContinuousMemInst(inst)) {
        enqueueVectorMemDelay(inst, true);
        return;
    }
    replayQ.push(inst);
}

bool
IssueQue::issueHasOlderInsts(const DynInstPtr& replay_inst) const
{
    if (!replay_inst) {
        return false;
    }

    for (int i = 0; i < toFu->size; ++i) {
        const auto &selected = toFu->insts[i];
        if (selected &&
            selected->threadNumber == replay_inst->threadNumber &&
            selected->seqNum < replay_inst->seqNum) {
            return true;
        }
    }
    return false;
}

bool
IssueQue::idle()
{
    bool idle = false;
    for (auto it : readyQs) {
        if (it->size()) {
            idle = true;
        }
    }
    idle |= replayQ.size() > 0;
    idle |= vectorLoadReadyQ.size() > 0;
    idle |= vectorStoreReadyQ.size() > 0;
    for (const auto& unit : vectorLoadSplitStates) {
        idle |= unit.splitQ.size() > 0;
    }
    for (const auto& unit : vectorStoreSplitStates) {
        idle |= unit.splitQ.size() > 0;
    }
    idle |= vectorDelayedReadyQ.size() > 0;
    return idle;
}

void
IssueQue::markMemDepDone(const DynInstPtr& inst)
{
    assert(inst->isMemRef());
    DPRINTF(Schedule, "[sn:%llu] has solved memdependency\n", inst->seqNum);
    inst->setMemDepDone();
    addIfReady(inst);
}

void
IssueQue::wakeUpDependents(const DynInstPtr& inst, bool speculative)
{
    if (speculative && inst->canceled()) [[unlikely]] {
        return;
    }
    for (int i = 0; i < inst->numDestRegs(); i++) {
        PhysRegIdPtr dst = inst->renamedDestIdx(i);
        if (dst->isFixedMapping() || dst->getNumPinnedWritesToComplete() != 1) [[unlikely]] {
            continue;
        }
        scheduler->insertRegCache(inst, dst);
        DPRINTF(Schedule, "was %s woken by p%lu [sn:%llu]\n", speculative ? "spec" : "wb", dst->flatIndex(),
                inst->seqNum);
        auto& depgraph = subDepGraph[dst->flatIndex()];
        // Only the enabled path may erase edges while walking this graph.
        std::vector<std::pair<uint8_t, DynInstPtr>> snapshot;
        if (cpu->enableVectorOldVdElim) {
            snapshot = depgraph;
        }
        const auto& dependents = cpu->enableVectorOldVdElim ? snapshot : depgraph;
        for (const auto& it : dependents) {
            int srcIdx = it.first;
            auto& consumer = it.second;
            if(consumer->threadNumber == inst->threadNumber){
                if (speculative && scheduler->enableFpSpecWakeup &&
                    scheduler->fpProducer(inst) && scheduler->fpConsumer(consumer, srcIdx))
                    continue;
                if (consumer->readySrcIdx(srcIdx)) {
                    if (!speculative && !consumer->isScheduled() &&
                        !consumer->isIssued()) {
                        const auto ignored = tryIgnoreVectorOldVd(consumer);
                        if (ignored.ignored) {
                            recordOldVdIgnore(ignored);
                            addIfReady(consumer);
                        }
                    }
                    continue;
                }
                consumer->markSrcRegReady(srcIdx);
                const bool vl_source = scheduler->enableVectorVlSharing &&
                    consumer->staticInst->srcRegIdx(srcIdx) == RiscvISA::VecRenamedVLReg;
                if (scheduler->enableVectorRfSharing &&
                    (dst->isVecReg() || vl_source)) {
                    if (consumer->vectorSourceForwardUntil.empty())
                        consumer->vectorSourceForwardUntil.resize(consumer->numSrcRegs(), 0);
                    consumer->vectorSourceForwardUntil[srcIdx] = speculative ?
                        cpu->clockEdge(Cycles(2)) : 0;
                }


                scheduler->stats.lldpWakeups++;
                const bool arithmetic = !inst->isMemRef() &&
                    !inst->isControl() && inst->numDestRegs() != 0;
                const bool eligible = consumer->isLoad() ||
                    (!consumer->isMemRef() && !consumer->isControl() &&
                     consumer->numDestRegs() != 0);
                if (eligible && !consumer->isSquashed()) {
                    if (consumer->lldpInputs.empty())
                        consumer->lldpInputs.resize(consumer->numSrcRegs());
                    auto &chain = consumer->lldpInputs[srcIdx];
                    chain = {};
                    if (inst->isLoad() && !inst->isAtomic()) {
                        chain = lldp::Chain::start(inst->pcState().instAddr());
                        chain.replayable = !inst->isVector() &&
                            !inst->isFloating() && !inst->isLoadReserved();
                    } else if (arithmetic && inst->lldpChain.valid) {
                        const auto form = lldp::sourceForm(
                            inst->staticInst->numSrcRegs(),
                            inst->staticInst->isLldpImmediate());
                        if (form == lldp::SourceForm::SingleImmediate) {
                            auto op = lldp::decodeOperation(
                                inst->staticInst->getName(),
                                inst->staticInst->getImm());
                            op.replayable &= inst->staticInst->supportsLldp() &&
                                inst->lldpSource == 0 && !inst->isVector() &&
                                !inst->isFloating();
                            chain = inst->lldpChain.extend(op);
                        } else {
                            // Dual-source operations never decode/store an
                            // op, immediate, or either register value.
                            chain = inst->lldpChain.extendDependencyOnly(form);
                        }
                    }
                    consumer->selectLldpChain();
                    if (consumer->isLoad() && consumer->lldpChain.valid &&
                        !consumer->lldpCounted) {
                        consumer->lldpCounted = true;
                        scheduler->stats.lldpChains++;
                        scheduler->stats.lldpChainLengths.sample(
                            consumer->lldpChain.length);
                        for (unsigned c = 0; c < 5; ++c)
                            scheduler->stats.lldpArithmeticTypes[c] +=
                                consumer->lldpChain.categories[c];
                        scheduler->stats.lldpSingleSrcImmediateArithmetic +=
                            consumer->lldpChain.singleSrcImmediateOps;
                        scheduler->stats.lldpDualSrcRegisterArithmetic +=
                            consumer->lldpChain.dualSrcRegisterOps;
                    }
                }

                DPRINTF(Schedule, "[sn:%llu] src%d was woken\n", consumer->seqNum, srcIdx);
#if GEM5_ENABLE_MATRIX
                if (inst->isMatrixInst() || consumer->isMatrixInst()) {
                    DPRINTF(Schedule,
                            "Matrix wakeup %s via p%lu: producer [sn:%llu] -> "
                            "consumer [sn:%llu] in %s src%d\n",
                            speculative ? "spec" : "wb",
                            dst->flatIndex(), inst->seqNum, consumer->seqNum,
                            getName(), srcIdx);
                }
#endif
                addIfReady(consumer);
            }
        }

        if (!speculative) {
            depgraph.clear();
        }
    }
}

void
IssueQue::scheduleFixedVectorIssueEvent()
{
    if (vectorFixedIssueQ.empty()) {
        if (vectorFixedIssueEvent.scheduled()) {
            cpu->deschedule(vectorFixedIssueEvent);
        }
        return;
    }
    const Tick when = std::max(curTick(), vectorFixedIssueQ.begin()->first);
    if (vectorFixedIssueEvent.scheduled()) {
        if (vectorFixedIssueEvent.when() != when) {
            cpu->reschedule(vectorFixedIssueEvent, when);
        }
    } else {
        cpu->schedule(vectorFixedIssueEvent, when);
    }
}

Cycles
IssueQue::fixedVectorIssueDelay(const DynInstPtr& inst) const
{
    if (!inst->isVector() ||
        (vectorAddressPrepareDelay == Cycles(0) &&
         vectorLoadIssueDelay == Cycles(0) &&
         vectorStoreIssueDelay == Cycles(0) &&
         vectorScalarPrepareDelay == Cycles(0))) {
        return Cycles(0);
    }
    if (inst->isMemRef() && (inst->isLoad() || inst->isStore())) {
        Cycles delay = inst->isLoad() ? vectorLoadIssueDelay :
                                         vectorStoreIssueDelay;
        for (int i = 0; i < inst->numSrcRegs(); ++i) {
            if (inst->srcRegIdx(i).classValue() == IntRegClass) {
                delay += vectorAddressPrepareDelay;
                break;
            }
        }
        return delay;
    }
    if (inst->staticInst->isMicroop() && !inst->isMemRef()) {
        for (int i = 0; i < inst->numSrcRegs(); ++i) {
            if (inst->srcRegIdx(i).classValue() == FloatRegClass) {
                return vectorScalarPrepareDelay;
            }
        }
    }
    return Cycles(0);
}

bool
IssueQue::deferFixedVectorIssue(const DynInstPtr& inst)
{
    const Cycles delay = fixedVectorIssueDelay(inst);
    if (delay == Cycles(0)) {
        return false;
    }
    auto existing = vectorFixedIssueReadyTicks.find(inst->seqNum);
    if (existing != vectorFixedIssueReadyTicks.end()) {
        return curTick() < existing->second;
    }
    const Tick ready_tick = cpu->clockEdge(delay);
    vectorFixedIssueReadyTicks.emplace(inst->seqNum, ready_tick);
    vectorFixedIssueQ.emplace(ready_tick, inst);
    ++iqstats->vectorFixedIssueDelayedInsts;
    if (inst->isLoad()) {
        ++iqstats->vectorFixedIssueDelayedLoads;
    } else if (inst->isStore()) {
        ++iqstats->vectorFixedIssueDelayedStores;
    } else {
        ++iqstats->vectorFixedIssueDelayedScalarFP;
    }
    iqstats->vectorFixedIssueDelayCycles += static_cast<uint64_t>(delay);
    DPRINTF(VectorFixedTiming,
            "stage=issue event=enqueue sn=%llu pc=%#lx cycles=%llu ready=%llu\n",
            inst->seqNum, inst->pcState().instAddr(),
            static_cast<uint64_t>(delay), ready_tick);
    scheduleFixedVectorIssueEvent();
    return true;
}

void
IssueQue::processFixedVectorIssueQ()
{
    cpu->wakeCPU();
    cpu->activateStage(CPU::IEWIdx);
    while (!vectorFixedIssueQ.empty() &&
           vectorFixedIssueQ.begin()->first <= curTick()) {
        auto it = vectorFixedIssueQ.begin();
        auto inst = it->second;
        const Tick deadline = it->first;
        vectorFixedIssueQ.erase(it);
        if (inst->isSquashed()) {
            vectorFixedIssueReadyTicks.erase(inst->seqNum);
            ++iqstats->vectorFixedIssueSquashedInsts;
            continue;
        }
        DPRINTF(VectorFixedTiming,
                "stage=issue event=expire sn=%llu pc=%#lx ready=%llu "
                "sources_ready=%u\n", inst->seqNum,
                inst->pcState().instAddr(), deadline, inst->readyToIssue());
        // Speculative producers may have been cancelled while this timer
        // was pending. addIfReady rechecks their real dependency state.
        addIfReady(inst);
    }
    scheduleFixedVectorIssueEvent();
}

void
IssueQue::addIfReady(const DynInstPtr& inst)
{
    if (inst->isIssued()) {
        return;
    }

    recordOldVdIgnore(tryIgnoreVectorOldVd(inst));
    if (inst->readyToIssue()) {
        if (inst->readyTick == -1) {
            inst->readyTick = curTick();
            DPRINTF(Counters, "set readyTick at addIfReady\n");
        }

        // Add the instruction to the proper ready list.
        if (inst->isMemRef()) {
            if (inst->memDepSolved()) {
                DPRINTF(Schedule, "memRef Dependency was solved can issue\n");
            } else {
                DPRINTF(Schedule, "memRef Dependency was not solved can't issue\n");
                return;
            }
        }



        if (deferFixedVectorIssue(inst)) {
            return;
        }
        DPRINTF(Schedule, "[sn:%llu] add to readyInstsQue\n", inst->seqNum);
        inst->clearCancel();
        if (!inst->inReadyQ()) {
            if (isVectorNonContinuousMemInst(inst)) {
                enqueueVectorMemDelay(inst, false);
            } else {
                READYQ_PUSH(inst);
            }
        }
    }
}

void
IssueQue::releaseNonPipelinedPort(const DynInstPtr& inst)
{
    if (!buffersIntDiv(inst)) {
        portBusy.at(inst->issueportid) = 0;
        return;
    }
    // A squashed divide can still receive its scheduled completion after
    // a different instruction has acquired the same input or execution unit.
    auto& divider = intDivPorts.at(inst->issueportid);
    if (divider.input == inst) {
        divider.input = nullptr;
    }
    if (divider.executing == inst->seqNum) {
        divider.executing = 0;
    }
}

void
IssueQue::cancel(const DynInstPtr& inst)
{
    // before issued
    assert(!inst->isIssued());

    scheduler->fpCancel(inst);
    inst->setCancel();
    scheduler->releaseVectorDivide(inst, false);
    scheduler->cancelVectorDatapath(inst);
    scheduler->cancelVectorVlsuFront(inst);
    scheduler->releaseFixedVectorFu(inst);
    if (inst->isScheduled() && !opPipelined[inst->opClass()]) {
        inst->clearScheduled();
        releaseNonPipelinedPort(inst);
    }

    iqstats->canceledInst++;
}

void
IssueQue::selectInst()
{
    selectQ.clear();
    for (int pi = 0; pi < outports; pi++) {
        auto readyQ = readyQs[pi];
        for (auto it = readyQ->begin(); it != readyQ->end(); ++it) {
            DPRINTF(Schedule, "readyQ for port %d has [sn:%llu] %s [tid:%u]\n", pi, (*it)->seqNum,
                    (*it)->genDisassembly(), (*it)->threadNumber);
        }

        selector->begin(readyQ);
        for (auto it = selector->select(readyQ->begin(), pi); it != readyQ->end(); it = selector->select(it, pi)) {
            auto& inst = *it;
            if (inst->canceled()) {
                inst->clearInReadyQ();
                it = readyQ->erase(it);
                continue;
            }

            if (xsaiVectorFirstUnit >= 0 &&
                !(scheduler->xsaiVectorUnitMask(inst) &
                  (1U << (xsaiVectorFirstUnit + pi)))) {
                ++it;
                continue;
            }
            // A registered enqueue or a returned OG0 rejection becomes
            // selectable on the following edge.
            if (!deferredSelections.empty() &&
                std::find(deferredSelections.begin(), deferredSelections.end(),
                          inst->seqNum) != deferredSelections.end()) {
                DPRINTF(Schedule, "[sn:%llu] selection deferred until next edge\n",
                        inst->seqNum);
                ++it;
                continue;
            }

            uint32_t lat = scheduler->getOutputDistance(inst);
            // A known busy VF writeback slot masks this entry before the IQ
            // chooses an output. Same-cycle contenders still arbitrate at OG0.
            if (xsaiVectorFirstUnit >= 0 && xsaiVectorFirstUnit < 4 &&
                scheduler->enableVectorWbSharing) {
                bool writes_vec = false;
                for (int d = 0; d < inst->numDestRegs(); ++d)
                    writes_vec |= inst->renamedDestIdx(d)->isVecReg();
                const int port = VectorDatapath::writePort(xsaiVectorFirstUnit + pi);
                const uint64_t arrival = uint64_t(cpu->curCycle()) +
                                         1 + getIssueStages() + lat;
                if (writes_vec && !scheduler->vectorDatapath.writeAvailable(
                                      inst->seqNum, port, arrival)) {
                    ++it;
                    continue;
                }
            }
            uint64_t busy_bit = (lat > 63 ? -1 : (1llu << lat));
            // A divide may use the input while its predecessor executes.
            // Other functions on this port retain their existing exclusion.
            const bool dividerBusy = !intDivPorts.empty() &&
                (intDivPorts[pi].input ||
                 (intDivPorts[pi].executing && inst->opClass() != IntDivOp));
            if (!dividerBusy && !(portBusy[pi] & busy_bit)) {
                DPRINTF(Schedule, "[sn %ld] was selected\n", inst->seqNum);
                // get regfile write port
#if GEM5_ENABLE_MATRIX
                unsigned rMiscWrIdx = 0;
#endif
                for (int i = 0; i < inst->numDestRegs(); i++) {
                    auto pdst = inst->renamedDestIdx(i);
                    if (pdst->isFixedMapping()) [[unlikely]]
                        continue;
                    std::pair<int, int> rfTypePortId;
                    // write port is point to point with dstid
                    if (pdst->isIntReg() && intWrRfTPI[pi].size() > i) {
                        rfTypePortId = intWrRfTPI[pi][i];
                        scheduler->useRfWrPort(inst, pdst, rfTypePortId.first, rfTypePortId.second);
#if GEM5_ENABLE_MATRIX
                    } else if (pdst->is(RMiscRegClass) &&
                               rMiscWrRfTPI[pi].size() > rMiscWrIdx) {
                        rfTypePortId = rMiscWrRfTPI[pi][rMiscWrIdx++];
                        scheduler->useRfWrPort(
                            inst, pdst, rfTypePortId.first, rfTypePortId.second);
#endif
                    }
                }


                // get regfile read port
#if GEM5_ENABLE_MATRIX
                unsigned rMiscRdIdx = 0;
#endif
                for (int i = 0; i < inst->numSrcRegs(); i++) {
                    PhysRegIdPtr psrc = inst->renamedSrcIdx(i);
                    if (psrc->isFixedMapping())
                        continue;
                    std::pair<int, int> rfTypePortId;
                    // read port is point to point with srcid
                    if (psrc->isIntReg() && intRdRfTPI[pi].size() > i) {
                        // TX dynamic port optimization: src1 can borrow src0's port if src0 is in regcache
                        if (enableMainRdpOpt && i == 1 &&
                            scheduler->containsRegCache(
                                inst, inst->renamedSrcIdx(0))) {
                            rfTypePortId = intRdRfTPI[pi][0]; // borrow src0's port
                        } else {
                            rfTypePortId = intRdRfTPI[pi][i];
                        }
                        scheduler->useRfRdPort(inst, psrc, rfTypePortId.first, rfTypePortId.second);
                    } else if (psrc->isFloatReg() && fpRdRfTPI[pi].size() > i) {
                        rfTypePortId = fpRdRfTPI[pi][i];
                        scheduler->useRfRdPort(inst, psrc, rfTypePortId.first, rfTypePortId.second);
#if GEM5_ENABLE_MATRIX
                    } else if (psrc->is(RMiscRegClass) &&
                               rMiscRdRfTPI[pi].size() > rMiscRdIdx) {
                        rfTypePortId = rMiscRdRfTPI[pi][rMiscRdIdx++];
                        scheduler->useRfRdPort(
                            inst, psrc, rfTypePortId.first, rfTypePortId.second);
#endif
                    }
                }

                scheduler->fpSelected(inst, pi);
                selectQ.push_back({static_cast<uint32_t>(pi), inst, inst->fpWakeAttempt});
                inst->clearInReadyQ();
                readyQ->erase(it);
                break;
            } else {
                iqstats->portBusy[pi]++;
                if (scheduler->enableFpSpecWakeup && scheduler->fpProducer(inst))
                    scheduler->stats.fpOutputConflicts++;
            }

            it++;
        }
    }
    if (auto *dip = cpu->getDip(); dip && dip->samplingDue()) {
        for (auto it = readyQs.begin(); it != readyQs.end(); ++it) {
            if (std::find(readyQs.begin(), it, *it) != it) {
                continue;
            }
            for (const auto& inst : **it) {
                if (inst->isControl() && !inst->canceled() &&
                    !inst->isSquashed() &&
                    !(deferNewEnqueueSelection &&
                      std::find(deferredSelections.begin(), deferredSelections.end(),
                                inst->seqNum) != deferredSelections.end())) {
                    dip->readyBranchWaiting();
                }
            }
        }
    }
}

void
IssueQue::scheduleInst()
{
    // here is issueStage 0
    for (auto& info : selectQ) {
        auto& pi = info.first;  // issue port id
        auto& inst = info.second;
        if (scheduler->enableFpSpecWakeup &&
            info.attempt != inst->fpWakeAttempt) {
            inst->clearArbFailed();
            continue;
        }
        if (inst->canceled()) {
            DPRINTF(Schedule, "[sn:%llu] was canceled\n", inst->seqNum);
        } else if (inst->arbFailed()) {
            DPRINTF(Schedule, "[sn:%llu] arbitration failed, retry\n", inst->seqNum);
            iqstats->arbFailed++;
            scheduler->fpArbitrationFailed(inst);
            assert(inst->readyToIssue());

            READYQ_PUSH(inst);
        } else if (!scheduler->admitVectorDatapath(inst)) {
            if (xsaiVectorFirstUnit >= 0 && xsaiVectorFirstUnit < 4)
                deferredSelections.push_back(inst->seqNum);
            READYQ_PUSH(inst);
        } else if (!scheduler->admitFixedVectorFu(inst)) {
            READYQ_PUSH(inst);
        } else if (!scheduler->admitVectorUnitStrideLoad(inst)) {
            // Shared VLSU admission is independent of this physical load IQ.
            // Keep the existing IQ entry and retry through normal selection.
            READYQ_PUSH(inst);
        } else if (!scheduler->admitVectorTiming(inst)) {
            READYQ_PUSH(inst);
        } else if (!scheduler->admitVectorVlsuFront(inst)) {
            READYQ_PUSH(inst);
        } else if (!(scheduler->vectorLoadMergeAtSplit && inst->isLoad() &&
                     scheduler->isVectorVlsuInst(inst)) &&
                   !cpu->getIEW()->admitVectorMerge(inst)) {
            // Reserve after split preparation, at the issue grant. A younger
            // pre-split owner could otherwise hold capacity while an older
            // selected request prevents it from reaching this same port.
            // Native memory replays retain and reuse the granted reservation.
            READYQ_PUSH(inst);
        } else [[likely]] {
            scheduler->commitVectorDatapath(inst);
            scheduler->commitFixedVectorFu(inst);
            scheduler->commitVectorVlsuFront(inst);
            DPRINTF(Schedule, "[sn:%llu] no conflict, scheduled\n", inst->seqNum);
            iqstats->portissued[pi]++;
            inst->setScheduled();
            toIssue->push(inst);
            inst->issueportid = pi;

            if (buffersIntDiv(inst)) {
                assert(!intDivPorts[pi].input);
                intDivPorts[pi].input = inst;
            } else if (!opPipelined[inst->opClass()]) {
                portBusy[pi] = -1ll;
            } else if (!scheduler->isSemanticVectorDivide(inst) &&
                       scheduler->getOutputDistance(inst) > 1 &&
                       inst->numDestRegs() > 0) {
                portBusy[pi] |= 1ll << scheduler->getOutputDistance(inst);
            }

            scheduler->fpPublished(inst);
            scheduler->specWakeUpDependents(inst, this);
            cpu->perfCCT->updateInstPos(inst->seqNum, PerfRecord::AtIssueArb);
        }
        inst->clearArbFailed();
    }
}

void
IssueQue::advanceEnqueueEntries()
{
    auto released = [](const DynInstPtr &inst) {
        return inst->isIssued() || inst->isSquashed();
    };
    for (auto *entries : {&enqueueEntries, &simpleEntries})
        entries->erase(std::remove_if(entries->begin(), entries->end(), released),
                       entries->end());

    // Each fixed bank has two enqueue, two simple and twelve complex entries.
    const unsigned complexUsed = instNum - simpleEntries.size() -
                                 enqueueEntries.size();
    const unsigned freeComplex = iqsize - 2 * inports - complexUsed;
    const bool issuedAtInput = std::any_of(enqueueEntries.begin(),
        enqueueEntries.end(), [](const DynInstPtr &inst) {
            return inst->isScheduled();
        });
    enqueueOpen = enqueueEntries.empty() ||
                  (simpleEntries.empty() && !issuedAtInput);
    if (simpleEntries.empty() && enqueueEntries.size() <= freeComplex &&
        !issuedAtInput) {
        enqueueEntries.clear();
        return;
    }
    unsigned free = freeComplex;
    simpleEntries.erase(std::remove_if(simpleEntries.begin(), simpleEntries.end(),
        [&](const DynInstPtr &inst) {
            if (!free || inst->isScheduled())
                return false;
            --free;
            return true;
        }), simpleEntries.end());
    if (!issuedAtInput && enqueueEntries.size() + simpleEntries.size() <=
            static_cast<unsigned>(inports)) {
        simpleEntries.insert(simpleEntries.end(), enqueueEntries.begin(),
                             enqueueEntries.end());
        enqueueEntries.clear();
    }
}

void
IssueQue::tick()
{
    if (stagedEnqueue)
        advanceEnqueueEntries();
    iqstats->avgInsts = instNum;
    iqstats->vectorFixedIssueQueueOccupancy += vectorFixedIssueQ.size();

    if (instNumInsert > 0) {
        iqstats->insertDist[instNumInsert]++;
    }
    instNumInsert = 0;
    deferredSelections.clear();

    scheduleInst();
    processVectorReadyQ();
    inflightIssues.advance();

    for (auto& t : portBusy) {
        t = t >> 1;
    }
}

bool
IssueQue::ready(ThreadID tid)
{
    bool bwFull = instNumInsert >= inports;
    bool globalFull = (instNum >= iqsize) || (replayQ.size() > replayQsize);
    if (bwFull) {
        DPRINTF(Schedule, "can't insert more due to inports exhausted\n");
    }
    if (globalFull) {
        DPRINTF(Schedule, "has full!\n");
    }
    if (bwFull || globalFull || (stagedEnqueue && !enqueueOpen)) {
        return false;
    }

    if (smtIQPolicy == SMTQueuePolicy::Watermark) {
        uint64_t reserved = 0;
        for (int t = 0; t < numThreads; ++t) {
            if (t != tid) {
                reserved += std::max(
                    static_cast<uint64_t>(smtIQWatermark),
                    static_cast<uint64_t>(threadEntries[t]));
            }
        }
        const uint64_t size = static_cast<uint64_t>(iqsize);
        const uint64_t limit = reserved < size ? size - reserved : 0;
        return threadEntries[tid] < limit;
    }
    return true;
}

void
IssueQue::updateXsaiPortEntries(const DynInstPtr &inst, bool insert)
{
    const unsigned local = scheduler->xsaiVectorUnitMask(inst) >> xsaiVectorFirstUnit;
    for (unsigned port = 0; port < outports; ++port) {
        if (!(local & (1U << port)))
            continue;
        auto &count = xsaiPortEntries[port];
        if (insert) {
            ++count;
        } else {
            assert(count > 0);
            --count;
        }
    }
}

void
IssueQue::insert(const DynInstPtr& inst)
{
    assert(instNum < iqsize);
    if (stagedEnqueue) {
        assert(enqueueOpen && enqueueEntries.size() < inports);
        enqueueEntries.push_back(inst);
    }
    (*instNumClassify[inst->opClass()])++;
    instNum++;
    if (xsaiVectorFirstUnit >= 0)
        updateXsaiPortEntries(inst, true);
    instNumInsert++;
    threadEntries[inst->threadNumber]++;
    if (deferNewEnqueueSelection) {
        deferredSelections.push_back(inst->seqNum);
    }

    cpu->perfCCT->updateInstPos(inst->seqNum, PerfRecord::AtIssueQue);

    DPRINTF(Schedule, "[tid:%u] [sn:%llu] %s insert into %s\n", inst->threadNumber, inst->seqNum, enums::OpClassStrings[inst->opClass()], iqname);
    selector->allocate(inst);
    inst->issueQue = this;
    instList.emplace_back(inst);
    if (hasInstsCounter()) {
        incInIQInstsCounter(inst->threadNumber);
    }
    scheduler->fpInsert(inst);
    // IEW's serialization gate has completed before IQ admission. Capture
    // vstart here if rename could not prove it before an older CSR committed.
    if (cpu->enableVectorOldVdElim && inst->isVector() &&
        !inst->isVectorOldVdEliminated()) {
        inst->captureVectorVstart(
            inst->tcBase()->readMiscReg(RiscvISA::MISCREG_VSTART) == 0);
    }
    bool addToDepGraph = false;
    for (int i = 0; i < inst->numSrcRegs(); i++) {
        auto src = inst->renamedSrcIdx(i);
        if (!inst->readySrcIdx(i) && !src->isFixedMapping()) {
            if (scheduler->scoreboard[src->flatIndex()]) {
                inst->markSrcRegReady(i);
            } else {
                if (scheduler->earlyScoreboard[src->flatIndex()]) {
                    inst->markSrcRegReady(i);
                }
                DPRINTF(Schedule, "[sn:%llu] src p%d add to depGraph\n", inst->seqNum, src->flatIndex());
#if GEM5_ENABLE_MATRIX
                if (inst->isMatrixInst()) {
                    DPRINTF(Schedule,
                            "Matrix depGraph insert [sn:%llu] iq=%s src%d "
                            "waiting on p%lu\n",
                            inst->seqNum, iqname, i, src->flatIndex());
                }
#endif
                subDepGraph[src->flatIndex()].push_back({i, inst});
                addToDepGraph = true;
            }
        }
    }

    // Admission is the load's sole elimination opportunity in the selective
    // mode. Later VL wakeups and addIfReady calls use the IssueQueue stage;
    // native memory replays do not repeat this insertion. Matching the source
    // slot preserves aliased true operands in this bucket.
    recordOldVdIgnore(tryIgnoreVectorOldVd(inst, true));
    if (!addToDepGraph) {
        assert(inst->readyToIssue());
    }


    /** For memory-related instructions, memory dependency prediction is
     * used to determine whether they can be out of order execution.
     * -- pass the dependency check: instruction can be schedule.
     * -- failed in dependency check: schedule in the store address be computered.
     */
    if (inst->isMemRef()) {
        // insert and check memDep
        scheduler->memDepUnit[inst->threadNumber].insert(
            inst, cpu->getDecode()->getBranchHistory(inst->threadNumber));
    } else {
        addIfReady(inst);
    }
}

void
IssueQue::insertNonSpec(const DynInstPtr& inst)
{
    DPRINTF(Schedule, "[sn:%llu] insertNonSpec into %s\n", inst->seqNum, iqname);
    inst->issueQue = this;
    if (inst->isMemRef()) {
        scheduler->memDepUnit[inst->threadNumber].insertNonSpec(inst);
    }
}

DynInstPtr
IssueQue::popReadyVectorInst()
{
    assert(vectorDelayedReadyQ.size() == vectorDelayedReadyQReplay.size());
    while (!vectorDelayedReadyQ.empty() && !vectorDelayedReadyQReplay.empty()) {
        auto inst = vectorDelayedReadyQ.front();
        vectorDelayedReadyQ.pop();
        vectorDelayedReadyQReplay.pop();

        if (!inst) {
            continue;
        }

        vectorReadyQSeqs.erase(inst->seqNum);

        if (inst->isSquashed()) {
            continue;
        }

        scheduleVectorReadyQEvent();
        return inst;
    }

    scheduleVectorReadyQEvent();
    return nullptr;
}

void
IssueQue::doCommit(const InstSeqNum seqNum, ThreadID tid)
{
    for (auto it = instList.begin(); it != instList.end();) {
        const auto &inst = *it;
        if (inst->threadNumber == tid && inst->seqNum <= seqNum) {
            assert(inst->isIssued());
            scheduler->fpForget(inst);
            vectorFixedIssueReadyTicks.erase(inst->seqNum);
            vectorReadyQSeqs.erase(inst->seqNum);
            eraseVectorSplitBlocker(inst->seqNum);
            it = instList.erase(it);
        } else {
            ++it;
        }
    }
    // while (!instList.empty() && instList.front()->seqNum <= seqNum) {
    //     assert(instList.front()->isIssued());
    //     vectorReadyQSeqs.erase(instList.front()->seqNum);
    //     instList.pop_front();
    // }
}

void
IssueQue::doSquash(SquashInfo squashInfo)
{
    for (auto it = instList.begin(); it != instList.end();) {
        if (((*it)->seqNum > squashInfo.squashSn) && ((*it)->threadNumber == squashInfo.squashTid)) {
            scheduler->fpCancel(*it, true);
            scheduler->fpForget(*it);
            vectorFixedIssueReadyTicks.erase((*it)->seqNum);
            if (!(*it)->isIssued()) {
                if (hasInstsCounter()) {
                    decInIQInstsCounter((*it)->threadNumber);
                }
                POPINST((*it));
                (*it)->setIssued();
            }
            if ((*it)->isScheduled() && (*it)->issueportid >= 0 && !opPipelined[(*it)->opClass()]) {
                releaseNonPipelinedPort(*it);
            }

            (*it)->setSquashedInIQ();
            (*it)->setCanCommit();
            (*it)->clearScheduled();
            (*it)->setCancel();
            vectorReadyQSeqs.erase((*it)->seqNum);
            eraseVectorSplitBlocker((*it)->seqNum);
            it = instList.erase(it);
            assert(instList.size() >= instNum);
        } else {
            it++;
        }
    }

    for (auto it = vectorFixedIssueQ.begin();
         it != vectorFixedIssueQ.end();) {
        const auto& inst = it->second;
        if (inst->threadNumber == squashInfo.squashTid &&
            inst->seqNum > squashInfo.squashSn) {
            ++iqstats->vectorFixedIssueSquashedInsts;
            DPRINTF(VectorFixedTiming,
                    "stage=issue event=squash sn=%llu pc=%#lx\n",
                    inst->seqNum, inst->pcState().instAddr());
            it = vectorFixedIssueQ.erase(it);
        } else {
            ++it;
        }
    }
    scheduleFixedVectorIssueEvent();
    for (int i = 0; i <= getIssueStages(); i++) {
        int size = inflightIssues[-i].size;
        for (int j = 0; j < size; j++) {
            auto& inst = inflightIssues[-i].insts[j];
            if (inst && inst->isSquashed() && (inst->threadNumber == squashInfo.squashTid)) {
                inst = nullptr;
            }
        }
    }

    // clear in depGraph
    for (auto& entrys : subDepGraph) {
        for (auto it = entrys.begin(); it != entrys.end();) {
            if ((*it).second->isSquashed() && ((*it).second->threadNumber == squashInfo.squashTid)) {
                it = entrys.erase(it);
            } else {
                it++;
            }
        }
    }

    scheduleVectorReadyQEvent();
}

void
IssueQue::incInIQInstsCounter(ThreadID tid)
{
    if (instsCounter) {
        instsCounter->incCounter(tid);
        DPRINTF(Schedule, "Thread %d: incInIQInstsCounter to %d\n", tid, instsCounter->getCounter(tid));
    }
    if (iqstats) {
        iqstats->instsNum[tid]++;
    }
}

void
IssueQue::decInIQInstsCounter(ThreadID tid)
{
    if (instsCounter) {
        instsCounter->decCounter(tid);
        DPRINTF(Schedule, "Thread %d: decInIQInstsCounter to %d\n", tid, instsCounter->getCounter(tid));
    }
}

Scheduler::SpecWakeupCompletion::SpecWakeupCompletion(const DynInstPtr& inst, IssueQue* to,
                                                      PendingWakeEventsType* owner)
    : Event(Stat_Event_Pri, AutoDelete), inst(inst), owner(owner), to_issue_queue(to), attempt(inst->fpWakeAttempt)
{
}

void
Scheduler::SpecWakeupCompletion::process()
{
    // Reject stale notifications even when FP speculative wakeup is disabled.
    if (!inst->isSquashed() && !inst->canceled() &&
        inst->fpWakeAttempt == attempt) {
        to_issue_queue->wakeUpDependents(inst, true);
    }
    auto it = owner->find(inst->seqNum);
    if (it != owner->end()) {
        it->second.erase(this);
        if (it->second.empty())
            owner->erase(it);
    }
}

const char*
Scheduler::SpecWakeupCompletion::description() const
{
    return "Spec wakeup completion";
}

Scheduler::SchedulerStats::SchedulerStats(statistics::Group* parent)
    : statistics::Group(parent),
      ADD_STAT(fpM2Hits, statistics::units::Count::get(), "FP M2 source wakes"),
      ADD_STAT(fpM4Hits, statistics::units::Count::get(), "FP M4 addend wakes"),
      ADD_STAT(fpM4ArbFailed, statistics::units::Count::get(), "FP M4 endpoint arbitration losses"),
      ADD_STAT(fpConfirmFailed, statistics::units::Count::get(), "FP confirmation failures before IQ release"),
      ADD_STAT(fpRetries, statistics::units::Count::get(), "FP local replay attempts"),
      ADD_STAT(fpOutputConflicts, statistics::units::Count::get(), "FP output reservation conflicts"),
      ADD_STAT(fpStatePeak, statistics::units::Count::get(), "Peak live FP instruction records"),
      ADD_STAT(exec_stall_cycle, "SUM(OpsExecuted[= FEW])"),
      ADD_STAT(memstall_any_load,
               "Cycles with no uops executed and at least X in-flight load that is not completed yet"),
      ADD_STAT(memstall_any_store, "Cycles with few uops executed and no more stores can be issued"),
      ADD_STAT(memstall_l1miss,
               "Cycles with no uops executed and at least X in-flight load that has missed the L1-cache"),
      ADD_STAT(memstall_l2miss,
               "Cycles with no uops executed and at least X in-flight load that has missed the L2-cache"),
      ADD_STAT(memstall_l3miss,
               "Cycles with no uops executed and at least X in-flight load that has missed the L3-cache"),
      ADD_STAT(lldpWakeups, statistics::units::Count::get(),
               "IQ source operands successfully woken"),
      ADD_STAT(lldpChains, statistics::units::Count::get(),
               "Complete load-arithmetic-load dependency chains"),
      ADD_STAT(lldpSingleSrcImmediateArithmetic,
               statistics::units::Count::get(),
               "Single-source immediate occurrences summed over complete LLDP chains"),
      ADD_STAT(lldpDualSrcRegisterArithmetic,
               statistics::units::Count::get(),
               "Dual-register occurrences summed over complete LLDP chains"),
      ADD_STAT(lldpChainLengths, statistics::units::Count::get(),
               "Complete LLDP chains by length"),
      ADD_STAT(lldpArithmeticTypes, statistics::units::Count::get(),
               "Arithmetic operation classes in LLDP chains"),
      ADD_STAT(vectorSemanticTimingInsts, statistics::units::Count::get(),
               "Vector data uops admitted with semantic FU timing"),
      ADD_STAT(vectorSemanticTimingResultCycles, statistics::units::Cycle::get(),
               "Sum of semantic FU-input to result cycles at admission"),
      ADD_STAT(vectorRfBlocked, statistics::units::Count::get(),
               "Selected attempts rejected by vector RF slots"),
      ADD_STAT(vectorRfReadSlots, statistics::units::Count::get(),
               "Attempted physical vector source-slot reads"),
      ADD_STAT(vectorRfForwardSources, statistics::units::Count::get(),
               "Sources supplied by recent-result bypass"),
      ADD_STAT(vectorVlReadSlots, statistics::units::Count::get(),
               "Selected VL RF read attempts"),
      ADD_STAT(vectorVlReadBlocked, statistics::units::Count::get(),
               "Selected attempts rejected by a shared VL read slot"),
      ADD_STAT(vectorKeepVlGrants, statistics::units::Count::get(),
               "Keep-VL VSET VFEX grants"),
      ADD_STAT(vectorKeepVlWritebacks, statistics::units::Count::get(),
               "Keep-VL VSET physical VL writebacks"),
      ADD_STAT(vectorWbIssueBlocked, statistics::units::Count::get(),
               "Selected attempts rejected by future vector WB"),
      ADD_STAT(vectorWbResultBlocked, statistics::units::Count::get(),
               "Vector results retried for a shared WB port"),
      ADD_STAT(vectorWbGrants, statistics::units::Count::get(),
               "Actual vector WB port grants"),
      ADD_STAT(vectorOperandStageInsts, statistics::units::Count::get(),
               "First preparations including vector operand stages"),
      ADD_STAT(vectorFixedFuStarts, statistics::units::Count::get(),
               "Actual fixed vector FU starts by shared physical unit"),
      ADD_STAT(vectorFixedFuBlocked, statistics::units::Count::get(),
               "Selected fixed vector grants blocked by semantic type"),
      ADD_STAT(vectorFixedFuGrants, statistics::units::Count::get(),
               "Accepted shared fixed vector FU launch reservations"),
      ADD_STAT(vectorFixedFuCanceledGrants, statistics::units::Count::get(),
               "Fixed FU reservations removed by cancel or native retry"),
      ADD_STAT(vectorFixedFuSquashedGrants, statistics::units::Count::get(),
               "Fixed FU reservations removed by squash"),
      ADD_STAT(vectorDivideAdmissions, statistics::units::Count::get(),
               "Shared vector divider execution/input reservation grants"),
      ADD_STAT(vectorDivideStarts, statistics::units::Count::get(),
               "Actual FU starts from shared integer/FP divide/sqrt resources"),
      ADD_STAT(vectorDivideInputWaitCycles, statistics::units::Cycle::get(),
               "Cycles with a nominal-ready divider waiting in its input slot"),
      ADD_STAT(vectorDivideExecutionBusyCycles, statistics::units::Cycle::get(),
               "Resource cycles from actual FU take through result handshake, "
               "excluding the next ready edge; summed across shared units"),
      ADD_STAT(vectorDivideCanceledReservations, statistics::units::Count::get(),
               "Divider reservations physically removed by cancellation, once per owner"),
      ADD_STAT(vectorDivideSquashedReservations, statistics::units::Count::get(),
               "Divider reservations physically removed by squash, once per owner"),
      ADD_STAT(vectorDivideBusyBlocked, statistics::units::Count::get(),
               "Selected vector divider attempts blocked by occupied tokens"),
      ADD_STAT(vectorDivideOperandBlocked, statistics::units::Count::get(),
               "Selected vector divider attempts waiting for actual operand values"),
      ADD_STAT(vectorVlsuFrontAdmissions, statistics::units::Count::get(),
               "Shared vector load/store first frontend grants"),
      ADD_STAT(vectorVlsuFrontBlocked, statistics::units::Count::get(),
               "Shared frontend lane, depth or headroom rejections"),
      ADD_STAT(vectorVlsuWatermarkBlocked, statistics::units::Count::get(),
               "New load grants blocked by merge watermark or ordered head rule"),
      ADD_STAT(vectorVlsuReplayBypasses, statistics::units::Count::get(),
               "Native vector replay arrivals bypassing paid split preparation"),
      ADD_STAT(vectorVlsuNativeStarts, statistics::units::Count::get(),
               "First vector frontend owners consumed by native memory"),
      ADD_STAT(vectorVlsuNativeBlocked, statistics::units::Count::get(),
               "Ready frontend checks rejected by occupied native memory ports"),
      ADD_STAT(vectorVlsuFrontCanceled, statistics::units::Count::get(),
               "Frontend reservations canceled or squashed before native start"),
      ADD_STAT(vectorVlsuFrontOccupancy, statistics::units::Count::get(),
               "Sum of shared load/store frontend scheduling/preparation occupancy"),
      ADD_STAT(vectorUnitStrideLoadAdmissions, statistics::units::Count::get(),
               "First unit-stride vector load admission quota grants"),
      ADD_STAT(vectorUnitStrideLoadAdmissionBlocked,
               statistics::units::Count::get(),
               "Selected unit-stride vector load attempts blocked by shared quota"),
      ADD_STAT(vectorUnitStrideLoadEarlyWakeupsSuppressed,
               statistics::units::Count::get(),
               "Native early wakeups suppressed for response-staged vector loads")
{
    vectorFixedFuStarts.init(4);
    for (unsigned i = 0; i < 4; ++i)
        vectorFixedFuStarts.subname(i, csprintf("VFEX%u", i));
    vectorFixedFuBlocked.init(13);
    const char* fixed_fu_names[] = {"none", "int_alu", "int_mul", "permute",
        "misc", "fp_alu", "fp_mul_fma", "fp_convert", "fp_exp",
        "int_div", "fp_div", "fp_sqrt", "keep_vl"};
    for (unsigned i = 0; i < 13; ++i)
        vectorFixedFuBlocked.subname(i, fixed_fu_names[i]);
    lldpChainLengths.init(1, 64, 1).flags(statistics::nozero);
    lldpArithmeticTypes.init(5).flags(statistics::nozero);
    const char *names[] = {"add_sub", "shift", "logic", "mul_div", "other"};
    for (unsigned i = 0; i < 5; ++i)
        lldpArithmeticTypes.subname(i, names[i]);
}

bool
Scheduler::disp_policy::operator()(IssueQue* a, IssueQue* b) const
{
    // initNum smaller first
    int p0 = *a->instNumClassify[disp_op];
    int p1 = *b->instNumClassify[disp_op];
    return p0 < p1;
}

Scheduler::Scheduler(const SchedulerParams& params)
    : SimObject(params),
      old_disp(params.useOldDisp),
      intRegfileBanks(params.intRegfileBanks),
      stats(this),
      issueQues(params.IQs),
      enableFpSpecWakeup(params.enableFpSpecWakeup),
      enableFpDivSqrtPipelining(params.enableFpDivSqrtPipelining)
{
    dispTable.resize(MaxThreads, std::vector<IQGroup>(enums::OpClass::Num_OpClass));
    opExecTimeTable.resize(enums::OpClass::Num_OpClass, 1);
    opPipelined.resize(enums::OpClass::Num_OpClass, false);

    boost::dynamic_bitset<> opChecker(enums::Num_OpClass, 0);
    std::vector<int> rdRfportChecker(MAXVAL_TYPEPORTID, 0);
    std::vector<int> wrRfportChecker(MAXVAL_TYPEPORTID, 0);
    int maxRdTypePortId = 0;
    int maxWrTypePortId = 0;
    int nextLoadPipeId = 0;
    for (int i = 0; i < issueQues.size(); i++) {
        issueQues[i]->setIQID(i);
        xsaiVectorBanks |= issueQues[i]->xsaiVectorFirstUnit >= 0;
        issueQues[i]->scheduler = this;
        combinedFus += issueQues[i]->outports;
        if (params.enableIntDivInputBuffer &&
            issueQues[i]->readyQclassify[IntDivOp] &&
            !issueQues[i]->opPipelined[IntDivOp]) {
            issueQues[i]->intDivPorts.resize(issueQues[i]->outports);
        }

        unsigned iq_load_ports = 0;
        unsigned iq_store_ports = 0;
        for (const auto& opbits : issueQues[i]->portFuDescs) {
            bool is_load = false;
            bool is_store = opbits.test(StoreDataOp);
            for (int op = static_cast<int>(MemReadOp);
                 op <= static_cast<int>(VectorWholeRegisterLoadOp); ++op) {
                if (opbits.test(op)) {
                    is_load = true;
                    break;
                }
            }
            for (int op = static_cast<int>(MemWriteOp);
                 op <= static_cast<int>(VectorWholeRegisterStoreOp); ++op) {
                if (opbits.test(op)) {
                    is_store = true;
                    break;
                }
            }
            if (is_load) {
                ++iq_load_ports;
            }
            if (is_store) {
                ++iq_store_ports;
            }
        }
        panic_if(iq_load_ports != static_cast<unsigned>(issueQues[i]->numLoadPipe),
                 "%s: derived load ports (%u) != IssueQue load pipes (%d)\n",
                 issueQues[i]->getName(), iq_load_ports,
                 issueQues[i]->numLoadPipe);
        if (iq_load_ports > 0) {
            issueQues[i]->loadPipeId = nextLoadPipeId++;
        }
        loadPipeCount += iq_load_ports;
        storePipeCount += iq_store_ports;
        panic_if(issueQues[i]->fuDescs.size() == 0, "Empty config IssueQue: " + issueQues[i]->getName());
        std::bitset<Num_OpClasses> registeredOpClasses;
        for (auto fu : issueQues[i]->fuDescs) {
            for (auto op : fu->opDescList) {
                opExecTimeTable[op->opClass] = op->opLat;
                opPipelined[op->opClass] = op->pipelined;
                if (!registeredOpClasses.test(op->opClass)) {
                    if (params.enableSpMT) {
                        dispTable[i % 2][op->opClass].push_back(issueQues[i]);
                    } else {
                        for (int j = 0; j < MaxThreads; j++) {
                            dispTable[j][op->opClass].push_back(issueQues[i]);
                        }
                    }
                    registeredOpClasses.set(op->opClass);
                }
                opChecker.set(op->opClass);
            }
        }

        // read port check
        for (auto& rfTypePortId : issueQues[i]->intRdRfTPI) {
            for (auto& typePortId : rfTypePortId) {
                maxRdTypePortId = std::max(maxRdTypePortId, typePortId.first);
                rdRfportChecker[typePortId.first] += 1;
            }
        }
        for (auto& rfTypePortId : issueQues[i]->fpRdRfTPI) {
            for (auto& typePortId : rfTypePortId) {
                maxRdTypePortId = std::max(maxRdTypePortId, typePortId.first);
                rdRfportChecker[typePortId.first] += 1;
            }
        }
#if GEM5_ENABLE_MATRIX
        for (auto& rfTypePortId : issueQues[i]->rMiscRdRfTPI) {
            for (auto& typePortId : rfTypePortId) {
                maxRdTypePortId = std::max(maxRdTypePortId, typePortId.first);
                rdRfportChecker[typePortId.first] += 1;
            }
        }
#endif

        // write port check
        for (auto& rfTypePortId : issueQues[i]->intWrRfTPI) {
            for (auto& typePortId : rfTypePortId) {
                maxWrTypePortId = std::max(maxWrTypePortId, typePortId.first);
                wrRfportChecker[typePortId.first] += 1;
            }
        }
#if GEM5_ENABLE_MATRIX
        for (auto& rfTypePortId : issueQues[i]->rMiscWrRfTPI) {
            for (auto& typePortId : rfTypePortId) {
                maxWrTypePortId = std::max(maxWrTypePortId, typePortId.first);
                wrRfportChecker[typePortId.first] += 1;
            }
        }
#endif
    }

    // check whether equality
    if (params.enableSpMT) {
        for (auto opClass = 0; opClass < enums::OpClass::Num_OpClass; opClass++) {
            bool check_fail = false;
            if (dispTable[0][opClass].size() != dispTable[1][opClass].size()) {
                check_fail = true;
            }
            for (int j = 0; j < dispTable[0][opClass].size() && !check_fail; j++) {
                if (dispTable[0][opClass][j]->getId() + 1 != dispTable[1][opClass][j]->getId()) {
                    check_fail = true;
                    break;
                }
            }
            if (check_fail) {
                std::string tid0_str, tid1_str;
                for (size_t k = 0; k < dispTable[0][opClass].size(); k++) {
                    tid0_str += std::to_string(dispTable[0][opClass][k]->getId()) + " ";
                }
                for (size_t k = 0; k < dispTable[1][opClass].size(); k++) {
                    tid1_str += std::to_string(dispTable[1][opClass][k]->getId()) + " ";
                }
                panic("unexpected dispTable in opClass:%d, tid0 IQs: [%s], tid1 IQs: [%s]\n",
                        opClass, tid0_str.c_str(), tid1_str.c_str());
            }
        }
    }

    DPRINTF(Schedule, "Derived LSQ pipes from scheduler: load=%u store=%u\n",
            loadPipeCount, storePipeCount);
    maxRdTypePortId += 1;
    maxWrTypePortId += 1;
    assert(maxRdTypePortId <= MAXVAL_TYPEPORTID);
    assert(maxWrTypePortId <= MAXVAL_TYPEPORTID);

    rdRfPortOccupancy.resize(intRegfileBanks);
    for (int i = 0; i < intRegfileBanks; i++) {
        rdRfPortOccupancy[i].resize(maxRdTypePortId, {nullptr, 0});
    }
    wrRfPortOccupancy.resize(maxWrTypePortId, {nullptr, 0, 0});


    // dispatch distance counter allocate
    dispOpdist.resize(MaxThreads,
                      std::vector<uint8_t*>(Num_OpClasses, nullptr));
    // Keep counter addresses stable when SpMT allocates two per group.
    totalDispCounter.reserve(Num_OpClasses * (params.enableSpMT ? 2 : 1));
    std::vector<std::vector<OpClass>> reuse_table;
    std::vector<int> reuse_group(Num_OpClasses, -1);
    for (int i = 0; i < Num_OpClasses; i++) {
        bool counter_reuse = false;
        int reuse_op = 0;
        for (int j = 0; j < i; j++) {
            if (dispTable[0][i] == dispTable[0][j]) {
                counter_reuse = true;
                reuse_op = j;  // op "i" can reuse the "j" counter
                break;
            }
        }

        if (counter_reuse && dispOpdist[0][reuse_op]) {
            for (int tid = 0; tid < MaxThreads; tid++) {
                dispOpdist[tid][i] = dispOpdist[tid][reuse_op];
            }
            assert(reuse_group[reuse_op] != -1);
            reuse_group[i] = reuse_group[reuse_op];
        } else {
            if (params.enableSpMT) {
                totalDispCounter.push_back(0);
                dispOpdist[0][i] = &totalDispCounter.back();
                totalDispCounter.push_back(0);
                dispOpdist[1][i] = &totalDispCounter.back();
            } else {
                totalDispCounter.push_back(0);
                for (int tid = 0; tid < MaxThreads; tid++) {
                    dispOpdist[tid][i] = &totalDispCounter.back();
                }
            }
            reuse_group[i] = reuse_table.size();
            reuse_table.push_back(std::vector<OpClass>());
        }
        reuse_table[reuse_group[i]].push_back((OpClass)i);
    }

    for (auto it : reuse_table) {
        std::cout << "Dispatch Grouping: ";
        for (auto op : it) {
            std::cout << enums::OpClassStrings[op] << " ";
        }
        std::cout << std::endl;
    }

    // Set TX dynamic read port optimization for all IssueQues
    setMainRdpOpt(params.enableMainRdpOpt);

    if (opChecker.count() != enums::Num_OpClass) {
        for (int i = 0; i < enums::Num_OpClass; i++) {
            if (!opChecker[i]) {
                warn("No config for opClass: %s\n", enums::OpClassStrings[i]);
            }
        }
    }

    wakeMatrix.resize(issueQues.size());
    auto findIQbyname = [this](std::string name) -> IssueQue* {
        IssueQue* ret = nullptr;
        for (auto it : this->issueQues) {
            if (it->getName().compare(name) == 0) {
                if (ret) {
                    panic("has duplicate IQ name: %s\n", name);
                }
                ret = it;
            }
        }
        warn_if(!ret, "can't find IQ by name: %s\n", name);
        return ret;
    };
    if (params.xbarWakeup) {
        for (auto srcIQ : issueQues) {
            for (auto dstIQ : issueQues) {
                wakeMatrix[srcIQ->getId()].push_back(dstIQ);
                DPRINTF(Schedule, "build wakeup channel: %s -> %s\n", srcIQ->getName(), dstIQ->getName());
            }
        }
    } else {
        for (auto it : params.specWakeupNetwork) {
            for (auto src : it->srcIQs) {
                auto srcIQ = findIQbyname(src);
                if (srcIQ) {
                    for (auto dstIQname : it->dstIQs) {
                        auto dstIQ = findIQbyname(dstIQname);
                        if (dstIQ) {
                            wakeMatrix[srcIQ->getId()].push_back(dstIQ);
                            DPRINTF(Schedule, "build wakeup channel: %s -> %s\n", srcIQ->getName(), dstIQ->getName());
                        }
                    }
                }
            }
        }
    }

    for (int i = 0; i < MaxThreads; i++) {
        assert(dispTable[i][MemWriteOp].size() == dispTable[i][StoreDataOp].size());
    }

    dispSeqVec.resize(64);
}

/** Connect the CPU, LSQ, and IEW stage and initialize issue-queue CPU bindings. */
void
Scheduler::setCPU(CPU* cpu, LSQ* lsq, IEW* iew)
{
    this->cpu = cpu;
    this->lsq = lsq;
    this->iew = iew;
    const auto& cpuParams =
        dynamic_cast<const BaseO3CPUParams&>(cpu->params());
    smtIQPolicy = cpuParams.smtIQPolicy;
    enableVectorVlsuFrontend = cpuParams.enableVectorVlsuFrontend;
    vectorLoadMergeAtSplit = cpuParams.vectorLoadMergeAtSplit;
    fatal_if(vectorLoadMergeAtSplit && (!enableVectorVlsuFrontend ||
             !cpuParams.vectorMergeBufferEntries ||
             cpuParams.vectorVlsuSplitLatency < Cycles(1)),
             "Split-stage load allocation requires a VLSU front, merge slots "
             "and at least one split cycle");
    if (enableVectorVlsuFrontend) {
        panic_if(!cpuParams.vectorMergeBufferEntries ||
                 !cpuParams.vectorVlsuIssueWidth ||
                 !cpuParams.vectorVlsuOldestReserve ||
                 cpuParams.vectorVlsuOldestReserve > cpuParams.vectorVlsuLoadEntries ||
                 cpuParams.vectorVlsuOldestReserve > cpuParams.vectorVlsuStoreEntries,
                 "Shared vector VLSU requires merge and bounded nonzero lane/depth/headroom");
        panic_if(cpuParams.vectorAddressPrepareDelay != Cycles(0) ||
                 cpuParams.vectorLoadIssueDelay != Cycles(0) ||
                 cpuParams.vectorStoreIssueDelay != Cycles(0),
                 "Shared VLSU cannot overlap legacy fixed vector issue delays");
        vectorVlsuIssueWidth = cpuParams.vectorVlsuIssueWidth;
        vectorVlsuLoadLowWatermark = cpuParams.vectorVlsuLoadLowWatermark;
        vectorVlsuSplitLatency = cpuParams.vectorVlsuSplitLatency;
        vectorVlsuFront = std::make_unique<VectorVlsuFront<DynInstPtr>>(
            cpuParams.vectorVlsuLoadEntries, cpuParams.vectorVlsuStoreEntries,
            vectorVlsuIssueWidth, cpuParams.vectorVlsuOldestReserve);
        vectorVlsuNativeBudget = std::make_unique<VectorVlsuNativeBudget>(
            loadPipeCount, storePipeCount, vectorVlsuIssueWidth);
    }
    enableVectorRfSharing = cpuParams.enableVectorRfSharing;
    enableVectorVlSharing = cpuParams.enableVectorVlSharing;
    panic_if(enableVectorVlSharing && !enableVectorRfSharing,
             "VL read sharing requires vector RF sharing");
    enableVectorWbSharing = cpuParams.enableVectorWbSharing;
    vectorVlsuOperandStages = cpuParams.vectorVlsuOperandStages;
    panic_if((enableVectorRfSharing || enableVectorWbSharing) &&
             !cpuParams.enableVectorFixedFuSharing,
             "Vector datapath sharing requires semantic fixed-FU identity");
    panic_if(enableVectorWbSharing &&
             (cpuParams.vectorArithResultToWritebackDelay != Cycles(1) ||
              cpuParams.vectorMemResultToWritebackDelay != Cycles(1)),
             "Vector WB sharing requires the validated result-to-WB1 boundary");
    panic_if(vectorVlsuOperandStages > Cycles(0) && !enableVectorVlsuFrontend,
             "Vector operand stages require shared bounded VLSU");
    enableVectorFixedFuSharing = cpuParams.enableVectorFixedFuSharing;
    if (xsaiVectorBanks) {
        panic_if(!enableVectorFixedFuSharing || !cpuParams.enableVectorSemanticTiming,
                 "XSAI vector banks require fixed and iterative vector timing");
        unsigned connected = 0;
        for (auto* iq : issueQues) {
            const unsigned mask = iq->xsaiVectorBankMask();
            if (!mask) continue;
            panic_if((connected & mask) || iq->getIssueStages() != 3,
                     "%s: invalid XSAI vector unit connection", iq->getName());
            connected |= mask;
        }
        panic_if(connected != 0x1f, "XSAI requires VFEX0 through VFEX4");
    } else if (enableVectorFixedFuSharing) {
        unsigned vector_iqs = 0;
        for (auto* iq : issueQues) {
            if (iq->iqname.rfind("vecIQ", 0) != 0) continue;
            ++vector_iqs;
            panic_if(iq->getIssueStages() != 3 || iq->outports != 1,
                     "Shared fixed vector FUs require native one-port, three-stage vector IQs");
        }
        panic_if(vector_iqs != 4,
                 "Shared fixed vector FUs require the retained four native vector IQs");
    }
    enableVectorSemanticTiming = cpuParams.enableVectorSemanticTiming;
    panic_if(enableVectorSemanticTiming &&
             (!cpuParams.vectorDivideUnits ||
              cpuParams.vectorDivideInputEntries > 1),
             "Semantic vector timing requires divider units and 0/1 input entries");
    vectorDivideResources.clear();
    if (enableVectorSemanticTiming) {
        vectorDivideResources.reserve(cpuParams.vectorDivideUnits);
        for (unsigned i = 0; i < cpuParams.vectorDivideUnits; ++i)
            vectorDivideResources.emplace_back(1 + cpuParams.vectorDivideInputEntries);
    }
    vectorArithCompletionDelay = cpuParams.vectorArithCompletionDelay;
    vectorUnitStrideLoadIssueWidth = cpuParams.vectorUnitStrideLoadIssueWidth;
    delayVectorUnitStrideLoadWakeup =
        cpuParams.vectorUnitStrideLoadResponseDelay > Cycles(0);
    vectorUnitStrideLoadAdmissions = 0;
    vectorUnitStrideLoadAdmissionTick = curTick();
    enableSpMT = cpuParams.enableSpMT;
    if (enableSpMT) {
        panic_if(cpuParams.numThreads != 2,
                 "enableSpMT requires exactly two hardware threads, got %u",
                 cpuParams.numThreads);
        panic_if(cpuParams.numPhysIntRegs % 2 != 0,
                 "enableSpMT requires an even number of integer physical "
                 "registers, got %u", cpuParams.numPhysIntRegs);
        panic_if((cpuParams.numPhysIntRegs / intRegfileBanks) % 2 != 0,
                 "enableSpMT requires an even number of integer physical "
                 "registers per bank, got %u", 
                 cpuParams.numPhysIntRegs / intRegfileBanks);
        spmtIntRegsPerThread = cpuParams.numPhysIntRegs / 2;
    }
    panic_if(enableFpSpecWakeup &&
                 (opExecTimeTable[FloatMultOp] != 3 ||
                  opExecTimeTable[FloatMultAccOp] != 4 ||
                  !opPipelined[FloatMultOp] || !opPipelined[FloatMultAccOp]),
             "FP speculative wakeup requires three-cycle pipelined FMUL and "
             "four-cycle pipelined FMA");
    if (enableFpDivSqrtPipelining) {
        opPipelined[FloatDivOp] = true;
        opPipelined[FloatSqrtOp] = true;
    }
    for (auto it : issueQues) {
        if (enableFpDivSqrtPipelining) {
            // Keep IQ reservations and scheduler wakeups on the same policy.
            for (auto op : {FloatDivOp, FloatSqrtOp}) {
                if (it->readyQclassify[op]) {
                    it->opPipelined[op] = true;
                }
            }
        }
        panic_if(enableFpSpecWakeup && it->getIssueStages() != 2 &&
                     (it->readyQclassify[FloatMultOp] || it->readyQclassify[FloatMultAccOp] ||
                      it->readyQclassify[FloatAddOp] || it->readyQclassify[FloatDivOp] ||
                      it->readyQclassify[FloatCmpOp] || it->readyQclassify[FloatCvtOp] ||
                      it->readyQclassify[FloatMvOp] || it->readyQclassify[FloatMiscOp] ||
                      it->readyQclassify[FloatSqrtOp]),
                 "FP speculative wakeup requires two issue stages");
        it->stagedEnqueue = cpuParams.vectorIqStagedEnqueue &&
            (it->xsaiVectorFirstUnit == 0 || it->xsaiVectorFirstUnit == 2);
        fatal_if(it->stagedEnqueue && (it->inports != 2 || it->iqsize != 16),
                 "Staged vector enqueue requires the 2/2/12 XSAI bank layout");
        it->setCPU(cpu);
        it->selector->setparent(this, it);
    }
}

void
Scheduler::resetDepGraph(uint64_t numPhysRegs)
{
    scoreboard.resize(numPhysRegs, true);
    bypassScoreboard.resize(numPhysRegs, true);
    earlyScoreboard.resize(numPhysRegs, true);
    for (auto it : issueQues) {
        it->resetDepGraph(numPhysRegs);
    }
}

void
Scheduler::setAllScoreBoard(PhysRegIdPtr reg) {
    scoreboard[reg->flatIndex()] = true;
    bypassScoreboard[reg->flatIndex()] = true;
    earlyScoreboard[reg->flatIndex()] = true;
}

void
Scheduler::addToFU(const DynInstPtr& inst)
{
    if (isVectorVlsuInst(inst)) {
        if (!inst->vectorVlsuFrontStarted) {
            if (inst->isSquashed() || inst->canceled()) {
                cancelVectorVlsuFront(inst);
                return;
            }
            const Tick ready = cpu->clockEdge(vectorVlsuOperandStages +
                (vectorLoadMergeAtSplit && inst->isLoad() ? Cycles(0) :
                                                           vectorVlsuSplitLatency));
            panic_if(!vectorVlsuFront->arrive(inst->seqNum, ready,
                        inst->vectorVlsuFrontGeneration),
                     "Vector VLSU arrival without matching first reservation");
            if (vectorVlsuOperandStages > Cycles(0)) ++stats.vectorOperandStageInsts;
            DPRINTF(VectorFixedTiming, "stage=vlsu event=arrive sn=%llu "
                    "ready=%llu generation=%llu\n", inst->seqNum,
                    ready,
                    inst->vectorVlsuFrontGeneration);
            return;
        }
        ++stats.vectorVlsuReplayBypasses;
    }
    if (isSemanticVectorDivide(inst)) {
        if (inst->isSquashed()) {
            releaseVectorDivide(inst, false);
            return;
        }
        // This is the native nominal FU-arrival point. IQ accounting and
        // the scheduling pipeline have already been paid exactly once.
        inst->clearCancel();
        for (auto& resource : vectorDivideResources) {
            if (!resource.find(inst->seqNum)) continue;
            panic_if(!resource.arrive(inst->seqNum),
                     "Duplicate vector divider arrival [sn:%llu]", inst->seqNum);
            DPRINTF(Schedule, "[sn:%llu] shared vector divider input arrival\n",
                    inst->seqNum);
            pumpVectorDivides();
            return;
        }
        panic("Vector divider arrival without reservation [sn:%llu]", inst->seqNum);
    }
    forwardToFU(inst);
}

void
Scheduler::forwardToFU(const DynInstPtr& inst)
{
#if TRACING_ON
    inst->issueTick = curTick() - inst->fetchTick;
#endif
    inst->clearCancel();
    DPRINTF(Schedule, "%s [sn:%llu] add to FUs\n", enums::OpClassStrings[inst->opClass()], inst->seqNum);
    if (inst->isLoad() && !inst->isSquashed() && !inst->lldpIssued) {
        inst->lldpIssued = true;
        auto &meta = *inst->xsMeta;
        meta.instAddr = inst->pcState().instAddr();
        meta.lldpContext = inst->contextId();
        meta.lldpChain = inst->lldpChain;
        meta.lldpLoadImm = inst->staticInst->supportsLldp() ?
            inst->staticInst->getImm() : 0;
        const std::string name = inst->staticInst->getName();
        meta.lldpLoad = inst->staticInst->supportsLldp() &&
            !inst->isVector() && !inst->isFloating() &&
            !inst->isAtomic() && !inst->isLoadReserved();
        meta.lldpSize = (name == "ld" || name == "c_ld" || name == "c_ldsp") ? 8 :
            (name == "lw" || name == "lwu" || name == "c_lw" || name == "c_lwsp") ? 4 :
            (name == "lh" || name == "lhu") ? 2 : (name == "lb" || name == "lbu") ? 1 : 0;
        meta.lldpSigned = name == "lb" || name == "lh" || name == "lw" ||
            name == "c_lw" || name == "c_lwsp";
        meta.lldpLoad &= meta.lldpSize != 0;
        if (meta.lldpChain.valid)
            cpu->ppLldpDependenceTrain->notify(inst->xsMeta);
    }
    instsToFu.push_back({inst, inst->fpWakeAttempt});
}

void
Scheduler::tick()
{
    if (enableVectorRfSharing || enableVectorWbSharing)
        vectorDatapath.begin(static_cast<uint64_t>(cpu->ticksToCycles(curTick())));
    if (vectorVlsuFront) {
        stats.vectorVlsuFrontCanceled += vectorVlsuFront->removeIf(
            [](const auto &e) { return e.item->isSquashed() || e.item->canceled(); });
        if (vectorLoadMergeAtSplit) {
            vectorVlsuFront->advanceLoadStages(curTick(), cpu->clockEdge(Cycles(1)),
                cpu->clockEdge(vectorVlsuSplitLatency - Cycles(1)),
                [&](const DynInstPtr &inst) { return loadSplitReady(inst); },
                [&](const DynInstPtr &inst) { return cpu->getIEW()->admitVectorMerge(inst); });
        }
        stats.vectorVlsuFrontOccupancy += vectorVlsuFront->occupancy(true) +
                                          vectorVlsuFront->occupancy(false);
    }
    // IEW calls this before scheduleReadyInsts, so an already buffered input
    // enters real FU on the edge after its predecessor's result handshake.
    pumpVectorDivides();
    for (const auto& resource : vectorDivideResources) {
        if (resource.inputWaiting()) ++stats.vectorDivideInputWaitCycles;
        if (resource.executionBusy()) ++stats.vectorDivideExecutionBusyCycles;
    }
    if (enableVectorFixedFuSharing) planFixedVectorFuGrants();
    if (enableVectorRfSharing || enableVectorWbSharing) planVectorDatapath();
    // we need to update portBusy counter each cycle
    cpu->activateStage(CPU::IEWIdx);
    for (auto it : issueQues) {
        it->tick();
    }
}

/** Try late predictions, select and issue instructions, then record stall stats. */
void
Scheduler::issueAndSelect()
{
    fpProcessWakes();
    // must wait for all insts was issued
    iew->processLatePredictions();
    for (auto it : issueQues) {
        it->selectInst();
    }

    for (auto &it : rdRfPortOccupancy) {
        std::fill(it.begin(), it.end(), std::make_pair(nullptr, 0));
    }
    std::fill(wrRfPortOccupancy.begin(), wrRfPortOccupancy.end(), std::make_tuple(nullptr, 0, 0));

    for (auto iq : issueQues)
        iq->issueToFu();
    if (instsToFu.size() < intel_fewops) {
        stats.exec_stall_cycle++;
    }
    if (instsToFu.size() == 0) {
        int misslevel = lsq->anyInflightLoadsNotComplete();
        if (misslevel != 0)
            stats.memstall_any_load++;
        if ((misslevel & ((1 << 1) - 1)) == ((1 << 1) - 1))
            stats.memstall_l1miss++;
        if ((misslevel & ((1 << 2) - 1)) == ((1 << 2) - 1))
            stats.memstall_l2miss++;
        if ((misslevel & ((1 << 3) - 1)) == ((1 << 3) - 1))
            stats.memstall_l3miss++;
    } else if (instsToFu.size() < intel_fewops) {
        if (lsq->anyStoreNotExecute())
            stats.memstall_any_store++;
    }
}

unsigned
Scheduler::xsaiBankIndex(const IQGroup &iqs, const DynInstPtr &inst,
                         unsigned mask, unsigned lane) const
{
    // Each semantic FU class has one or two eligible physical outputs.
    // Rank by entries for that output; RTL picks the higher VFEX on a tie.
    std::array<unsigned, 2> eligible;
    unsigned size = 0;
    for (unsigned i = 0; i < iqs.size(); ++i) {
        auto *iq = iqs[i];
        if (!(iq->xsaiVectorBankMask() & mask))
            continue;
        if (iq->xsaiVectorFirstUnit == inst->xsaiDispatchUnit)
            return i;
        panic_if(size == eligible.size(),
                 "Too many banks for VFEX mask %#x", mask);
        eligible[size++] = i;
    }
    panic_if(inst->xsaiDispatchUnit >= 0 || !size,
             "Missing dispatch bank for VFEX mask %#x", mask);
    if (size == 2) {
        auto rank = [&](unsigned i) {
            auto *iq = iqs[i];
            const unsigned ports = mask & iq->xsaiVectorBankMask();
            assert(ports && !(ports & (ports - 1)));
            const unsigned port = (ports >> iq->xsaiVectorFirstUnit) - 1;
            return std::make_pair(iq->xsaiPortEntries[port],
                                  -iq->xsaiVectorFirstUnit);
        };
        if (rank(eligible[1]) < rank(eligible[0]))
            std::swap(eligible[0], eligible[1]);
    }
    const unsigned pick = eligible[lane % size];
    inst->xsaiDispatchUnit = iqs[pick]->xsaiVectorFirstUnit;
    return pick;
}

void
Scheduler::lookahead(std::deque<DynInstPtr>& insts)
{
    if (old_disp) {
        // donothing
    } else {
        std::fill(totalDispCounter.begin(), totalDispCounter.end(), 0);
        std::array<unsigned, 32> vectorGroupCount{};
        int i = 0;
        for (auto& it : insts) {
            auto& iqs = dispTable[it->threadNumber][it->opClass()];
            const unsigned mask = xsaiVectorBanks ? xsaiVectorUnitMask(it) : 0;
            if (mask) {
                dispSeqVec[i++] = xsaiBankIndex(iqs, it, mask,
                                               vectorGroupCount[mask]++);
                continue;
            }
            std::sort(iqs.begin(), iqs.end(), disp_policy(it->opClass()));
            if (it->isSplitStoreAddr()) {
                auto& iqs = dispTable[it->threadNumber][StoreDataOp];
                std::sort(iqs.begin(), iqs.end(), disp_policy(StoreDataOp));
            }

            auto& counter = *dispOpdist[it->threadNumber][it->opClass()];
            dispSeqVec[i] = counter % iqs.size();
            counter++;
            i++;
        }
    }
}

bool
Scheduler::ready(const DynInstPtr& inst, int disp_seq)
{
    ThreadID tid = inst->threadNumber;
    if (inst->staticInst->isSplitStoreAddr() &&
        !ready(StoreDataOp, tid, disp_seq)) {
        return false;
    }

    auto& iqs = dispTable[inst->threadNumber][inst->opClass()];
    assert(!iqs.empty());

    if (old_disp) [[unlikely]] {
        const unsigned mask = xsaiVectorBanks ? xsaiVectorUnitMask(inst) : 0;
        for (auto iq : iqs) {
            if ((!mask || (iq->xsaiVectorBankMask() & mask)) && iq->ready(tid)) {
                return true;
            }
        }
    } else {
        if (iqs[dispSeqVec.at(disp_seq)]->ready(tid)) {
            return true;
        }
    }

    DPRINTF(Schedule, "IQ not ready, opclass: %s\n", enums::OpClassStrings[inst->opClass()]);
    return false;
}

std::pair<int, uint8_t>
Scheduler::dispatchBlock(const DynInstPtr& inst, int disp_seq)
{
    const ThreadID tid = inst->threadNumber;
    const OpClass op = inst->isSplitStoreAddr() &&
        !ready(StoreDataOp, tid, disp_seq) ? StoreDataOp : inst->opClass();
    const auto& iqs = dispTable[tid][op];
    IssueQue* selected = old_disp ? nullptr : iqs[dispSeqVec.at(disp_seq)];
    uint8_t flags = 0;
    const unsigned mask = xsaiVectorBanks ? xsaiVectorUnitMask(inst) : 0;
    for (auto iq : iqs) {
        if (mask && !(iq->xsaiVectorBankMask() & mask)) continue;
        if (selected && iq != selected) {
            if (iq->ready(tid)) {
                flags |= Dip::IQReadyPeer;
            }
            continue;
        }
        uint8_t gates = 0;
        if (iq->instNumInsert >= iq->inports) gates |= Dip::IQInports;
        if (iq->instNum >= iq->iqsize) gates |= Dip::IQEntries;
        if (iq->replayQ.size() > iq->replayQsize) gates |= Dip::IQReplay;
        if (!gates && !iq->ready(tid)) gates |= Dip::IQQuota;
        flags |= gates;
    }
    return {selected ? selected->getId() : -1, flags};
}

bool
Scheduler::ready(OpClass op, ThreadID tid, int disp_seq)
{
    auto& iqs = dispTable[tid][op];
    assert(!iqs.empty());

    if (old_disp) {
        for (auto iq : iqs) {
            if (iq->ready(tid)) {
                return true;
            }
        }
    } else {
        if (iqs[dispSeqVec.at(disp_seq)]->ready(tid)) {
            return true;
        }
    }

    DPRINTF(Schedule, "IQ not ready, opclass: %s\n", enums::OpClassStrings[op]);
    return false;
}

DynInstPtr
Scheduler::getInstByDstReg(RegIndex flatIdx, ThreadID tid,
                           InstSeqNum consumerSeqNum)
{
    DynInstPtr candidate = nullptr;

    for (auto iq : issueQues) {
        for (auto &inst : iq->instList) {
            if (inst->threadNumber != tid || inst->seqNum >= consumerSeqNum) {
                continue;
            }
            for (int i = 0; i < inst->numDestRegs(); i++) {
                if (inst->renamedDestIdx(i)->flatIndex() != flatIdx) {
                    continue;
                }
                if (!candidate || inst->seqNum > candidate->seqNum) {
                    candidate = inst;
                }
            }
        }
    }

    return candidate;
}

// Shared first-admission VLSU front. Native replay has already paid split.
bool
Scheduler::isVectorVlsuInst(const DynInstPtr &inst) const
{
    if (!enableVectorVlsuFrontend || !inst || !inst->isMemRef()) return false;
    const auto op = inst->opClass();
    return (op >= enums::VectorUnitStrideLoad &&
            op <= enums::VectorWholeRegisterLoad) ||
           (op >= enums::VectorUnitStrideStore &&
            op <= enums::VectorWholeRegisterStore);
}

bool
Scheduler::vectorVlsuActualHead(const DynInstPtr &inst) const
{
    const bool load = inst->isLoad();
    const auto tid = inst->threadNumber;
    if (load ? lsq->lqEmpty(tid) : lsq->sqEmpty(tid)) return false;
    const auto &head = lsq->getLSQHeadInst(tid, load);
    return head && head->seqNum == inst->seqNum;
}

bool
Scheduler::loadSplitReady(const DynInstPtr &inst)
{
    const bool oldest = vectorVlsuActualHead(inst);
    const auto *si = static_cast<const RiscvISA::RiscvStaticInst *>(
        inst->staticInst.get());
    const bool ordered = ((uint32_t(si->machInst) >> 26) & 3) == 3;
    const unsigned free = cpu->getIEW()->vectorMergeFree(inst->isLoad());
    // A canceled first issue can retain a merge credit. Count that existing
    // owner once; it requires frontend preparation again, but no new credit.
    const bool owns_merge = cpu->getIEW()->hasVectorMerge(inst->seqNum);
    if (inst->isLoad() && !owns_merge &&
        vectorVlsuLoadBlocked(free, vectorVlsuLoadLowWatermark, ordered, oldest)) {
        ++stats.vectorVlsuWatermarkBlocked;
        DPRINTF(VectorFixedTiming, "stage=vlsu event=block sn=%llu "
                "reason=%s oldest=%u free=%u watermark=%u\n", inst->seqNum,
                ordered ? "ordered" : "watermark", oldest, free,
                vectorVlsuLoadLowWatermark);
        return false;
    }
    return true;
}

bool
Scheduler::admitVectorVlsuFront(const DynInstPtr &inst)
{
    if (!isVectorVlsuInst(inst) || inst->vectorVlsuFrontStarted ||
        vectorVlsuFront->contains(inst->seqNum)) return true;
    if (inst->isLoad() && !vectorLoadMergeAtSplit && !loadSplitReady(inst))
        return false;
    const bool oldest = vectorVlsuActualHead(inst);
    if (!vectorVlsuFront->canReserve(inst->seqNum, inst->isLoad(),
                                     curTick(), oldest)) {
        ++stats.vectorVlsuFrontBlocked;
        DPRINTF(VectorFixedTiming, "stage=vlsu event=block sn=%llu "
                "reason=front oldest=%u load=%u used=%u\n", inst->seqNum,
                oldest, inst->isLoad(), vectorVlsuFront->occupancy(inst->isLoad()));
        return false;
    }
    return true;
}

void
Scheduler::commitVectorVlsuFront(const DynInstPtr &inst)
{
    if (!isVectorVlsuInst(inst) || inst->vectorVlsuFrontStarted ||
        vectorVlsuFront->contains(inst->seqNum)) return;
    panic_if(!vectorVlsuFront->reserve(inst->seqNum, inst->threadNumber,
                inst->isLoad(), inst, curTick(), vectorVlsuActualHead(inst)),
             "Vector VLSU frontend grant changed before reservation");
    inst->vectorVlsuFrontGeneration = vectorVlsuFront->generation(inst->seqNum);
    inst->vectorVlsuFrontLane = vectorVlsuFront->lane(inst->seqNum);
    ++stats.vectorVlsuFrontAdmissions;
    DPRINTF(VectorFixedTiming, "stage=vlsu event=reserve sn=%llu pc=%#lx tid=%u "
            "load=%u lane=%u generation=%llu used=%u oldest=%u merge_free=%u\n",
            inst->seqNum, inst->pcState().instAddr(), inst->threadNumber,
            inst->isLoad(), inst->vectorVlsuFrontLane, inst->vectorVlsuFrontGeneration,
            vectorVlsuFront->occupancy(inst->isLoad()), vectorVlsuActualHead(inst),
            cpu->getIEW()->vectorMergeFree(inst->isLoad()));
}

void
Scheduler::cancelVectorVlsuFront(const DynInstPtr &inst)
{
    if (vectorVlsuFront && vectorVlsuFront->erase(inst->seqNum)) {
        assert(!inst->vectorVlsuFrontStarted);
        ++stats.vectorVlsuFrontCanceled;
        DPRINTF(VectorFixedTiming, "stage=vlsu event=cancel sn=%llu\n", inst->seqNum);
    }
}

void
Scheduler::clearVectorVlsuFront(ThreadID tid, InstSeqNum boundary)
{
    if (enableVectorWbSharing) vectorDatapath.eraseIf(
        [=](const auto &slot) { return slot.tid == tid && slot.owner > boundary; });
    if (!vectorVlsuFront) return;
    stats.vectorVlsuFrontCanceled += vectorVlsuFront->removeIf(
        [=](const auto &e) { return e.tid == tid && e.sequence > boundary; });
}

void
Scheduler::beginVectorVlsuNativeCycle()
{
    vectorVlsuNativeBudget->begin(curTick());
}

bool
Scheduler::canTakeVectorVlsuNative(const DynInstPtr &inst, bool front) const
{
#if GEM5_ENABLE_MATRIX
    // Matrix memory uses its dedicated MlsUnit, not scalar load/store S0.
    if (inst->isMatrixInst()) return true;
#endif
    if (!inst->isLoad() && !inst->isStore()) return true;
    const int pipe = inst->isLoad() ? inst->issueQue->getLoadPipeId() : 0;
    panic_if(pipe < 0, "Shared VLSU needs a valid native load pipe ID");
    const auto lane = front ? std::optional<unsigned>(inst->vectorVlsuFrontLane) :
                              std::nullopt;
    return vectorVlsuNativeBudget->canTake(inst->isLoad(), pipe, lane);
}

void
Scheduler::takeVectorVlsuNative(const DynInstPtr &inst, bool front)
{
#if GEM5_ENABLE_MATRIX
    // Matrix memory uses its dedicated MlsUnit, not scalar load/store S0.
    if (inst->isMatrixInst()) return;
#endif
    if (!inst->isLoad() && !inst->isStore()) return;
    const int pipe = inst->isLoad() ? inst->issueQue->getLoadPipeId() : 0;
    const auto lane = front ? std::optional<unsigned>(inst->vectorVlsuFrontLane) :
                              std::nullopt;
    panic_if(pipe < 0 || !vectorVlsuNativeBudget->take(inst->isLoad(), pipe, lane),
             "Shared VLSU native port overbooking [sn:%llu]", inst->seqNum);
    if (front) {
        inst->vectorVlsuFrontStarted = true;
        ++stats.vectorVlsuNativeStarts;
        DPRINTF(VectorFixedTiming, "stage=vlsu event=start sn=%llu pc=%#lx tid=%u "
                "load=%u lane=%u generation=%llu\n", inst->seqNum,
                inst->pcState().instAddr(), inst->threadNumber, inst->isLoad(),
                inst->vectorVlsuFrontLane, inst->vectorVlsuFrontGeneration);
    }
}

bool
Scheduler::admitVectorUnitStrideLoad(const DynInstPtr& inst)
{
    if (enableVectorVlsuFrontend || vectorUnitStrideLoadIssueWidth == 0 ||
        inst->opClass() != enums::VectorUnitStrideLoad ||
        inst->vectorUnitStrideLoadAdmitted) {
        return true;
    }
    if (vectorUnitStrideLoadAdmissionTick != curTick()) {
        vectorUnitStrideLoadAdmissionTick = curTick();
        vectorUnitStrideLoadAdmissions = 0;
    }
    if (vectorUnitStrideLoadAdmissions >= vectorUnitStrideLoadIssueWidth) {
        ++stats.vectorUnitStrideLoadAdmissionBlocked;
        DPRINTF(VectorFixedTiming,
                "stage=load_admission event=block sn=%llu pc=%#lx\n",
                inst->seqNum, inst->pcState().instAddr());
        return false;
    }
    ++vectorUnitStrideLoadAdmissions;
    inst->vectorUnitStrideLoadAdmitted = true;
    ++stats.vectorUnitStrideLoadAdmissions;
    DPRINTF(VectorFixedTiming,
            "stage=load_admission event=admit sn=%llu pc=%#lx used=%u\n",
            inst->seqNum, inst->pcState().instAddr(),
            vectorUnitStrideLoadAdmissions);
    return true;
}

void
Scheduler::addProducer(const DynInstPtr& inst)
{
    if (enableFpSpecWakeup) {
        for (int i = 0; i < inst->numDestRegs(); ++i) {
            auto reg = inst->renamedDestIdx(i);
            auto it = fpRegisters.find(reg->flatIndex());
            if (it != fpRegisters.end()) {
                fpWakeState.clearRegister(it->first, it->second);
                fpRegisters.erase(it);
            }
        }
    }
    DPRINTF(Schedule, "[sn:%llu] addProdecer\n", inst->seqNum);
    for (int i = 0; i < inst->numDestRegs(); i++) {
        auto dst = inst->renamedDestIdx(i);
        if (dst->isFixedMapping()) {
            continue;
        }
        scoreboard[dst->flatIndex()] = false;
        bypassScoreboard[dst->flatIndex()] = false;
        earlyScoreboard[dst->flatIndex()] = false;
        DPRINTF(Schedule, "mark scoreboard p%lu not ready\n", dst->flatIndex());
    }
}

void
Scheduler::insert(const DynInstPtr& inst, int disp_seq)
{
    if (inst->isSplitStoreAddr()) {
        // Split a decoded store into STD + STA after rename/LSQ insertion.
        // Create STD first so it can copy the original store's data source and
        // SQ entry before buildStoreAddrUop() removes the data dependency from
        // the original store.
        auto stduop = inst->createStoreDataUop();
        this->insert(stduop, disp_seq);
        inst->buildStoreAddrUop();
    }

    auto& iqs = dispTable[inst->threadNumber][inst->opClass()];
    ThreadID tid = inst->threadNumber;

    if (old_disp) {
        bool insert = false;
        std::sort(iqs.begin(), iqs.end(), disp_policy(inst->opClass()));
        const unsigned mask = xsaiVectorBanks ? xsaiVectorUnitMask(inst) : 0;
        for (auto iq : iqs) {
            if ((!mask || (iq->xsaiVectorBankMask() & mask)) && iq->ready(tid)) {
                insert = true;
                iq->insert(inst);
                break;
            }
        }
        panic_if(!insert, "can't find ready IQ to insert");
    } else {
        assert(iqs[dispSeqVec.at(disp_seq)]->ready(tid));
        iqs[dispSeqVec.at(disp_seq)]->insert(inst);
    }

    DPRINTF(Schedule, "[sn:%llu] scheduler insert: %s\n", inst->seqNum, inst->staticInst->disassemble(0));
}

void
Scheduler::insertNonSpec(const DynInstPtr& inst)
{
    auto& iqs = dispTable[inst->threadNumber][inst->opClass()];
    ThreadID tid = inst->threadNumber;

    const unsigned mask = xsaiVectorBanks ? xsaiVectorUnitMask(inst) : 0;
    for (auto iq : iqs) {
        if ((!mask || (iq->xsaiVectorBankMask() & mask)) && iq->ready(tid)) {
            iq->insertNonSpec(inst);
            break;
        }
    }
}

void
Scheduler::specWakeUpDependents(const DynInstPtr& inst, IssueQue* from_issue_queue)
{
    if (inst->staticInst->isScalarToVectorHelper() ||
        isSemanticVectorDivide(inst) || !opPipelined[inst->opClass()] ||
        inst->numDestRegs() == 0 || inst->isLoad()) {
        return;
    }

    // Keep speculative consumers aligned with the delayed bypass result.
    // This is independent of FU occupancy and preserves zero-delay timing.
    const Cycles completion_delay =
        inst->isVector() && !inst->isMemRef() &&
        !inst->staticInst->isVectorConfig() ?
            vectorArithCompletionDelay : Cycles(0);

    for (auto to : wakeMatrix[from_issue_queue->getId()]) {
        uint32_t oplat = getCorrectedOpLat(inst);
        panic_if(oplat == 0, "[sn:%d] opClass:%d lat:%d\n",
            inst->seqNum, (int)(inst->opClass()), oplat);
        int wakeDelay = oplat - 1;
        assert(oplat < 64);
        int diff = std::abs(from_issue_queue->getIssueStages() - to->getIssueStages());
        if (from_issue_queue->getIssueStages() > to->getIssueStages()) {
            wakeDelay += diff;
        } else if (wakeDelay >= diff) {
            wakeDelay -= diff;
        }

        const Cycles effective_wake_delay = Cycles(wakeDelay) + completion_delay;
        DPRINTF(Schedule,
                "[sn:%llu] %s create wakeupEvent to %s, delay %llu cycles\n",
                inst->seqNum, from_issue_queue->getName(), to->getName(),
                static_cast<uint64_t>(effective_wake_delay));
#if GEM5_ENABLE_MATRIX
        if (inst->isMatrixInst()) {
            DPRINTF(Schedule,
                    "Matrix spec wakeup route [sn:%llu] %s -> %s "
                    "delay=%llu opClass=%s\n",
                    inst->seqNum, from_issue_queue->getName(),
                    to->getName(), static_cast<uint64_t>(effective_wake_delay),
                    enums::OpClassStrings[inst->opClass()]);
        }
#endif
        if (effective_wake_delay == Cycles(0)) {
            to->wakeUpDependents(inst, true);
            if (!(inst->isFloating() || inst->isVector())) {
                for (int i = 0; i < inst->numDestRegs(); i++) {
                    PhysRegIdPtr dst = inst->renamedDestIdx(i);
                    if (dst->isFixedMapping()) [[unlikely]] {
                        continue;
                    }
                    earlyScoreboard[dst->flatIndex()] = true;
                }
            }
        } else {
            auto wakeEvent = new SpecWakeupCompletion(inst, to, &specWakeEvents);
            // track these pending events
            specWakeEvents[inst->seqNum].insert(wakeEvent);
            cpu->schedule(wakeEvent, cpu->clockEdge(effective_wake_delay) - 1);
        }
    }
}

void
Scheduler::specWakeUpFromDiv(const DynInstPtr& inst, uint32_t latency)
{
    if ((inst->opClass() != IntDivOp && inst->opClass() != FloatDivOp) ||
        inst->numDestRegs() == 0 || inst->isSquashed() || inst->canceled()) {
        return;
    }

    assert(latency > 0);
    // FU latency includes the current AtFU cycle.
    const uint32_t cyclesToBypass = latency - 1;
    auto from_issue_queue = inst->issueQue;
    const Tick dataTick = cpu->clockEdge(Cycles(cyclesToBypass));
    for (auto to : wakeMatrix[from_issue_queue->getId()]) {
        // Consumers must reach the bypass check no earlier than the result.
        const uint32_t lead = std::min(2, to->getIssueStages());
        // Clamp short latencies to this cycle without unsigned underflow.
        const uint32_t wakeDelay =
            cyclesToBypass > lead ? cyclesToBypass - lead : 0;
        const Tick wakeTick = cpu->clockEdge(Cycles(wakeDelay));
        DPRINTF(Schedule,
                "[sn:%llu] div wakeup to %s, latency %u, lead %u, "
                "delay %u, wake %llu, data %llu\n",
                inst->seqNum, to->getName(), latency, lead, wakeDelay,
                wakeTick, dataTick);
        if (wakeDelay == 0) {
            to->wakeUpDependents(inst, true);
        } else {
            auto wakeEvent = new SpecWakeupCompletion(inst, to, &specWakeEvents);
            specWakeEvents[inst->seqNum].insert(wakeEvent);
            // Run one tick before the edge so IQ selection sees the wakeup.
            cpu->schedule(wakeEvent, wakeTick - 1);
        }
    }
}

void
Scheduler::specWakeUpFromVP(const DynInstPtr& inst)
{
    DPRINTF(Schedule, "[sn:%llu] VP speculative wakeup dependents\n", inst->seqNum);
    // Wake consumers already in IQ via speculative wakeup (preserves subDepGraph)
    for (auto to : issueQues) {
        to->wakeUpDependents(inst, true);  // speculative=true -> depgraph preserved
    }
    // Set earlyScoreboard + bypassScoreboard (but NOT scoreboard) so that
    // future consumers entering IQ via insert() will:
    //   - see scoreboard[src]=false -> enter the else branch
    //   - see earlyScoreboard[src]=true -> markSrcRegReady AND added to subDepGraph
    // This ensures loadCancel DFS can find them.
    for (int i = 0; i < inst->numDestRegs(); i++) {
        PhysRegIdPtr dst = inst->renamedDestIdx(i);
        if (dst->isFixedMapping()) [[unlikely]] {
            continue;
        }
        earlyScoreboard[dst->flatIndex()] = true;
        bypassScoreboard[dst->flatIndex()] = true;
        // NOTE: intentionally NOT setting scoreboard[dst] = true
        // so consumers go through the earlyScoreboard path in insert()
        // which adds them to subDepGraph
    }
}

void
Scheduler::specWakeUpFromLoadPipe(const DynInstPtr& inst)
{
    assert(inst->isLoad());
    if (delayVectorUnitStrideLoadWakeup &&
        inst->opClass() == enums::VectorUnitStrideLoad) {
        // The native prediction precedes the modeled vector result phase.
        // Wait for its existing WB wakeup instead of issuing consumers early
        // and turning the intentional stage delay into load-cancel replays.
        ++stats.vectorUnitStrideLoadEarlyWakeupsSuppressed;
        return;
    }
    auto from_issue_queue = inst->issueQue;
    for (auto to : wakeMatrix[from_issue_queue->getId()]) {

        DPRINTF(Schedule, "[sn:%llu] %s create wakeupEvent to %s at loadpipe, no delay\n", inst->seqNum,
                from_issue_queue->getName(), to->getName());
        to->wakeUpDependents(inst, true);

        for (int i = 0; i < inst->numDestRegs(); i++) {
            PhysRegIdPtr dst = inst->renamedDestIdx(i);
            if (dst->isFixedMapping()) [[unlikely]] {
                continue;
            }
            earlyScoreboard[dst->flatIndex()] = true;
        }
    }
}

DynInstPtr
Scheduler::getInstToFU()
{
    if (enableVectorVlsuFrontend) beginVectorVlsuNativeCycle();
    while (!instsToFu.empty()) {
        const auto selected = takeLastEligibleVlsuCandidate(instsToFu,
            [&](const FpPendingInst &pending) {
                const auto &inst = pending.inst;
                if (!fpAttemptCurrent(inst, pending.attempt)) return true;
                if (!enableVectorVlsuFrontend || inst->isSquashed() ||
                    canTakeVectorVlsuNative(inst, false)) return true;
                ++stats.vectorVlsuNativeBlocked;
                return false;
            });
        // Deferring memory must not hold a same-epoch fixed-FU grant or an
        // unrelated native port behind it. The scan is bounded by ready work.
        if (!selected) break;
        const auto &ret = selected->inst;
        if (!fpAttemptCurrent(ret, selected->attempt)) continue;
        if ((ret->isSquashed() || ret->canceled()) && ret->issueportid >= 0 &&
            ret->issueQue->buffersIntDiv(ret)) {
            ret->issueQue->releaseNonPipelinedPort(ret);
            continue;
        }
        if (vectorFixedFuMask(fixedVectorTimingFU(ret))) {
            if (ret->isSquashed() || ret->canceled()) {
                releaseFixedVectorFu(ret);
                continue;
            }
            if (!consumeFixedVectorFu(ret)) continue;
        }
        if (isSemanticVectorDivide(ret)) {
            // A squash can occur after the beginning-of-tick promotion.
            if (ret->isSquashed() || ret->canceled()) {
                releaseVectorDivide(ret, false);
                continue;
            }
            if (!takeVectorDivide(ret)) continue;
        }
        if (enableVectorVlsuFrontend && !ret->isSquashed())
            takeVectorVlsuNative(ret, false);
        return ret;
    }
    if (vectorVlsuFront) {
        for (bool load : {true, false}) {
            const auto ready = vectorVlsuFront->takeReady(load, curTick(),
                [&](const DynInstPtr &inst) {
                    if (inst->isSquashed() || inst->canceled()) return false;
                    const bool available = canTakeVectorVlsuNative(inst, true);
                    if (!available) ++stats.vectorVlsuNativeBlocked;
                    return available;
                }, load && vectorLoadMergeAtSplit);
            if (!ready) continue;
            const auto &inst = *ready;
            takeVectorVlsuNative(inst, true);
            // Preserve the common tracing/LLDP setup at actual native start.
            forwardToFU(inst);
            assert(instsToFu.back().inst == inst);
            instsToFu.pop_back();
            return inst;
        }
    }
    return DynInstPtr(nullptr);
}

void
Scheduler::useRfRdPort(const DynInstPtr& inst, const PhysRegIdPtr& regid, int typePortId, int pri)
{
    if (regid->is(IntRegClass) && accessRegCache(inst, regid)) {
        return;
    }

    int bankid = 0;
    if (regid->isIntReg()) {
        bankid = regid->index() % intRegfileBanks;
    }

    auto& occupancy = rdRfPortOccupancy[bankid];

    assert(typePortId < occupancy.size());
    auto& t_inst = occupancy[typePortId].first;
    auto& t_pri = occupancy[typePortId].second;

    if (t_inst) {
        if (t_pri < pri) {  // smaller is higher priority
            // inst arbitration failure
            inst->setArbFailed();
            DPRINTF(Schedule, "[sn:%llu] arbitration failure, typePortId %d occupied by [sn:%llu]\n", inst->seqNum,
                    typePortId, t_inst->seqNum);
            return;
        } else {
            // t_inst arbitration failure
            t_inst->setArbFailed();
            DPRINTF(Schedule, "[sn:%llu] arbitration failure, typePortId %d occupied by [sn:%llu]\n", t_inst->seqNum,
                    typePortId, inst->seqNum);
        }
    }

    t_inst = inst;
    t_pri = pri;
}

Scheduler::RegCache &
Scheduler::regCacheFor(ThreadID tid)
{
    if (!enableSpMT)
        return regCache;
    assert(tid < 2);
    return tid == 0 ? spmtRegCache0 : spmtRegCache1;
}

void
Scheduler::insertRegCache(const DynInstPtr& inst, PhysRegIdPtr reg)
{
    if (!enableSpMT || reg->isIntReg())
        regCacheFor(inst->threadNumber).insert(reg->flatIndex(), {});
}

bool
Scheduler::containsRegCache(const DynInstPtr& inst, PhysRegIdPtr reg)
{
    if (enableSpMT && !reg->isIntReg())
        return false;
    return regCacheFor(inst->threadNumber).contains(reg->flatIndex());
}

bool
Scheduler::accessRegCache(const DynInstPtr& inst, PhysRegIdPtr reg)
{
    auto &cache = regCacheFor(inst->threadNumber);
    if (!cache.contains(reg->flatIndex()))
        return false;
    cache.get(reg->flatIndex());
    return true;
}

void
Scheduler::useRfWrPort(const DynInstPtr& inst, const PhysRegIdPtr& regid, int typePortId, int pri)
{
    assert(typePortId < wrRfPortOccupancy.size());

    auto& t_inst = std::get<0>(wrRfPortOccupancy[typePortId]);
    auto& t_pri = std::get<1>(wrRfPortOccupancy[typePortId]);
    auto& t_lat = std::get<2>(wrRfPortOccupancy[typePortId]);
    uint32_t lat = getCorrectedOpLat(inst);

    if (t_inst) {
        if ((t_lat == lat) && (t_pri < pri)) {  // smaller is higher priority
            // inst arbitration failure
            inst->setArbFailed();
            DPRINTF(Schedule, "[sn:%llu] arbitration failure, typePortId %d occupied by [sn:%llu]\n", inst->seqNum,
                    typePortId, t_inst->seqNum);
            return;
        } else {
            // t_inst arbitration failure
            t_inst->setArbFailed();
            DPRINTF(Schedule, "[sn:%llu] arbitration failure, typePortId %d occupied by [sn:%llu]\n", t_inst->seqNum,
                    typePortId, inst->seqNum);
        }
    }

    t_inst = inst;
    t_pri = pri;
    t_lat = lat;
}

bool
Scheduler::loadCancel(const DynInstPtr& inst)
{
    DPRINTF(Schedule, "[sn:%llu] %s cache miss, cancel consumers\n", inst->seqNum,
            enums::OpClassStrings[inst->opClass()]);
    if (inst->issueQue) {
        inst->issueQue->iqstats->loadmiss++;
    }

    bool needSquashFallback = false;

    // For VP load: if prediction is correct (no misprediction), skip cancel.
    // If VP misprediction detected, allow DFS to cancel dependent consumers.
    if (inst->vpResult.speculative && !inst->vpMisprediction) {
        return false;
    }

    dfs.push(inst);
    while (!dfs.empty()) {
        auto top = dfs.top();
        dfs.pop();
        needSquashFallback |= fpCancel(top, inst->vpMisprediction);
        // clear pending wake events scheduled by top
        auto& pendingEvents = specWakeEvents[top->seqNum];
        for (auto it = pendingEvents.begin(); it != pendingEvents.end(); it++) {
            cpu->deschedule(*it);
        }
        specWakeEvents.erase(top->seqNum);
        for (int i = 0; i < top->numDestRegs(); i++) {
            auto dst = top->renamedDestIdx(i);
            if (dst->isFixedMapping()) {
                continue;
            }
            earlyScoreboard[dst->flatIndex()] = false;
            for (auto iq : issueQues) {
                for (auto& it : iq->subDepGraph[dst->flatIndex()]) {
                    int srcIdx = it.first;
                    auto& depInst = it.second;
                    if (depInst->threadNumber == inst->threadNumber) {
                        if (depInst->readySrcIdx(srcIdx)) {
                            DPRINTF(Schedule, "cancel [sn:%llu], clear src p%d ready\n", depInst->seqNum,
                                    depInst->renamedSrcIdx(srcIdx)->flatIndex());
                            if (depInst->isIssued()) {
                                if (inst->vpMisprediction) {
                                    // VP misprediction: consumer may already be in-flight.
                                    // Mark canceled and propagate to its dependents.
                                    depInst->setCancel();
                                    depInst->clearSrcRegReady(srcIdx);
                                    if (!depInst->vectorSourceForwardUntil.empty())
                                        depInst->vectorSourceForwardUntil[srcIdx] = 0;
                                    if (!depInst->lldpInputs.empty()) {
                                        depInst->lldpInputs[srcIdx] = {};
                                        depInst->selectLldpChain();
                                    }
                                    dfs.push(depInst);
                                    needSquashFallback = true;
                                }
                                continue;
                            }

                            // Preserve VP recovery through the FP cancellation
                            // closure before the IQ's local cancel callback.
                            needSquashFallback |=
                                fpCancel(depInst, inst->vpMisprediction);
                            depInst->issueQue->cancel(depInst);
                            if (depInst->readySrcIdx(srcIdx))
                                depInst->clearSrcRegReady(srcIdx);
                            if (!depInst->vectorSourceForwardUntil.empty())
                                depInst->vectorSourceForwardUntil[srcIdx] = 0;
                            if (!depInst->lldpInputs.empty()) {
                                depInst->lldpInputs[srcIdx] = {};
                                depInst->selectLldpChain();
                            }
                            dfs.push(depInst);
                        }
                    }
                }
            }
        }
    }

    for (auto iq : issueQues) {
        for (int i = 0; i <= iq->getIssueStages(); i++) {
            int size = iq->inflightIssues[-i].size;
            for (int j = 0; j < size; j++) {
                auto& inst = iq->inflightIssues[-i].insts[j];
                if (inst && inst->canceled()) {
                    releaseFixedVectorFu(inst);
                    inst = nullptr;
                }
            }
        }
    }

    return needSquashFallback;
}

void
Scheduler::writebackWakeup(const DynInstPtr& inst)
{
    DPRINTF(Schedule, "[sn:%llu] was writeback\n", inst->seqNum);
    inst->setWriteback();  // clear in issueQue
    cpu->perfCCT->updateInstPos(inst->seqNum, PerfRecord::AtWriteVal);
    if (inst->hasVlSummaryResult()) {
        const int vl_dest_idx = inst->vlSummaryDestIdx();
        if (vl_dest_idx >= 0 && vl_dest_idx < inst->numDestRegs()) {
            cpu->setVlSummary(inst->renamedDestIdx(vl_dest_idx),
                inst->vlResultNonZero(), inst->vlResultVlmax());
            if (inst->opClass() == VectorConfigVfOp) {
                ++stats.vectorKeepVlWritebacks;
                DPRINTF(VectorFixedTiming,
                        "stage=keep_vl event=wb sn=%llu pc=%#lx vl_p=%u "
                        "nonzero=%u vlmax=%u\n", inst->seqNum,
                        inst->pcState().instAddr(),
                        inst->renamedDestIdx(vl_dest_idx)->flatIndex(),
                        inst->vlResultNonZero(), inst->vlResultVlmax());
            }
        }
    }
    for (int i = 0; i < inst->numDestRegs(); i++) {
        auto dst = inst->renamedDestIdx(i);
        if (dst->isFixedMapping()) {
            continue;
        }
        scoreboard[dst->flatIndex()] = true;
    }
    for (auto it : issueQues) {
        it->wakeUpDependents(inst, false);
    }
}

/**
 * Release execution resources and mark bypass destinations ready.
 * For unsquashed eligible loads, report the actual value and verify any
 * speculative prediction, notifying IEW on a mismatch.
 */
void
Scheduler::bypassWriteback(const DynInstPtr& inst)
{
    releaseVectorDivide(inst, true);
    if (!opPipelined[inst->opClass()] && inst->issueportid >= 0) {
        inst->issueQue->releaseNonPipelinedPort(inst);
    }
    cpu->perfCCT->updateInstPos(inst->seqNum, PerfRecord::AtBypassVal);
    DPRINTF(Schedule, "[sn:%llu] bypass write\n", inst->seqNum);
    for (int i = 0; i < inst->numDestRegs(); i++) {
        auto dst = inst->renamedDestIdx(i);
        if (dst->isFixedMapping()) {
            continue;
        }
        bypassScoreboard[dst->flatIndex()] = true;
        DPRINTF(Schedule, "p%lu in bypassNetwork ready\n", dst->flatIndex());
    }
    if (inst->canLVP() && !inst->isSquashed()) {
        RegVal actualValue = cpu->getReg(inst->extRenamedDestIdx(0));
        inst->actualValue = actualValue;
        iew->notifyValueAvailable(inst, actualValue);
        inst->vpMisprediction = false;
        if (inst->vpResult.speculative && inst->fault == NoFault &&
            actualValue != inst->vpResult.value) {
            DPRINTF(Schedule, "actual value: 0x%lx, predicted value: 0x%lx pc %lx\n", actualValue,
                    inst->vpResult.value, inst->pcState().instAddr());
            inst->vpMisprediction = true;
            inst->vpResult.speculative = false;
            iew->notifyValueMispredicted(inst);
        }
        DPRINTF(EgDiff,
                "[EgDiff][verify-result] tid=%u seq=%llu pc=%#lx "
                "actual=%#llx applied=%d predicted=%#llx mispred=%d\n",
                inst->threadNumber, inst->seqNum,
                inst->pcState().instAddr(),
                static_cast<unsigned long long>(actualValue),
                inst->vpApplied,
                static_cast<unsigned long long>(inst->vpResult.value),
                inst->vpMisprediction);
    } else if (inst->canLVP()) {
        DPRINTF(EgDiff,
                "[EgDiff][value-skip-squashed] tid=%u seq=%llu "
                "pc=%#lx\n",
                inst->threadNumber, inst->seqNum,
                inst->pcState().instAddr());
    }
}

RiscvISA::VectorTimingFU
Scheduler::fixedVectorTimingFU(const DynInstPtr& inst) const
{
    using F = RiscvISA::VectorTimingFU;
    if (!enableVectorFixedFuSharing || !inst->isVector()) return F::None;
    switch (inst->opClass()) {
      case VectorIntegerArithOp: case VectorFloatArithOp:
      case VectorFloatMAOp: case VectorFloatConvertOp:
      case VectorIntegerReduceOp: case VectorFloatReduceOp:
      case VectorMiscOp: case VectorIntegerExtensionOp:
      case VectorConfigVfOp:
        break;
      default: return F::None;
    }
    const auto* si = static_cast<const RiscvISA::RiscvStaticInst*>(
        inst->staticInst.get());
    const auto fu = RiscvISA::classifyVectorTiming(uint32_t(si->machInst));
    panic_if(fu == F::None,
             "Shared fixed vector FU has no semantic class for %s",
             inst->staticInst->getName());
    return vectorFixedFuMask(fu) ? fu : F::None;
}

unsigned
Scheduler::xsaiVectorUnitMask(const DynInstPtr& inst) const
{
    if (!inst->isVector()) return 0;
    if (inst->opClass() == VectorConfigVfOp)
        return vectorFixedFuMask(RiscvISA::VectorTimingFU::KeepVl);
    const auto fu = vectorTimingFU(inst);
    return RiscvISA::vectorTimingVariable(fu) ? 1U << 4 : vectorFixedFuMask(fu);
}

void
Scheduler::planFixedVectorFuGrants()
{
    std::array<VectorFixedFuAllocator::Request,
               VectorFixedFuAllocator::MaxRequests> requests{};
    unsigned count = 0;
    for (auto* iq : issueQues) {
        for (const auto& selected : iq->selectQ) {
            const auto& inst = selected.second;
            if (inst->canceled() || inst->isSquashed() || inst->arbFailed())
                continue;
            const auto fu = fixedVectorTimingFU(inst);
            if (!vectorFixedFuMask(fu)) continue;
            panic_if(iq->iqname.rfind("vecIQ", 0) != 0 ||
                     count == requests.size(),
                     "Shared fixed vector launch candidates exceed native bank");
            const unsigned allowed = iq->xsaiVectorFirstUnit < 0 ? 0xf :
                1U << (iq->xsaiVectorFirstUnit + selected.first);
            assert(vectorFixedFuMask(fu) & allowed);
            requests[count++] = {inst->seqNum, fu,
                static_cast<unsigned>(inst->threadNumber), allowed};
        }
    }
    vectorFixedFuAllocator.plan(requests, count);
    for (auto *iq : issueQues) {
        for (const auto &selected : iq->selectQ) {
            selected.second->vectorExecutionUnit =
                vectorFixedFuAllocator.unit(selected.second->seqNum);
        }
    }
}

int
Scheduler::vectorDatapathUnit(const DynInstPtr &inst) const
{
    if (!inst || !inst->isVector()) return -1;
    if (inst->opClass() == enums::VectorI2V) return 5;
    if (inst->opClass() == enums::VectorF2V) return 6;
    if (inst->isMemRef()) {
        if (inst->vectorVlsuFrontStarted) return 7 + inst->vectorVlsuFrontLane % 2;
        return 7 + inst->issueQue->getId() % 2;
    }
    if (isSemanticVectorDivide(inst)) return 4;
    if (inst->vectorExecutionUnit >= 0) return inst->vectorExecutionUnit;
    if (!inst->issueQue) return -1;
    const auto &name = inst->issueQue->getName();
    if (name == "vecIQ0") return 0;
    if (name == "vecIQ1") return 1;
    if (name == "vecIQ2") return 2;
    if (name == "vecIQ3") return 3;
    return -1;
}

unsigned
Scheduler::vectorReadMask(const DynInstPtr &inst)
{
    if (!inst || !inst->isVector()) return 0;
    unsigned mask = 0;
    const auto *si = dynamic_cast<const RiscvISA::RiscvStaticInst *>(
        inst->staticInst.get());
    if (!si) return 0;
    if (enableVectorVlSharing) {
        // VL is a renamed miscellaneous register, not a vector data reg.
        // Duplicate logical VL operands still consume just one physical read.
        for (int i = 0; i < inst->numSrcRegs(); ++i) {
            if (si->srcRegIdx(i) != RiscvISA::VecRenamedVLReg ||
                inst->renamedSrcIdx(i)->isFixedMapping()) continue;
            const bool forwarded = i < inst->vectorSourceForwardUntil.size() &&
                                   inst->vectorSourceForwardUntil[i] != 0;
            const Tick until = forwarded ? inst->vectorSourceForwardUntil[i] : 0;
            if (vectorNeedsRf(forwarded, curTick(), until)) {
                mask |= VectorDatapath::VlRead;
                ++stats.vectorVlReadSlots;
                break;
            }
        }
    }
    if (si->isVectorConfig()) return mask;
    int old = -1, vm = -1;
    if (const auto *micro = dynamic_cast<const RiscvISA::VectorMicroInst *>(si)) {
        old = micro->oldDstIdx;
        vm = micro->vmsrcIdx;
    } else if (const auto *single =
                   dynamic_cast<const RiscvISA::VectorNonSplitInst *>(si)) {
        old = single->oldDstIdx;
        vm = single->vmsrcIdx;
    }
    for (int i = 0; i < inst->numSrcRegs(); ++i) {
        const auto src = inst->renamedSrcIdx(i);
        if (!src->isVecReg() || src->isFixedMapping()) continue;
        const int slot = vectorReadSlot(uint32_t(si->machInst), i, old, vm,
                                        inst->isMemRef(), inst->isStore());
        if (slot < 0) continue;
        // Multi-input reductions can carry a second architectural old-vd
        // control edge in addition to three real arithmetic input slots.
        // The retained tree's data inputs occupy slots0..2 only.
        if (i >= 3 && i != old) continue;
        const bool forwarded = i < inst->vectorSourceForwardUntil.size() &&
                               inst->vectorSourceForwardUntil[i] != 0;
        const Tick expires = forwarded ? inst->vectorSourceForwardUntil[i] : 0;
        if (!vectorNeedsRf(forwarded, curTick(), expires)) {
            ++stats.vectorRfForwardSources;
            continue;
        }
        mask |= 1U << slot;
        ++stats.vectorRfReadSlots;
    }
    return mask;
}

void
Scheduler::planVectorDatapath()
{
    std::array<VectorDatapath::Request, VectorDatapath::MaxRequests> reqs{};
    unsigned count = 0;
    for (auto *iq : issueQues) {
        for (const auto &selected : iq->selectQ) {
            const auto &inst = selected.second;
            if (inst->canceled() || inst->isSquashed() || inst->arbFailed()) continue;
            const auto fu = fixedVectorTimingFU(inst);
            if (vectorFixedFuMask(fu) &&
                vectorFixedFuAllocator.unit(inst->seqNum) < 0) continue;
            const int unit = vectorDatapathUnit(inst);
            if (unit < 0) continue;
            panic_if(count == reqs.size(),
                     "Vector RF/WB selected requests exceed bounded plan");
            bool vector_dst = false;
            for (int i = 0; i < inst->numDestRegs(); ++i)
                vector_dst |= inst->renamedDestIdx(i)->isVecReg();
            // Memory and iterative completion are not known at IQ grant.
            // They arbitrate the same source ports at the real WB endpoint.
            int wb = vector_dst && !inst->isMemRef() &&
                     !isSemanticVectorDivide(inst) ?
                     VectorDatapath::writePort(unit) : -1;
            uint64_t wb_tick = static_cast<uint64_t>(cpu->ticksToCycles(curTick()));
            if (wb >= 0) {
                const auto cycles = inst->issueQue->getIssueStages() +
                                    getCorrectedOpLat(inst);
                wb_tick += cycles;
            }
            reqs[count++] = {inst->seqNum, static_cast<unsigned>(inst->threadNumber),
                             unit, enableVectorRfSharing ? vectorReadMask(inst) : 0,
                             wb, wb_tick};
        }
    }
    vectorDatapath.plan(reqs, count, enableVectorRfSharing,
                        enableVectorWbSharing, enableVectorVlSharing);
    for (unsigned i = 0; i < count; ++i) {
        const auto &r = reqs[i];
        DPRINTF(VectorFixedTiming,
                "stage=vec_ports event=plan sn=%llu unit=%d reads=%u "
                "wb=%d wb_cycle=%llu reason=%u\n", r.owner, r.unit,
                r.reads, r.wb, r.tick, vectorDatapath.reason(r.owner));
    }
}

bool
Scheduler::admitVectorDatapath(const DynInstPtr &inst)
{
    if ((!enableVectorRfSharing && !enableVectorWbSharing) ||
        vectorDatapathUnit(inst) < 0)
        return true;
    const auto reason = vectorDatapath.reason(inst->seqNum);
    if (reason) {
        if (reason & 1) ++stats.vectorRfBlocked;
        if (vectorDatapath.readConflict(inst->seqNum) & VectorDatapath::VlRead)
            ++stats.vectorVlReadBlocked;
        if (reason & 2) ++stats.vectorWbIssueBlocked;
        DPRINTF(Schedule, "[sn:%llu] vector datapath blocked reason=%u\n",
                inst->seqNum, reason);
        return false;
    }
    return true;
}

void
Scheduler::commitVectorDatapath(const DynInstPtr &inst)
{
    if ((!enableVectorRfSharing && !enableVectorWbSharing) ||
        vectorDatapathUnit(inst) < 0)
        return;
    panic_if(!vectorDatapath.commit(inst->seqNum),
             "Vector RF/WB datapath commit conflict [sn:%llu]", inst->seqNum);
    inst->vectorExecutionUnit = vectorDatapathUnit(inst);
    DPRINTF(VectorFixedTiming,
            "stage=vec_ports event=commit sn=%llu pc=%#lx unit=%d\n",
            inst->seqNum, inst->pcState().instAddr(),
            inst->vectorExecutionUnit);
}

void
Scheduler::cancelVectorDatapath(const DynInstPtr &inst)
{
    if (!enableVectorWbSharing || !inst) return;
    vectorDatapath.cancel(inst->seqNum);
}

bool
Scheduler::admitVectorWriteback(const DynInstPtr &inst)
{
    if (!enableVectorWbSharing || !inst || !inst->isVector() ||
        inst->isSquashed() || inst->getFault() != NoFault) {
        if (inst && enableVectorWbSharing) vectorDatapath.cancel(inst->seqNum);
        return true;
    }
    bool vector_dst = false;
    for (int i = 0; i < inst->numDestRegs(); ++i)
        vector_dst |= inst->renamedDestIdx(i)->isVecReg();
    if (!vector_dst) return true;
    const int port = VectorDatapath::writePort(vectorDatapathUnit(inst));
    if (port < 0) return true;
    const uint64_t cycle = static_cast<uint64_t>(cpu->ticksToCycles(curTick()));
    const bool granted = vectorDatapath.takeWrite(
        inst->seqNum, inst->threadNumber, port, cycle);
    if (granted) ++stats.vectorWbGrants;
    else ++stats.vectorWbResultBlocked;
    DPRINTF(VectorFixedTiming, "stage=vec_wb event=%s sn=%llu pc=%#lx port=%d\n",
            granted ? "grant" : "block", inst->seqNum,
            inst->pcState().instAddr(), port);
    return granted;
}

bool
Scheduler::admitFixedVectorFu(const DynInstPtr& inst)
{
    const auto fu = fixedVectorTimingFU(inst);
    if (!vectorFixedFuMask(fu)) return true;
    if (vectorFixedFuAllocator.unit(inst->seqNum) >= 0) return true;
    ++stats.vectorFixedFuBlocked[unsigned(fu)];
    DPRINTF(Schedule, "[sn:%llu] shared fixed vector FU blocked type=%u\n",
            inst->seqNum, unsigned(fu));
    return false;
}

void
Scheduler::commitFixedVectorFu(const DynInstPtr& inst)
{
    if (!vectorFixedFuMask(fixedVectorTimingFU(inst))) return;
    panic_if(!vectorFixedFuAllocator.commit(inst->seqNum, curTick()),
             "Invalid/duplicate/full fixed vector FU grant [sn:%llu]",
             inst->seqNum);
    ++stats.vectorFixedFuGrants;
    if (inst->opClass() == VectorConfigVfOp) ++stats.vectorKeepVlGrants;
    DPRINTF(Schedule, "[sn:%llu] shared fixed vector FU grant unit=%d "
            "epoch=%llu\n", inst->seqNum,
            vectorFixedFuAllocator.unit(inst->seqNum), curTick());
}

bool
Scheduler::consumeFixedVectorFu(const DynInstPtr& inst)
{
    const int unit = vectorFixedFuAllocator.consume(inst->seqNum);
    panic_if(unit < 0, "Missing shared fixed vector FU grant [sn:%llu]",
             inst->seqNum);
    panic_if(vectorFixedFuStarted[unit] &&
             vectorFixedFuLastStart[unit] == curTick(),
             "Two fixed vector starts on VFEX%d at tick %llu", unit, curTick());
    vectorFixedFuStarted[unit] = true;
    vectorFixedFuLastStart[unit] = curTick();
    ++stats.vectorFixedFuStarts[unit];
    DPRINTF(Schedule, "[sn:%llu] shared fixed vector FU start unit=%d "
            "tick=%llu\n", inst->seqNum, unit, curTick());
    return true;
}

void
Scheduler::releaseFixedVectorFu(const DynInstPtr& inst)
{
    if (!enableVectorFixedFuSharing ||
        !vectorFixedFuAllocator.cancel(inst->seqNum)) return;
    if (inst->isSquashed()) ++stats.vectorFixedFuSquashedGrants;
    else ++stats.vectorFixedFuCanceledGrants;
    DPRINTF(Schedule, "[sn:%llu] shared fixed vector FU release "
            "squashed=%d\n", inst->seqNum, inst->isSquashed());
}

RiscvISA::VectorTimingFU
Scheduler::vectorTimingFU(const DynInstPtr& inst) const
{
    using F = RiscvISA::VectorTimingFU;
    if (!enableVectorSemanticTiming || !inst->isVector()) return F::None;
    switch (inst->opClass()) {
      case VectorIntegerArithOp: case VectorFloatArithOp:
      case VectorFloatMAOp: case VectorFloatConvertOp:
      case VectorIntegerReduceOp: case VectorFloatReduceOp:
      case VectorMiscOp: case VectorIntegerExtensionOp:
        break;
      default: return F::None; // scalar, Matrix, memory/config and i2v/f2v
    }
    const auto* si = static_cast<const RiscvISA::RiscvStaticInst*>(
        inst->staticInst.get());
    const auto fu = RiscvISA::classifyVectorTiming(uint32_t(si->machInst));
    panic_if(fu == F::None,
             "Semantic vector timing has no target FU for %s (encoding %#x)",
             inst->staticInst->getName(), uint32_t(si->machInst));
    return fu;
}

bool
Scheduler::isSemanticVectorDivide(const DynInstPtr& inst) const
{
    return RiscvISA::vectorTimingVariable(vectorTimingFU(inst));
}

bool
Scheduler::vectorTimingOperandsReady(const DynInstPtr& inst) const
{
    // Speculative wakeup is insufficient for data-dependent classification.
    // Test only the sources the timing model actually reads. Mask, VL and
    // old-vd do not affect the divider's all-physical-lane completion time.
    const auto fu = vectorTimingFU(inst);
    const bool unary = fu == RiscvISA::VectorTimingFU::FpSqrt;
    const unsigned count = unary ? 1 : 2;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned index = unary ?
            RiscvISA::vectorTimingDividendSource(fu) : i;
        const auto src = inst->renamedSrcIdx(index);
        if (!src->isFixedMapping() && !bypassScoreboard[src->flatIndex()])
            return false;
    }
    return true;
}

uint32_t
Scheduler::vectorDivideResultCycles(const DynInstPtr& inst)
{
    using namespace RiscvISA;
    const auto* si = static_cast<const RiscvStaticInst*>(inst->staticInst.get());
    const unsigned sew = 8U << unsigned(si->machInst.vtype8.vsew);
    const auto fu = vectorTimingFU(inst);
    if (fu == VectorTimingFU::FpDiv) return vectorFloatDivideResultCycles(sew);
    if (fu == VectorTimingFU::FpSqrt && sew != 64)
        return vectorSqrtLaneCycles(0, sew);
    // Until producer values reach bypass, use a bounded conservative value;
    // admission below waits, so stale data never controls actual completion.
    if (!vectorTimingOperandsReady(inst))
        return fu == VectorTimingFU::FpSqrt ? 15 : 23;
    RiscvISA::VecRegContainer dividend;
    inst->getRegOperand(inst->staticInst.get(),
                       vectorTimingDividendSource(fu), &dividend);
    std::array<uint64_t, 2> a = {
        dividend.as<uint64_t>()[0], dividend.as<uint64_t>()[1]};
    if (fu == VectorTimingFU::FpSqrt) {
        if (sew != 64) return vectorSqrtLaneCycles(0, sew);
        return std::max(vectorSqrtLaneCycles(a[0], sew),
                        vectorSqrtLaneCycles(a[1], sew));
    }
    std::array<uint64_t, 2> b;
    const unsigned f3 = (uint32_t(si->machInst) >> 12) & 7;
    if (f3 == 6) { // OPMVX scalar or the prepared i2v scalar source
        const uint64_t scalar = inst->getRegOperand(inst->staticInst.get(), 0) &
                                vectorTimingMask(sew);
        uint64_t broadcast = scalar;
        for (unsigned shift = sew; shift < 64; shift += sew)
            broadcast |= scalar << shift;
        b = {broadcast, broadcast};
    } else {
        RiscvISA::VecRegContainer divisor;
        inst->getRegOperand(inst->staticInst.get(), 0, &divisor);
        b = {divisor.as<uint64_t>()[0], divisor.as<uint64_t>()[1]};
    }
    const bool is_signed = (uint32_t(si->machInst) >> 26) & 1;
    return vectorIntegerDivideResultCycles(a, b, sew, is_signed);
}

bool
Scheduler::admitVectorTiming(const DynInstPtr& inst)
{
    const auto fu = vectorTimingFU(inst);
    if (fu == RiscvISA::VectorTimingFU::None) return true;
    const bool divide = RiscvISA::vectorTimingVariable(fu);
    if (divide) {
        // FP divide and 16/32b sqrt are operand independent in vector mode.
        const auto* si = static_cast<const RiscvISA::RiscvStaticInst*>(
            inst->staticInst.get());
        const bool needs_values = fu == RiscvISA::VectorTimingFU::IntDiv ||
            (fu == RiscvISA::VectorTimingFU::FpSqrt &&
             si->machInst.vtype8.vsew == 3);
        if (needs_values && !vectorTimingOperandsReady(inst)) {
            ++stats.vectorDivideOperandBlocked;
            return false;
        }
        for (auto& resource : vectorDivideResources)
            if (resource.find(inst->seqNum)) return true;
        auto* resource = selectVectorDivideResource(
            vectorDivideResources, inst->seqNum);
        if (!resource || !resource->reserve(
                inst->seqNum, inst->threadNumber, inst)) {
            ++stats.vectorDivideBusyBlocked;
            return false;
        }
        ++stats.vectorDivideAdmissions;
    }
    const auto result_cycles = getOpLatency(inst) - 1;
    ++stats.vectorSemanticTimingInsts;
    stats.vectorSemanticTimingResultCycles += result_cycles;
    DPRINTF(Schedule, "[sn:%llu] semantic vector admission FU=%u "
            "resultCycles=%u divider=%d\n", inst->seqNum, unsigned(fu),
            result_cycles, divide);
    return true;
}

void
Scheduler::pumpVectorDivides()
{
    for (auto& resource : vectorDivideResources) {
        const auto removed = pruneVectorDivideResource(resource,
            [](const auto& slot) {
                return slot.payload && slot.payload->isSquashed();
            },
            [](const auto& slot) {
                return !slot.payload || slot.payload->canceled();
            });
        stats.vectorDivideSquashedReservations += removed.squashed;
        stats.vectorDivideCanceledReservations += removed.canceled;
        resource.advance(curTick());
        if (!resource.runnable()) continue;
        auto inst = resource.front()->payload;
        const bool started = resource.start(inst->seqNum);
        assert(started);
        forwardToFU(inst);
        DPRINTF(Schedule, "[sn:%llu] shared vector divider forwarding to FU\n",
                inst->seqNum);
    }
}

bool
Scheduler::takeVectorDivide(const DynInstPtr& inst)
{
    for (auto& resource : vectorDivideResources) {
        if (!resource.take(inst->seqNum)) continue;
        ++stats.vectorDivideStarts;
        // Tick's occupancy sample precedes real FU consumption. Account for
        // the start edge here; subsequent occupied edges are sampled in tick.
        ++stats.vectorDivideExecutionBusyCycles;
        return true;
    }
    return false;
}

bool
Scheduler::hasVectorDivideWork() const
{
    for (const auto& resource : vectorDivideResources)
        if (!resource.empty()) return true;
    return false;
}

void
Scheduler::releaseVectorDivide(const DynInstPtr& inst, bool result)
{
    if (!isSemanticVectorDivide(inst)) return;
    for (auto& resource : vectorDivideResources) {
        if (!resource.find(inst->seqNum)) continue;
        const Tick release = result ? cpu->clockEdge(Cycles(1)) : curTick();
        const bool changed = result ? resource.finish(inst->seqNum, release) :
                                      resource.cancel(inst->seqNum);
        if (!result && changed) {
            if (inst->isSquashed()) ++stats.vectorDivideSquashedReservations;
            else ++stats.vectorDivideCanceledReservations;
        }
        DPRINTF(Schedule, "[sn:%llu] shared vector divider release "
                "result=%d changed=%d available=%llu\n", inst->seqNum,
                result, changed, release);
        return;
    }
}

uint32_t
Scheduler::getOpLatency(const DynInstPtr& inst)
{
    if (enableFpDivSqrtPipelining && !inst->isVector() &&
        (inst->opClass() == FloatDivOp || inst->opClass() == FloatSqrtOp)) {
        // Fixed pipeline timing also applies to special values and subnormals.
        const bool div = inst->opClass() == FloatDivOp;
        switch (inst->staticInst->operWid()) {
            case 16:
                return div ? 5 : 4;
            case 32:
                return 7;
            case 64:
                return div ? 12 : 11;
            default:
                panic("Pipelined FP DIV/SQRT requires 16-, 32- or 64-bit operands");
        }
    }
    const auto vector_fu = vectorTimingFU(inst);
    if (vector_fu != RiscvISA::VectorTimingFU::None) {
        const auto* si = static_cast<const RiscvISA::RiscvStaticInst*>(
            inst->staticInst.get());
        const uint32_t op_lat = RiscvISA::vectorTimingVariable(vector_fu) ?
            vectorDivideResultCycles(inst) + 1 :
            RiscvISA::selectVectorTimingOpLatency(
                enableVectorSemanticTiming, true, uint32_t(si->machInst),
                opExecTimeTable[inst->opClass()]);
        DPRINTF(Schedule, "[sn:%llu] semantic vector FU=%u resultCycles=%u "
                "opLat=%u\n", inst->seqNum, unsigned(vector_fu), op_lat - 1,
                op_lat);
        return op_lat;
    }
    if (inst->opClass() == FloatDivOp) [[unlikely]] {
        const auto* format = fdivFormat(inst->staticInst->operWid());
        if (format) {
            const int cached = inst->getFdivLatency();
            if (cached >= 0) {
                return cached;
            }

            // Speculative wakeup can make an instruction selectable before a
            // producer has placed its value in the physical register file.
            // Do not classify stale data; use the normal path until both
            // source registers are architecturally available, then cache the
            // semantic result for all subsequent timing decisions.
            for (int i = 0; i < inst->numSrcRegs(); ++i) {
                const auto src = inst->renamedSrcIdx(i);
                if (!src->isFixedMapping() &&
                    !bypassScoreboard[src->flatIndex()]) {
                    return format->normalLatency;
                }
            }

            // Read the renamed physical registers so an out-of-order
            // producer is observed at the same point as normal execution.
            const uint64_t rawOpa = cpu->peekReg(inst->renamedSrcIdx(0));
            const uint64_t rawOpb = cpu->peekReg(inst->renamedSrcIdx(1));
            const auto latency =
                classifyFdivLatency(rawOpa, rawOpb, *format);
            inst->setFdivLatency(latency.cycles);
            DPRINTF(Schedule,
                    "[sn:%llu] semantic fdiv width=%u class=%s opLat=%u "
                    "(AtFU->bypass=%u), raw_opa=%#lx raw_opb=%#lx\n",
                    inst->seqNum, format->width, latency.latencyClass,
                    latency.cycles, latency.cycles - 1, rawOpa, rawOpb);
            return latency.cycles;
        }
    } else if (inst->opClass() == FloatSqrtOp) [[unlikely]] {
        if (inst->staticInst->operWid() == 32) {
            return 13;
        }
    }
    return opExecTimeTable[inst->opClass()];
}

uint32_t
Scheduler::getCorrectedOpLat(const DynInstPtr& inst)
{
    uint32_t oplat = getOpLatency(inst);
    return oplat;
}

bool
Scheduler::hasReadyInsts()
{
    if (vectorVlsuFront && !vectorVlsuFront->empty()) return true;
    if (vectorFixedFuAllocator.outstanding()) return true;
    if (hasVectorDivideWork()) return true;
    for (auto it : issueQues) {
        if (!it->idle()) {
            return true;
        }
    }
    return false;
}

bool
Scheduler::isDrained()
{
    if (vectorVlsuFront && !vectorVlsuFront->empty()) return false;
    if (vectorFixedFuAllocator.outstanding()) return false;
    if (hasVectorDivideWork()) return false;
    for (auto it : issueQues) {
        if (!it->instList.empty()) {
            return false;
        }
    }
    if (!enableFpSpecWakeup) {
        return true;
    }
    if (!fpRecords.empty()) {
        return false;
    }

    // Every live wake or data check has a producer or consumer record.
    // With no records left, queued entries are stale and need not delay drain.
    fpWakeDue.clear();
    fpDataDue.clear();
    return true;
}

void
Scheduler::doCommit(const InstSeqNum seqNum, ThreadID tid)
{
    for (auto it : issueQues) {
        it->doCommit(seqNum, tid);
    }
}

void
Scheduler::doSquash(SquashInfo squashInfo)
{
    clearVectorVlsuFront(squashInfo.squashTid, squashInfo.squashSn);
    if (enableVectorFixedFuSharing) {
        stats.vectorFixedFuSquashedGrants +=
            vectorFixedFuAllocator.eraseIf([&](const auto& grant) {
                return grant.owner > squashInfo.squashSn &&
                       grant.tid == squashInfo.squashTid;
            });
    }
    for (auto& resource : vectorDivideResources) {
        stats.vectorDivideSquashedReservations +=
            resource.eraseIf([&](const auto& slot) {
                return slot.owner > squashInfo.squashSn &&
                       slot.tid == squashInfo.squashTid;
            });
    }
    DPRINTF(Schedule, "doSquash until seqNum %lu\n", squashInfo.squashSn);
    for (auto it : issueQues) {
        it->doSquash(squashInfo);
    }
}

uint32_t
Scheduler::getIQInsts()
{
    uint32_t total = 0;
    for (auto iq : issueQues) {
        total += iq->instNum;
    }
    return total;
}

uint32_t
Scheduler::getIQInsts(ThreadID tid)
{
    uint32_t total = 0;
    for (auto iq : issueQues) {
        total += iq->getInstsCounter()->getCounter(tid);;
    }
    return total;
}


void
Scheduler::setMainRdpOpt(bool enable)
{
    for (auto iq : issueQues) {
        iq->setMainRdpOpt(enable);
    }
}

}
}
