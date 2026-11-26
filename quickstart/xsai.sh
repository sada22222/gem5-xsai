#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"
case "${1:-}" in
    build)
        cmake -S ext/dramsim3/DRAMsim3 -B build/dramsim3 \
            -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5
        cmake --build build/dramsim3 --target dramsim3 -j "${JOBS:-8}"
        exec scons build/RISCV_MATRIX/gem5.opt --default=RISCV \
            --enable-matrix --gold-linker -j "${JOBS:-8}"
        ;;
    run)
        diff_args=(--disable-difftest)
        ;;
    difftest)
        diff_args=(--enable-difftest "--difftest-ref-so=${GCBV_REF_SO:-$root/quickstart/matrix-reference.so}")
        ;;
    *)
        echo "Usage: $0 {build|run|difftest} [raw-image.bin [config options...]]" >&2
        exit 2
        ;;
esac

image=$(realpath -- "${2:-quickstart/formal-gemm-tile-aligned-test.bin}")
out="$root/m5out/xsai-$1"
mkdir -p "$out/ext/dramsim3/DRAMsim3"
cd "$out"
exec "$root/build/RISCV_MATRIX/gem5.opt" --listener-mode=off --outdir="$out" \
    "$root/quickstart/run.py" --raw-cpt "--generic-rv-cpt=$image" \
    "${diff_args[@]}" --enable-riscv-vector --warmup-insts-no-switch=0 \
    --cpu-clock=3GHz --mem-size=512MB --mem-type=DRAMsim3 \
    "--dramsim3-ini=$root/quickstart/XiangShan.ini" --l2_size=2MB --l2_slices=8 \
    "${@:3}"
