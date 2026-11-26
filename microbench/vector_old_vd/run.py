#!/usr/bin/env python3
"""Drive the real KMHV3 O3/IQ, with functional checks and PC-scoped decisions."""
import argparse
import hashlib
import json
import re
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CASES = {
    0: "alias_raw",
    1: "fma_raw",
    2: "mask_tail",
    3: "vl_zero",
    4: "vstart_guard",
    5: "iq_load_cancel",
    6: "squash_vl_reuse",
}


def call(cmd, log=None):
    if log:
        with log.open("w") as out:
            subprocess.run(
                cmd,
                cwd=ROOT,
                stdout=out,
                stderr=subprocess.STDOUT,
                check=True,
                timeout=240,
            )
    else:
        return subprocess.check_output(cmd, cwd=ROOT, text=True)


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument("--gem5", default="build/RISCV/gem5.opt")
    parser.add_argument("--tool-prefix", required=True)
    parser.add_argument("--ref", required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    results = []
    gem5 = str((ROOT / args.gem5).resolve())
    for case, name in CASES.items():
        base = out / name
        call(
            [
                args.tool_prefix + "as",
                "-march=rv64gcv",
                "--defsym",
                f"CASE={case}",
                "-o",
                str(base.with_suffix(".o")),
                str(Path(__file__).with_name("old_vd.S")),
            ]
        )
        call(
            [
                args.tool_prefix + "ld",
                "-Ttext=0x80000000",
                "-o",
                str(base.with_suffix(".elf")),
                str(base.with_suffix(".o")),
            ]
        )
        call(
            [
                args.tool_prefix + "objcopy",
                "-O",
                "binary",
                str(base.with_suffix(".elf")),
                str(base.with_suffix(".bin")),
            ]
        )
        symbols = call(
            [args.tool_prefix + "nm", str(base.with_suffix(".elf"))]
        )
        pc = int(re.search(r"^([0-9a-f]+) . candidate$", symbols, re.M)[1], 16)
        # on exercises actual late IQ removal, off is the same binary/config.
        for enabled in [False, True]:
            run_dir = out / f'{name}_{"on" if enabled else "off"}'
            cmd = [
                gem5,
                "-d",
                str(run_dir),
                "--debug-flags=VectorOldVd,Schedule",
                "--debug-file=iq.trace",
                "configs/example/kmhv3.py",
                "--raw-cpt",
                "--generic-rv-cpt=" + str(base.with_suffix(".bin")),
                "--maxinsts=200000",
                "--mem-size=256MB",
                "--difftest-ref-so=" + args.ref,
                "--param=system.cpu[0].enableVectorOldVdElim=" + str(enabled),
                '--param=system.cpu[0].vectorOldVdElimMode="'
                + ("all" if case == 4 else "iq-late-only")
                + '"',
            ]
            # Nonzero vstart arithmetic is not implemented by the upstream
            # ISA path. Test only its elimination guard against the off run.
            if case == 4:
                cmd.append("--disable-difftest")
            log = out / f"{run_dir.name}.log"
            call(cmd, log)
            text = log.read_text()
            assert "because m5_exit instruction encountered" in text, (
                name,
                log,
            )
            trace = (run_dir / "iq.trace").read_text()
            decisions = [
                line
                for line in trace.splitlines()
                if f"pc={pc:#x} " in line and "decision " in line
            ]
            if enabled:
                assert decisions, (name, "no real IQ decision at candidate PC")
                if case in [0, 5, 6]:
                    assert any("ignore=1" in x for x in decisions), (
                        name,
                        decisions[:3],
                    )
                else:
                    assert all("ignore=0" in x for x in decisions), (
                        name,
                        decisions[:3],
                    )
                if case == 4:
                    assert all("vstart_zero=0" in x for x in decisions)
                if case in [0, 5]:
                    sequences = {
                        re.search(r"sn=(\d+)", x)[1] for x in decisions
                    }
                    removed = [
                        m
                        for m in re.finditer(
                            r"\[sn:(\d+)\] removed (\d+) old_vd", trace
                        )
                        if m[1] in sequences and int(m[2]) > 0
                    ]
                    assert removed, (
                        name,
                        "did not exercise real IQ edge removal",
                    )
                if case == 5:
                    assert "cancel consumers" in trace
                if case == 6:
                    assert trace.count("doSquash until") > 1
            else:
                assert not decisions, (name, "elimination ran with toggle off")
            results.append(
                dict(
                    case=name,
                    enabled=enabled,
                    pc=hex(pc),
                    decisions=len(decisions),
                    eliminates=sum("ignore=1" in x for x in decisions),
                    cancels=trace.count("cancel consumers"),
                    squashes=trace.count("doSquash until"),
                    command=cmd,
                    log=str(log),
                )
            )
            (out / "results.json").write_text(
                json.dumps(results, indent=2) + "\n"
            )
            print(name, enabled, "PASS", flush=True)
    (out / "binary.sha256").write_text(
        hashlib.sha256(Path(gem5).read_bytes()).hexdigest() + "\n"
    )


if __name__ == "__main__":
    main()
