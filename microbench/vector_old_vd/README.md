# RVV old_vd integration regression

This runner executes the real KMHV3 O3 CPU, IQ, wakeup, LSQ and recovery paths.
Each bare-metal image runs with elimination disabled and enabled. The enabled
tests use `iq-late-only` to exercise dependency edge removal in the actual IQ.
The vstart case uses `all` to check both Rename and IQ guards.

```sh
python3 microbench/vector_old_vd/run.py \
  --tool-prefix=/path/to/riscv64-unknown-linux-gnu- \
  --ref=/path/to/riscv64-nemu-interpreter-so \
  --out=/tmp/vector-old-vd-regression
```

Build `build/RISCV/gem5.opt` first. The tool prefix must provide `as`, `ld`,
`objcopy` and `nm` with RVV support. The output directory stores raw images,
symbols, exact commands, config/stats, decision/scheduler traces and a JSON
summary. A failure to compute the expected result loops until the instruction
limit; only success executes the XiangShan m5-exit instruction.

Cases cover:

- Aliased old_vd and a true arithmetic source: remove only the merge edge.
- Floating-point FMA: preserve the true accumulator dependency.
- Mask/tail undisturbed and VL zero: retain the old destination.
- Nonzero vstart: reject elimination in both stages.
- A cold old-destination load: remove its edge before it issues a load cancel.
- Alternating branch outcomes and repeated vsetvl: squash and physical VL reuse.

NEMU difftest is enabled for every case except the vstart guard case. Ordinary
nonzero-vstart arithmetic is outside the upstream ISA path's supported contract;
that case only verifies rejection of elimination, not architectural vstart
execution. It does not compare those unsupported results with NEMU.

Current upstream decode serializes vector configuration instructions. Delaying
the AVL producer exercises this barrier and IQ admission, but does not establish
coverage of a VL writeback arriving after a consumer is already waiting in IQ.
The implementation retains that late recheck path for such producers; the
helper test for it must not be mistaken for end-to-end coverage of that timing.
