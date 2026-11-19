# VSET overlap

BaseO3CPU.enableVectorConfigOverlap defaults to False. Enable it with:

~~~sh
--param=system.cpu[0].enableVectorConfigOverlap=True
~~~

The option allows legal immediate-VTYPE vsetvli and vsetivli instructions to
use the existing renamed VL/VTYPE operands without Decode's global
serialize-before/after barriers. AVL and register dependencies, IQ/FU/WB
resources, exceptions, and ordered retirement still apply. vsetvl and illegal
immediate configurations retain serialization. This option models permission
to overlap; it does not implement an RTL VSET prediction table or internal
pipeline latency.

VSET stages its architectural vstart=0 write until retirement. Rename tracks
an ordered per-thread deque of pending VSET resets and serialization barriers.
A younger vector micro-op captures the latest dominating reset and reads its
logical VSTART as zero, including when deciding whether to eliminate old-vd.
An intervening serialized instruction cancels that proof. Commit removes
retired events, squash removes younger events, and reset, takeover, and thread
removal clear the state. Append and latest lookup are O(1); cleanup is amortized
O(1) per event, bounded by the in-flight instruction window.

The mask merge helper consumes its own renamed VL. Decode predicts and execute
publishes the same canonical VTYPE, including illegal vill results. Fetch
recovery preserves the full VTYPE and uses only surviving configurations from
the affected thread; a surviving variable configuration requires waiting for
its actual value. These functional changes also apply with overlap disabled.

The option does not enable old-vd elimination by itself. For the operator
regression's all-supported policy use:

~~~sh
--param=system.cpu[0].enableVectorOldVdElim=True
--param=system.cpu[0].vectorOldVdElimMode='"all"'
~~~

The existing conservative predicate, true aliased operands, FMA accumulator
sources, partial writes, and VL0 handling remain active.

Counters under system.cpu.rename:

| Counter | Meaning |
|---|---|
| vectorConfigOverlaps | Renamed immediate configurations permitted to overlap |
| vectorConfigSerialized | Configurations retaining serialization while the option is enabled |
| vectorConfigVstartForwards | Vector micro-ops capturing a dominating reset |
| vectorConfigStateSquashes | Pending reset/barrier events discarded by squash |

These are pipeline event counts and can include wrong-path instructions.
Decode and Rename debug flags expose eligibility, reset/barrier creation,
consumer capture, and rollback. Use a lifetime DB to compare a consumer's IQ/WB
time with its VSET's commit time; count matching retired instruction sequences.

The local validation artifacts and executable runners are in:

~~~text
/nfs/home/hujun/workspace/OurCompArchGroup/experiments/vset-overlap-model-20261027/
~~~

The directed images cover AVL/rd/rs1 rules, SEW/LMUL, VL0, mask/tail, true integer
aliases and FMA, VSTART reset and wrong-path preservation, typed branch recovery,
direct variable-VTYPE consumers, precise VS-off/illegal-VTYPE traps, and natural
late VL. General nonzero-VSTART execution and fault-only-first semantics retain
their existing support boundaries. Performance comparisons must keep the same
image, ROI, seed, DDR model, and DDR parameters.
