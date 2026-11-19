# Fixed vector timing

This opt-in O3 model folds vector address/scalar moves and split/merge staging
into fixed timing delays. It implements the requested simple timing model;
it does not reproduce RTL helper-uop counts, merge watermarks or port contention.

The first issue delay begins only when the instruction's operands and memory
dependencies are ready. The instruction remains in its IQ until the delay
expires and normal selection succeeds. Expiry rechecks dependencies, including
load-cancel recovery. A dynamic instruction pays this delay once; memory replay
does not repeat it. Commit removes the timing record, and squash removes both
the record and any pending event references.

Successful completion can be delayed before bypass and WB. Memory and arithmetic
have independent delays, so their completion queue is ordered by deadline. An
older memory instruction cannot hold a younger arithmetic completion behind it
merely because its configured delay is longer. Existing global WB limits still
apply. Faulting completions use the existing exception path.
If the scheduler has speculative vector wakeup routes, their wakeup time includes
the arithmetic completion delay as well, keeping consumers aligned with bypass
availability without extending FU occupancy.

All parameters are CPU cycle counts and default to zero:

| Parameter | Scope |
|---|---|
| vectorAddressPrepareDelay | Added once to vector memory issue preparation when an integer source is present |
| vectorLoadIssueDelay | Added first-ready delay for vector loads |
| vectorStoreIssueDelay | Added first-ready delay for vector stores |
| vectorScalarPrepareDelay | Added first-ready delay for vector arithmetic micro-ops with a scalar FP source |
| vectorMemCompletionDelay | Existing completion-to-WB delay for supported vector memory opclasses |
| vectorArithCompletionDelay | Completion-to-WB delay for vector non-memory instructions, excluding vector configuration |

`configs/example/kmhv2_matrix.py --matrix-vector-fixed-timing` selects address
preparation 3, load/store issue 4/4, scalar FP preparation 3, memory completion 4,
and arithmetic completion 1. Thus a vector load with an integer base receives
seven cycles of first-ready delay. Each setting can be overridden with the usual
`--param='system.cpu[0].parameter=value'`. The resource preset and old-vd
elimination remain separately selectable.

This is per-data-uop timing. It does not insert architectural instructions or
reserve an extra ROB/physical-register entry for a helper. Preparation begins
after all existing source dependencies are ready, rather than executing an
independent helper while other operands are still pending. Cache service and
memory ordering are determined by the existing memory model.

The IQ deadline map/event queue uses O(log Q) insertion and release and is bounded
by in-flight IQ/ROB instructions. No additional full-queue scan runs each cycle.
The vector completion queue is bounded by ROB residency; squash scans that
bounded queue. `VectorFixedTiming` emits enqueue/expire/release/squash events.
IQ counters distinguish load, store and scalar-FP delays; IEW counters distinguish
memory and arithmetic completion staging. Summed configured delay cycles are not
exposed application stall cycles and must not be added across overlapping uops.
