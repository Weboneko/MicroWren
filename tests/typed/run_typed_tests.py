#!/usr/bin/env python3
"""Run gradual-type, value-struct, and .mwb XIP (-O0 & -O3) round-trip tests."""

import os
import subprocess
import sys
import tempfile


def normalize_output(text: str) -> str:
    return "\n".join(line for line in text.splitlines() if not line.startswith("elapsed:"))


def main() -> int:
    if len(sys.argv) < 4:
        print(f"Usage: {sys.argv[0]} <mwren-cli> <mwren-cc> <repo-root>", file=sys.stderr)
        return 2

    cli = sys.argv[1]
    cc = sys.argv[2]
    root = sys.argv[3]

    positive_scripts = [
        "tests/typed/contextual_struct_var.wren",
        "tests/typed/strict_vec3_loop.wren",
        "tests/typed/typed_methods.wren",
        "benchmarks/for_typed.wren",
        "benchmarks/vec3_fma_typed.wren",
    ]
    error_script = "tests/typed/boundary_type_error.wren"

    with tempfile.TemporaryDirectory() as td:
        for rel in positive_scripts:
            path = os.path.join(root, rel)
            src_run = subprocess.run([cli, path], capture_output=True, text=True)
            if src_run.returncode != 0:
                print(f"FAIL source {rel} (rc={src_run.returncode}): {src_run.stderr}", file=sys.stderr)
                return 1
            expected = normalize_output(src_run.stdout)

            for opt, tgt in (("-O0", "generic"), ("-O3", "arm"), ("-O3", "xtensa"), ("-O3", "riscv")):
                mwb_path = os.path.join(td, f"{os.path.basename(rel)}_{opt}_{tgt}.mwb")
                cc_run = subprocess.run(
                    [cc, opt, f"--target={tgt}", "-o", mwb_path, path],
                    capture_output=True,
                    text=True,
                )
                if cc_run.returncode != 0:
                    print(f"FAIL mwren-cc {opt} {tgt} {rel}: {cc_run.stderr}", file=sys.stderr)
                    return 1
                mwb_run = subprocess.run([cli, "--mwb", mwb_path], capture_output=True, text=True)
                if mwb_run.returncode != 0:
                    print(f"FAIL mwb {opt} {tgt} {rel}: {mwb_run.stderr}", file=sys.stderr)
                    return 1
                got = normalize_output(mwb_run.stdout)
                if got != expected:
                    print(
                        f"FAIL output mismatch {rel} ({opt} {tgt}):\n  expected: {expected!r}\n  got:      {got!r}",
                        file=sys.stderr,
                    )
                    return 1

        # Negative boundary type-error test (source + -O3 .mwb)
        err_path = os.path.join(root, error_script)
        err_src = subprocess.run([cli, err_path], capture_output=True, text=True)
        if err_src.returncode == 0 or "TypeError" not in err_src.stderr:
            print(f"FAIL expected TypeError on {error_script}, got rc={err_src.returncode} {err_src.stderr!r}", file=sys.stderr)
            return 1
        err_mwb = os.path.join(td, "boundary_err.mwb")
        cc_err = subprocess.run([cc, "-O3", "-o", err_mwb, err_path], capture_output=True, text=True)
        if cc_err.returncode != 0:
            print(f"FAIL mwren-cc on {error_script}: {cc_err.stderr}", file=sys.stderr)
            return 1
        mwb_err = subprocess.run([cli, "--mwb", err_mwb], capture_output=True, text=True)
        if mwb_err.returncode == 0 or "TypeError" not in mwb_err.stderr:
            print(f"FAIL expected mwb TypeError on {error_script}, got rc={mwb_err.returncode} {mwb_err.stderr!r}", file=sys.stderr)
            return 1

        # Verify --solidify --eval-const and --emit-c-structs succeed cleanly
        vec3_path = os.path.join(root, "benchmarks/vec3_fma_typed.wren")
        solid_h = os.path.join(td, "solid.h")
        structs_h = os.path.join(td, "structs.h")
        sol_run = subprocess.run(
            [cc, "-O3", "--target=arm", "--solidify", solid_h, "--eval-const", "--emit-c-structs", structs_h, vec3_path],
            capture_output=True,
            text=True,
        )
        if sol_run.returncode != 0 or not os.path.isfile(solid_h) or not os.path.isfile(structs_h):
            print(f"FAIL solidify/emit-c-structs: {sol_run.stderr}", file=sys.stderr)
            return 1

    print(f"test_typed_and_mwb: PASSED ({len(positive_scripts) + 1} scripts x source + -O0/-O3 XIP + solidify)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
