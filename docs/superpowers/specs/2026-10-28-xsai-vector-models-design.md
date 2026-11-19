# XSAI vector execution, merge and scalar-source model

The user authorized these three changes on `codex/xsai-timing-20261025` after reviewing the read-only diagnosis. HEAD is `fc65d533aa6dcfbb58afeaa155ce9129e72292df`. Existing dirty work is archived under `/nfs/home/hujun/workspace/OurCompArchGroup/experiments/xsai-vector-models-20261028/artifacts/dirty-source-before.tar.gz`. Do not commit, push, reset, modify the main checkout, NEMU, frozen images, or old experiments.

## Contract

1. Vector integer and FP operations select the actual RTL functional-unit timing, independently of native V3 coarse opClass/ports. Cover integer ALU/multiply/permute/misc/reduce and FP ALU/multiply/FMA/convert/reduce; identify division/sqrt separately rather than treating them as one-cycle ALU. Use frozen RTL and matching source to substantiate each value. Preserve pipelined initiation throughput. Defaults retain the existing timing; a CPU parameter explicitly enables the RTL map.
2. Add a bounded vector-memory merge completion queue. Native memory/forward/replay produces data, merge staging delays result publication and retains occupancy, existing result-to-WB remains separate. Shared admission must backpressure before capacity overflow; replay must not allocate twice. Squash/fault/drain/takeover must release entries. Unit-stride and whole-register requests are covered. A fixed-capacity queue, ready-time events and completion bandwidth are sufficient; do not mechanically replicate RTL signals or add total-cycle fitting delays.
3. Every vector instruction that actually reads IntRegClass/FloatRegClass inputs gets explicit i2v/f2v preparation uops, once per distinct scalar source per architectural macro. This includes arithmetic, moves, slides/gather, vector memory base/stride and vector configuration inputs. Data uops depend on the prepared value and read that value, without an extra scalar RF read. Preserve original data-uop type, old-vd source slots, aliases, VL/vtype/vstart/mask/tail, instruction encoding, faults and macro commit behavior. Configuration overlap remains enabled; no new serialization barrier.

## Implementation boundaries

New switches default off; the frozen accepted baseline stays a reproducible control. New experiments freeze a new binary/config tree and compare each factor and their combination using identical images, seed1, reference and DDR. Resource defaults stay native V3 vector IQ/ports and KMHV2 scalar/memory/Matrix. No blanket coarse FloatArith latency change or restoration of the old fixed preparation/response knobs.

Helpers use dedicated internal temporary registers with real renaming dependencies. Preparation lives in decoder/macro construction, not a timer in every data-uop. At most two distinct scalar architectural inputs are present in supported RVV encodings; enforce this bound explicitly, test two-input strided/config cases, keep internal reduction/compress temporaries distinct. Decode-cache keys distinguish helper-enabled instructions. O3 and simple execution accessors must recover the raw scalar bits from prepared vector temporaries.

Merge reservation uses a coarse boundary after split preparation, at the final
`scheduleInst()` issue grant before the native FU/memory path. Split preparation
does not reserve merge capacity: a younger pre-split owner can otherwise hold
the sole slot while an older selected request blocks that owner's issue port.
Native replays reuse the reservation granted on first issue. This boundary does
not reproduce RTL early merge-watermark admission or its oldest-request exception.

Each enabled pool retains `vectorMergeBufferOldestReserve` entries inside its
configured capacity for actual per-thread LSQ heads. Default reserve is 1;
enabled configurations require `1 <= reserve <= entries`, and disabled pools
ignore it. Existing owners/replays reuse their token first. New non-head
requests require occupancy below `entries - reserve`; actual LSQ heads can use
remaining capacity. Head identity comes from guarded O(1) LSQ head lookup, not
an ROB scan or IQ-relative age. With capacity 1 only LSQ heads receive new
reservations. This prevents a younger replay-dependent request from consuming
all capacity needed by an older load whose retirement permits stores to drain.
It is a conservative progress rule, with no overflow slot or fitted delay.

## Validation

Write failing focused tests before production changes. Use real decoding/execution where possible; helper count and exact RAW edges, functional values, per-type FU/result/WB intervals, independent initiation throughput, merge capacity/replay/squash release, true alias/FMA/mask/tail/VL cases are acceptance targets. Build RISCV gem5, run existing vector tests, same frozen four operators and then 39 numerical/performance cases with instruction difftest. Separate application correctness, guest exit, Matrix semantic checks, and RTL no-diff timing evidence. Report remaining latency/RTL coverage limits honestly rather than invent values.
