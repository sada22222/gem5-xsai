# Matrix GEMM difftest

This work adds synchronous instruction-level Matrix checking to the KMHV2
full-system preset. The original timing implementation recorded its results and binary provenance in
`build/matrix-difftest-20261020/`; the final report there covers that revision. A successful build or an available NEMU export alone does
not establish a difftest pass.

## Architectural configuration and instruction identity

Each RISC-V ISA instance stores eight raw `mcfg` values in architectural misc
register slots. Reset clears them, the existing ISA checkpoint container saves
them, and `copyRegsFrom` copies them explicitly. Existing checkpoints with a
shorter misc register array initialize the appended slots to zero.

`msetcfg` uses rd as its selector and rs1 as its scalar source. Its misc write
uses O3's existing deferred write mechanism and takes effect at commit. The
first implementation serializes configuration instructions before and after
execution. This is a conservative control-path performance boundary; it does
not insert delays into the asynchronous Matrix backend.

`mgetcfg` writes the scalar integer destination through the generated writeback
path. XSAI's actual BitPat allows all five rs1 bits, while DecodeUnit selects
`rs1[2:0]`. GEM5 follows that RTL behavior. The NEMU execution helper instead
traps for selectors above seven, so those encodings have a separate DUT test.

The RTL accepts table selector zero and type codes 0 through 12, and preserves
the upper raw configuration bits. GEM5 follows those rules. NEMU's msetcfg
helper only checks the destination index; it accepts unsupported type/table
values. Negative tests for those differences run without difftest. No NEMU ISA
compatibility patch is used to hide a DUT discrepancy.

ISA execution and MLS produce the same `CuteRequest` used by the AMU and
backend. A dynamic instruction holds an optional request and binds its sequence,
thread, and PC when staging it; ROB validates that request without converting a
second payload representation. Squash/replay clears the optional request through
the existing transient-state path.

Every dynamic instruction freezes its configuration on first use. MLS replay
reuses that frozen state. Requests and completions carry thread identity and a
CPU-global sequence number; PC is diagnostic information. Multiple executions
of one PC have different owners and result snapshots.

## Results and reference state

The backend captures `shared_ptr<const MatrixTensor>` snapshots at register
writeback, before another instruction can overwrite the shared register. The
snapshot describes the actual active rectangle. NEMU buffers always have full
physical capacity: 8192 bytes for a tile register and 65536 for an accumulator,
with physical row spans of 64 and 512 bytes respectively.

GEM5's internal B tensor is K by N. The architecture and NEMU use N by K.
Normal MLB addresses and snapshot packing perform that conversion. The
MemoryLoader regression includes nonsymmetric values and both transpose
address views, so an all-ones input cannot mask the difference.

Load results are compared through `difftest_amu_exec`. Full-register mzero is
checked over every byte. Stores read only their configured active rectangle,
including after a full-register zero. Previously verified bytes outside an
active load/MMA rectangle are preserved in the full reference buffer rather
than zero-filled as if the instruction had written them.

MMA verification calls `difftest_amu_lazy` with full-size A, B, and old-C
buffers, then independently recomputes every active output element. The
checker uses NEMU's physical row spans and scalar arithmetic separate from
the backend computation. Signed and unsigned byte inputs are extended
explicitly, and accumulation uses unsigned 32-bit arithmetic for modulo
2^32 behavior. No reference call advances the related execution chain between
lazy installation and successful verification. A failure reports thread,
sequence number, PC, register numbers, M/N/K, element coordinates, expected
bits, and actual bits.

Ordinary asynchronous results advance the reference in submission order,
using saved completion results even when the backend finishes out of order.
Release is handled at its actual completion boundary, as in XSAI's software
ROB. It may pass unfinished older non-stores, but never an unfinished older
Matrix store. A later reset invalidates releases from the earlier generation.
Reset and acquire consume the dedicated NEMU synchronization event interface.
Reference exports and fixed register geometry are validated once at initialization;
per-instruction checks retain the changing configuration and result comparisons.

## Store requests and completion

The checker observes the address, data, and byte enables of accepted packets
at the CPU Matrix memory port. It independently constructs the expected
physical byte addresses from the instruction's base, stride, frozen page
mapping, and verified source register. It checks the mask and data for each
attempt, the coverage of final writes, and the associated responses. Expected
bytes and coverage masks are grouped by 64-byte line, including partial lines.
The timing packet's sender state owns the request, including the actual data
and byte enables captured before acceptance. Its response directly carries that
record into the checker, without a second pending-packet lookup. Only responded
store attempts are retained for data/coverage checks. The port's live-source table
and accepted/completed counters detect unfinished traffic; preparation remains a
separate phase from final access. Scalar CPU readback after release/acquire checks
visibility through the caches, with row-tail guards checking partial-line
preservation.

The existing L2 transaction protocol can return a preparation response to an
initial direct access, followed by a continuation access. These are distinct
attempts. Preparation does not establish store visibility; the final
WriteResp does. The checking ledger distinguishes these phases and does not
count a preparation plus its continuation as two architectural writes.

At process exit, successful difftest runs must have no pending owners,
checking entries, backend work, memory sources, or unconsumed NEMU control,
synchronization, and matrix-store events. The exit log reports submitted, completed, and
checked operations, operation-specific counts, stale releases, completion
reordering, preparation responses, and accepted/completed memory attempts.

## Supported input domain

The current backend supports INT8/UINT8 times INT8/UINT8 to INT32, without
saturation, for M in 8..128 in multiples of eight, N=128, and K=32 or 64.
The decoded load/store subset is MLA, MLB, MLC, MSC, and MSCT. Tile loads accept
configured INT8/UINT8 and FP16 widths; accumulator loads/stores use INT32.
The full-system arithmetic validation uses initialized accumulators.

Mzero currently supports accumulator registers. Other arithmetic types,
transpose opcodes outside the decoded subset, minit, saturation, and other
unsupported backend requests produce explicit illegal-instruction faults.
The guest enables Matrix state through mstatus. Arbitrary reshaping or type
reinterpretation of previously loaded partial register contents is not an
acceptance claim of this first backend implementation.

Historical configuration-only save, restore, and CPU-copy validation used
an Atomic full-system fixture with RV64G input and ordinary TLBs. It verified
all eight raw values in the saved ISA, reserialized the live restored ISA,
and checked both ISA instances after `takeOverFrom`. These results do not
establish restored NEMU execution continuity.

The normal O3 frontend's `Fetch::drainStall` is empty in the starting revision,
so O3 native checkpoint attempts keep fetching and do not finish draining.
The default shared L2 TLB also serializes entries without the L1 free list
used by its restore path, producing a null Entry0 on restore. Those unrelated
frontend/TLB sources are not modified. The small ISA fixture uses a supported
ordinary TLB configuration instead. Active Matrix register checkpointing and
O3 CPU switching retain the backend's existing explicit prohibition.

## Reproduction

Run from the GEM5 checkout with a separately prepared raw Matrix workload
image and a compatible external NEMU shared library. See the
[Matrix README](xsai/README.md) for reference configuration,
the pinned REF, and the GEM5 entry point:

```bash
scons build/RISCV_MATRIX/gem5.opt --default=RISCV --enable-matrix --linker=gold -j32

MATRIX_REF_SO=/absolute/path/to/riscv64-nemu-interpreter-so
./build/RISCV_MATRIX/gem5.opt --outdir=build/matrix-difftest-run \
  configs/example/kmhv2_matrix.py \
  --raw-cpt --generic-rv-cpt=/path/to/matrix-workload.bin \
  --difftest-ref-so="$MATRIX_REF_SO" \
  --enable-difftest --enable-riscv-vector --warmup-insts-no-switch=0 \
  --maxinsts=50000000 --mem-size=128MB --mem-type=SimpleMemory \
  --abs-max-tick=100000000000
```

The build enables Matrix with `--enable-matrix`. The Matrix runtime preset
enables the backend, memory port, and Matrix L2 resources. Ordinary
scalar/vector presets keep the Matrix runtime path disabled.

The command selects full-system mode, `--raw-cpt` for the flat image, actual
difftest, and an explicit reference path. A raw image does not require
AM_HOME or an external checkpoint restorer. The workload must initialize
Matrix configuration and state, synchronize outstanding operations, and
check its final results. GNU RISC-V GCC can encode Matrix instructions with
`.insn` and `.word` when the assembler lacks the corresponding mnemonics.

The Matrix changes do not alter the upstream reference-management tools or
ordinary CI. The runtime command loads the supplied shared library directly.
Record its source version, actual Kconfig, ABI size, and SHA256. GEM5 checks
native geometry and required reference exports before copying DUT state.

For fault injection, set `GEM5_MATRIX_TEST_FAULT` to `mma`, `store-mask`, or
`store-data` when running a workload that exercises the corresponding path.
The MMA fault flips an actual output bit before writeback and snapshot
capture. The mask fault clears an enabled byte on an outgoing StoreC packet.
The data fault flips an enabled byte in the real packet after sender-state
construction. Verification must check that the matching Matrix mismatch is
reported; an unrelated nonzero exit does not establish fault detection.

## Original r50 migration

The original r50 Makefile selects case 16 in `../ame0.6-align/test.c` with
50 repetitions and scalar setup, reference, and compare enabled. Its
`align_matrix.h` uses old mnemonics including mzero1r, mlae8, mlbe8, mlce32,
mmacc.w.b, msce32, and token synchronization names, and does not initialize
mcfg. Its dimensions are already 128 by 64 by 128, within the current backend's
supported geometry. Migration needs new encoding wrappers, explicit mcfg
initialization, and checked register numbering and B layout; the scalar
reference and all-element comparison should be retained. The original source
and binaries are preserved, and no r50 pass is inferred from the new tests.
