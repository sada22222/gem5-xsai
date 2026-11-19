# XSAI Vector Models Implementation Plan

> **For agentic workers:** Use superpowers:subagent-driven-development task by task. The user's no-commit and preservation requirements override skill commit/cleanup steps.

**Goal:** Implement the three user-approved vector timing mechanisms on the existing analysis branch.

**Architecture:** Keep timing selection separate from FU capability. Stage completed vector memory requests in a bounded merge queue with admission/release bookkeeping. Generate real scalar-to-vector preparation uops and renamed source dependencies at decode, retaining existing instruction execution semantics.

**Tech Stack:** GEM5 C++/Python/RISC-V ISA generator; frozen XSAI Scala/generated RTL references; AM LLVM microbenchmarks and NEMU instruction difftest.

**Spec:** `docs/superpowers/specs/2026-10-28-xsai-vector-models-design.md`.

## Global Constraints

- Worktree `/nfs/home/hujun/GEM5/.codex-worktrees/xsai-timing-20261025`, branch `codex/xsai-timing-20261025`, original HEAD fc65d533aa6dcfbb58afeaa155ce9129e72292df.
- Preserve pre-existing dirty work; no commit/push/reset/main-checkout/NEMU/image edits.
- Experiment artifacts go to `/nfs/home/hujun/workspace/OurCompArchGroup/experiments/xsai-vector-models-20261028`.
- Native vector IQ/port layout and accepted overlap/old-vd/tree/control/WB1 remain; eight previous fixed waits stay zero.
- CPU/decoder switches default off. New profiles enable each mechanism explicitly.

### Task 1: Vector integer and FP functional-unit timing

**Files:** `src/arch/riscv/vector_timing.hh` (new timing classification), `src/cpu/o3/issue_queue.cc/.hh` (semantic latency selection), `src/cpu/o3/BaseO3CPU.py` (parameters), focused tests and experiment timing inventory.

**Interfaces:** `Scheduler::getOpLatency` consumes a DynInst. Add an opt-in map using static RVV semantic classification; report model cycles as FU-to-result and convert once to the existing opLat convention. Preserve opClass routing. Helpers introduced in Task 3 use separate opClasses and are excluded from ALU classification.

- [ ] Derive an inventory of supported vector names/encodings and target FU timing from frozen RTL/matching source, including division/sqrt coverage limits.
- [ ] Add a focused test that fails because integer multiply and FP ALU/mul/convert currently all complete at FU+0; verify failure before implementation.
- [ ] Implement opt-in timing selection and necessary observable counters/debug without changing scalar/Matrix timing or coarse resource routing.
- [ ] Verify arithmetic dependent chains and independent initiation intervals; test default-off behavior.
- [ ] Save task report, diff and test output without a commit; review before the next implementation task.

### Task 2: Bounded vector-memory merge completion queue

**Files:** `src/cpu/o3/iew.cc/.hh`, `src/cpu/o3/issue_queue.cc/.hh`, `src/cpu/o3/dyn_inst.hh`, `src/cpu/o3/BaseO3CPU.py`, focused merge tests.

**Interfaces:** Shared scheduler admission reserves one merge entry per vector memory data-uop at the final `scheduleInst()` issue grant, after split preparation and before native FU/memory execution; `IEW::readyToFinish` stages a successful result; completion releases the reservation at the documented endpoint and uses the existing result/WB path. Native retries reuse the same reservation. Split preparation does not reserve merge entries, avoiding hold-and-wait between a younger prepared request and an older request selected on the same issue port. This is a coarse admission boundary, not RTL early watermark admission. Retain a configurable nonzero number of slots inside each enabled pool for actual per-thread LSQ heads; non-head new grants require occupancy below capacity minus reserve, while existing owners/replays reuse their token. Head lookup is O(1) and guarded against empty LQ/SQ. Total capacity is unchanged.

- [ ] Write and run a failing real-behavior test for capacity/backpressure and delayed vector result, including whole-register reload.
- [ ] Add default-off capacity, merge delay and completion-width configuration; reject overlapping legacy completion timers.
- [ ] Implement admission, ready-time queue, completion bandwidth, once-only accounting, squash/fault/drain/takeover cleanup and occupancy/rejection stats.
- [ ] Verify one data completion produces one result/WB and releases one entry; test replay and squash progress, default-off control.
- [ ] Save task report and validation; review before Task 3.

### Task 3: Universal scalar-source preparation uops

**Files:** new `src/arch/riscv/insts/vector_scalar.hh/.cc`, `src/arch/riscv/insts/static_inst.hh`, `src/arch/riscv/decoder.cc/.hh`, `RiscvDecoder.py`, `types.hh`, `regs/vector.hh`, `src/cpu/static_inst.hh`, O3/simple execution accessors, helper FU/opClass configuration, build registration and tests.

**Interfaces:** A helper-enabled decode-cache bit selects transformed macroops. Scan original source metadata, deduplicate `(register class,index)`, prepend one i2v/f2v per distinct source, replace only those scalar source slots with dedicated vector temporaries and mark scalar-bit reads. Original data-uop classes and source indexes remain intact. Vector configuration wrappers preserve VConfOp metadata required by fetch/decode/commit.

- [ ] Add failing decoding/execution tests for .vx/.vf, base+stride, whole-register, moves/slides, VSET with one/two scalar sources; assert immediate-only/vector-only cases add none.
- [ ] Add dedicated temporary IDs and helper uops; retain raw scalar bits, macro boundaries, actual dependence and result/WB behavior.
- [ ] Adapt scalar operand reads to prepared temporaries; handle two source operands, x0, FP boxing, alias/FMA/mask/tail and disabled vector-state faults.
- [ ] Ensure no duplicate preparation on LMUL data-uops and no collision with reduction/compress temporaries or shared decode cache.
- [ ] Build and verify focused tests and instruction difftest; audit the supported instruction source inventory for omissions.

### Task 4: Integration and evidence-backed regression

**Files:** configuration entry points, experiment scripts/reports and documentation.

- [ ] Freeze new binary/config/reference/image identities and snapshot incremental/reverse patch against the dirty starting state.
- [ ] Validate default-off compatibility; run timing-only, merge-only, helper-only and combined focused profiles.
- [ ] Run the four frozen operator performance images and 39 numerical/performance cases using unchanged seed/reference/DDR.
- [ ] Review cross-feature interactions, source preservation and required checks; fix actionable findings.
- [ ] Report implementation, timings, numerical/difftest health, performance differences, explicit coverage limits and rollback artifacts. Leave all work uncommitted.
