# Vector old_vd dependency elimination

The optional O3 mechanism removes a destination-merge operand when the vector
instruction overwrites its entire physical destination slice or may fill the
remaining elements with agnostic values. It does not alter vector split units,
LSQ ordering/replay, memory completion delay, FU latency or issue bandwidth.

## Configuration

`BaseO3CPU.enableVectorOldVdElim` defaults to `False`.
`BaseO3CPU.vectorOldVdElimMode` defaults to `"all"` and accepts:

| Mode | Scope |
| --- | --- |
| `all` | Rename and IQ, all supported instruction families |
| `rename-only` | Only the early Rename opportunity |
| `iq-late-only` | Only IQ admission/wakeup opportunities |
| `arithmetic-only` | Supported integer and floating-point arithmetic |
| `unit-stride-load-only` | Supported non-segment unit-stride loads |

For example, add these parameters to `configs/example/kmhv3.py`:

```sh
--param='system.cpu[0].enableVectorOldVdElim=True' \
--param='system.cpu[0].vectorOldVdElimMode="all"'
```

## Correctness contract

The shared predicate requires an eligible instruction, proof of zero vstart,
nonzero VL, no true old-destination computation, no partial physical slice,
`vm || vma`, and either `vta` or `VL == VLMAX`.

The initial whitelist is ordinary integer and floating-point vector arithmetic
and non-segment unit-stride loads with full destination slices. Integer
accumulators and floating-point FMA retain old_vd. Fractional LMUL, partial
EMUL, segmented, strided, indexed, fault-first, reduction and permutation paths
remain conservative. The partial-slice guard is stricter than RTL's ignoreWhole
predicate; broadening it requires proof of each micro-op's write coverage.

VL producers record nonzero/VLMAX results during legal execution. Normal
writeback publishes the summary before waking consumers; allocating a new VL
physical register clears the old summary. This patch has no summary-bypass or
vector-speculative-wakeup experiment parameters.

CSR serialization happens at IEW dispatch, after Rename. Rename therefore
tracks the most recent serializing instruction per thread and permits early
elimination only after real commit progress passes it. IQ admission captures
vstart after the serialization gate. Squash clamps a discarded barrier to the
surviving boundary; reset clears it. Nonzero or unproven vstart keeps old_vd.
This guard does not add general nonzero-vstart execution support to the ISA.

The dynamic instruction records whether its old_vd source was actually removed.
Only that decision selects agnostic initialization at execution. A mismatch
between that decision and the actual VL predicate, or an attempt to read the
removed source, is fatal. Existing upstream agnostic wrappers still define the
off-path result, including mask/tail rules and VL zero behavior.

IQ removal matches physical-register bucket, source slot and consumer identity.
An aliased true source such as `vadd.vv v8, v8, v9` keeps its separate edge.
Removal precedes ready/Invalid state changes so an old load's later cancel does
not reach an independent consumer. Other source wakeups, thread filters, LLDP,
split/ready queue routing, replay, squash and ROB commit remain on their existing
paths.

## Cost and observability

Summary lookup is O(1) and uses three bit vectors indexed by physical register.
Edge removal scans one bounded dependency bucket. The enabled wakeup path uses
a stable snapshot because removing an edge may change the traversed bucket;
the disabled path does not allocate or copy that snapshot. Multiple removals
can scan multiple buckets, bounded by in-flight instructions and operand count.

Rename and each IQ expose `vecOldVdIgnores`, `vecOldVdUnreadyIgnores`,
`vecOldVdLastSrcIgnores`, and integer/FP/unit-stride/other classifications.
Counts include speculative instructions and are not saved-cycle estimates.
Use `VectorOldVd` for decisions with stage, PC, sequence number, vstart proof,
VL summary and old-source readiness; use `Schedule` for precise edge removal,
source wakeups and issue/cancel events.

## Validation and performance interpretation

```sh
scons build/RISCV/gem5.opt --linker=gold -j48
scons build/RISCV/arch/riscv/old_vd_elim.test.opt --unit-test -j4
build/RISCV/arch/riscv/old_vd_elim.test.opt
```

See `microbench/vector_old_vd/README.md` for real O3/IQ functional regressions.
The synthetic tests check both removal and preservation, and include actual
load cancels and branch squashes. Current serialized vsetvl means they do not
prove all possible late VL-wakeup timing combinations.

For performance, compare the same binary, workload and configuration with only
`enableVectorOldVdElim` changed. Use ROI cycle measurements where available;
UART output and setup can dominate whole-program cycles. Split arithmetic and
load modes to attribute gains. Track dispatch stalls as the cause and use
rename/fetch stalls to understand propagated backpressure.

## Matrix configuration

The Matrix timing worktree supports the same opt-in parameters through
`configs/example/kmhv2_matrix.py`. Start with the load-only scope when
investigating quantized GEMM:

```sh
--param='system.cpu[0].enableVectorOldVdElim=True' \
--param='system.cpu[0].vectorOldVdElimMode="unit-stride-load-only"'
```

`--matrix-rtl-preset=xsai` selects CPU resources independently; it does not
enable old-vd elimination. The default enable parameter remains false. The
optional `VectorFloatMA` classification belongs to the floating-point stats
and arithmetic scope, while actual FMA instructions still retain their true
accumulator through `dependOldVd`.

This port reuses the validated core from `codex/rvv-old-vd`, including physical
VL summaries, zero-vstart proof, exact IQ edge removal and dynamic execution
initialization. It preserves the existing Matrix RMisc paths, LLDP, LSQ,
functional-unit timing, wakeup configuration and reduction-tree option. The
source cleanup also omits the unused non-FMA `vs3` operand irrespective of the
enable flag; OFF timing equivalence is measured on the frozen operator suite,
not assumed for every possible workload.

Repeated full writes to one architectural vector register can have large gains:
without elimination they form a serial old_vd chain; with elimination independent
physical destinations can use multiple existing issue ports. This mechanism
can be conservative in instruction coverage while strongly accelerating a
workload that repeatedly matches its whitelist. NEMU difftest and negative
dependency tests support functional correctness, not RTL cycle equivalence.
In particular the current model groups vector FP operations under
`VectorFloatArith`; a synthetic vfdiv is not proof of a calibrated RTL divider.
