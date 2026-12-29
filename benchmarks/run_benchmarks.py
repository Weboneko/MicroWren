#!/usr/bin/env python3
"""Head-to-head MicroWren vs Upstream Wren 0.4 Benchmark & Binary Size Audit."""

import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WREN_DIR = Path("/Users/matas/Documents/GitHub/wren")
WREN_BIN = ROOT / "build-wren-ref" / "wren_cli"


def build_upstream_wren():
    if WREN_BIN.exists():
        return True
    if not (WREN_DIR / "src/vm/wren_vm.c").exists():
        return False
    WREN_BIN.parent.mkdir(parents=True, exist_ok=True)
    # Build minimal upstream Wren 0.4 CLI runner (-O3) for apples-to-apples comparison
    driver = WREN_BIN.parent / "driver.c"
    driver.write_text(r'''
#include "wren.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void write_fn(WrenVM* vm, const char* text) { (void)vm; fputs(text, stdout); }
static void error_fn(WrenVM* vm, WrenErrorType t, const char* m, int line, const char* msg) {
  (void)vm; (void)t;
  fprintf(stderr, "[%s:%d] %s\n", m ? m : "", line, msg ? msg : "");
}

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  FILE* f = fopen(argv[1], "rb");
  if (!f) return 1;
  fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
  char* src = (char*)malloc((size_t)sz + 1);
  size_t n = fread(src, 1, (size_t)sz, f); src[n] = '\0'; fclose(f);

  WrenConfiguration cfg;
  wrenInitConfiguration(&cfg);
  cfg.writeFn = write_fn;
  cfg.errorFn = error_fn;
  WrenVM* vm = wrenNewVM(&cfg);
  WrenInterpretResult r = wrenInterpret(vm, "main", src);
  wrenFreeVM(vm);
  free(src);
  return r == WREN_RESULT_SUCCESS ? 0 : 1;
}
''', encoding="utf-8")

    srcs = sorted(str(p) for p in (WREN_DIR / "src/vm").glob("*.c"))
    srcs += sorted(str(p) for p in (WREN_DIR / "src/optional").glob("*.c"))
    srcs.append(str(driver))
    cmd = [
        "cc", "-O3", "-DNDEBUG",
        f"-I{WREN_DIR}/src/include",
        f"-I{WREN_DIR}/src/vm",
        f"-I{WREN_DIR}/src/optional",
        *srcs, "-lm", "-o", str(WREN_BIN),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        print(f"Warning: could not build upstream Wren ref: {res.stderr}", file=sys.stderr)
        return False
    return True


def median_ms(cmd, runs=5):
    times = []
    out_first = ""
    for i in range(runs):
        t0 = time.perf_counter()
        res = subprocess.run(cmd, capture_output=True, text=True)
        dt = (time.perf_counter() - t0) * 1000.0
        if res.returncode != 0:
            return None, res.stderr.strip()
        if i == 0:
            out_first = res.stdout.splitlines()[0] if res.stdout.splitlines() else ""
        times.append(dt)
    times.sort()
    return times[len(times) // 2], out_first


def main():
    has_wren = build_upstream_wren()
    mw_cli = str(ROOT / "build-tail/mwren-cli")
    mw_cc = str(ROOT / "build-tail/mwren-cc")
    mw_min_cli = str(ROOT / "build-min/mwren-cli")

    print("=== MicroWren vs Upstream Wren 0.4 Head-to-Head Benchmarks (median of 5 runs) ===")
    benches = [
        ("for_untyped (1M)", ROOT / "benchmarks/for_untyped.wren", True),
        ("for_typed #!strict (1M)", ROOT / "benchmarks/for_typed.wren", False),
        ("fib_untyped (fib 28)", ROOT / "benchmarks/fib_untyped.wren", True),
        ("vec3_fma_typed (500k)", ROOT / "benchmarks/vec3_fma_typed.wren", False),
    ]

    for label, path, run_upstream in benches:
        mwb = Path("/tmp") / (path.stem + ".mwb")
        subprocess.run([mw_cc, "-O3", str(path), "-o", str(mwb)], check=True)
        mw_t, mw_out = median_ms([mw_cli, str(path)])
        xip_t, xip_out = median_ms([mw_cli, "--mwb", str(mwb)])
        min_t, _ = median_ms([mw_min_cli, "--mwb", str(mwb)])
        line = f"  {label:26s} | mwren-tail={mw_t:6.2f}ms | mwren-xip={xip_t:6.2f}ms | vm-only-switch={min_t:6.2f}ms | out={mw_out}"
        if has_wren and run_upstream:
            w_t, w_out = median_ms([str(WREN_BIN), str(path)])
            if w_t:
                speedup = w_t / xip_t if xip_t else 0.0
                line += f" | upstream-wren={w_t:6.2f}ms ({speedup:.2f}x)"
        print(line)

    print("\n=== Library Object Footprint Audit (arm64 host -Os reference) ===")
    for name, lib in [
        ("VM-only minimal (build-min, MW_OPT_COMPILER=0)", ROOT / "build-min/libmwren.a"),
        ("Full Release tailcall (build-tail, MW_OPT_COMPILER=1)", ROOT / "build-tail/libmwren.a"),
    ]:
        if lib.exists():
            sz = lib.stat().st_size
            out = subprocess.run(["size", str(lib)], capture_output=True, text=True).stdout
            text_sum = 0
            data_sum = 0
            bss_sum = 0
            for ln in out.splitlines():
                parts = ln.split()
                if len(parts) >= 4 and parts[0].isdigit():
                    text_sum += int(parts[0])
                    data_sum += int(parts[1])
                    bss_sum += int(parts[2])
            print(f"  {name}: __TEXT={text_sum} B ({text_sum/1024:.1f} KB), __DATA={data_sum} B, __BSS={bss_sum} B, archive={sz} B")


if __name__ == "__main__":
    main()
