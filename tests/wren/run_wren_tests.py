#!/usr/bin/env python3
"""MicroWren Upstream Wren 0.4 Conformance Runner (interp & XIP modes)."""

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

EXPECT_RE = re.compile(r"// expect: ?(.*)")
EXPECT_ERR_RE = re.compile(r"// expect error")
EXPECT_ERR_LINE_RE = re.compile(r"// \[line (\d+)\] Error")
EXPECT_RT_ERR_RE = re.compile(r"// expect runtime error: (.+)")
NONTEST_RE = re.compile(r"// nontest")


def parse_expectations(path: Path):
    text = path.read_text(encoding="utf-8", errors="replace")
    if NONTEST_RE.search(text):
        return None
    expected_out = []
    expect_compile_err = False
    expect_runtime_err = False
    for line in text.splitlines():
        m = EXPECT_RE.search(line)
        if m:
            expected_out.append(m.group(1))
        if EXPECT_ERR_RE.search(line) or EXPECT_ERR_LINE_RE.search(line):
            expect_compile_err = True
        if EXPECT_RT_ERR_RE.search(line):
            expect_runtime_err = True
    return {
        "stdout": expected_out,
        "compile_err": expect_compile_err,
        "runtime_err": expect_runtime_err,
    }


def run_one(cli: str, path: Path, mode: str, mwb_cc: str | None, tmpdir: Path):
    exp = parse_expectations(path)
    if exp is None:
        return "skip", ""

    cmd = [cli, str(path)]
    if mode == "xip" and mwb_cc:
        mwb_out = tmpdir / (path.stem + ".mwb")
        cc_res = subprocess.run([mwb_cc, str(path), "-o", str(mwb_out)],
                                capture_output=True, text=True, timeout=5)
        if cc_res.returncode != 0:
            if exp["compile_err"]:
                return "pass", ""
            return "fail", f"mwren-cc failed: {cc_res.stderr.strip()}"
        cmd = [cli, "--mwb", str(mwb_out)]

    try:
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=3)
    except subprocess.TimeoutExpired:
        return "fail", "timeout"

    if exp["compile_err"]:
        return ("pass", "") if res.returncode != 0 else ("fail", "expected compile error, got exit 0")
    if exp["runtime_err"]:
        return ("pass", "") if res.returncode != 0 else ("fail", "expected runtime error, got exit 0")

    if res.returncode != 0:
        return "fail", f"exit {res.returncode}: {res.stderr.strip()}"

    actual_lines = res.stdout.splitlines()
    if actual_lines != exp["stdout"]:
        return "fail", f"stdout mismatch: got {actual_lines[:3]!r}, want {exp['stdout'][:3]!r}"
    return "pass", ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cli", default="build-tail/mwren-cli")
    ap.add_argument("--cc", default=None)
    ap.add_argument("--mode", choices=["interp", "xip"], default="interp")
    ap.add_argument("--suite", default="/Users/matas/Documents/GitHub/wren/test")
    ap.add_argument("--filter", default="")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    root = Path(args.suite)
    if not root.exists():
        print(f"Test suite not found: {root}", file=sys.stderr)
        return 1

    tests = sorted(
        p for p in root.rglob("*.wren")
        if "benchmark" not in p.parts and "api" not in p.parts
        and (not args.filter or args.filter in str(p))
    )

    passed = failed = skipped = 0
    by_dir = {}
    tmpdir = Path("/tmp/mwren_xip_tests")
    tmpdir.mkdir(parents=True, exist_ok=True)

    for p in tests:
        rel = p.relative_to(root)
        cat = str(rel.parts[0]) if len(rel.parts) > 1 else "."
        st, msg = run_one(args.cli, p, args.mode, args.cc, tmpdir)
        by_dir.setdefault(cat, [0, 0, 0])
        if st == "pass":
            passed += 1
            by_dir[cat][0] += 1
        elif st == "skip":
            skipped += 1
            by_dir[cat][2] += 1
        else:
            failed += 1
            by_dir[cat][1] += 1
            if args.verbose:
                print(f"  FAIL {rel}: {msg}")

    print(f"MicroWren Conformance ({args.mode}): {passed} passed, {failed} failed, {skipped} skipped (total {len(tests)})")
    for cat, (pa, fa, sk) in sorted(by_dir.items()):
        print(f"  {cat:16s}: {pa:4d} pass, {fa:4d} fail, {sk:3d} skip")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
