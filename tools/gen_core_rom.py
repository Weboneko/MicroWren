#!/usr/bin/env python3
"""Generate pre-compiled Hybrid ROM Core bytecode (src/core/mw_core_rom.inc).

Compiles the pure-Wren core library (Sequence HOFs, helper classes, List.sort,
Map.keys/values, String.bytes/codePoints, System.print*/write*, and optional
Random.sample/shuffle) into verified zero-copy Flash XIP .mwb word arrays for
all 3 ABI profiles:
  - MW_VALUE_BITS == 32, MW_OPT_FLOAT64 == 0
  - MW_VALUE_BITS == 32, MW_OPT_FLOAT64 == 1
  - MW_VALUE_BITS == 64 (MW_OPT_FLOAT64 == 1)

This enables full Wren 0.4 core stdlib with MW_OPT_COMPILER=0 and minimal SRAM.
"""

import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT_INC = ROOT / "src/core/mw_core_rom.inc"

CORE_WREN_SOURCE = r'''class Sequence {
all(f) {
var r = true
for (e in this) {
r = f.call(e)
if (!r) return r
}
return r
}
any(f) {
var r = false
for (e in this) {
r = f.call(e)
if (r) return r
}
return r
}
contains(x) {
for (e in this) {
if (x == e) return true
}
return false
}
count {
var r = 0
for (e in this) r = r + 1
return r
}
count(f) {
var r = 0
for (e in this) {
if (f.call(e)) r = r + 1
}
return r
}
each(f) {
for (e in this) f.call(e)
}
isEmpty { iterate(null) ? false : true }
map(fn) { MapSequence.new(this, fn) }
skip(n) {
if (!(n is Num) || !n.isInteger || n < 0) Fiber.abort("Count must be a non-negative integer.")
return SkipSequence.new(this, n)
}
take(n) {
if (!(n is Num) || !n.isInteger || n < 0) Fiber.abort("Count must be a non-negative integer.")
return TakeSequence.new(this, n)
}
where(p) { WhereSequence.new(this, p) }
reduce(acc, f) {
for (e in this) acc = f.call(acc, e)
return acc
}
reduce(f) {
var i = iterate(null)
if (!i) Fiber.abort("Can't reduce an empty sequence.")
var r = iteratorValue(i)
i = iterate(i)
while (i) {
r = f.call(r, iteratorValue(i))
i = iterate(i)
}
return r
}
join() { join("") }
join(sep) {
var first = true
var r = ""
for (e in this) {
if (!first) r = r + sep
first = false
r = r + e.toString
}
return r
}
toList {
var r = List.new()
for (e in this) r.add(e)
return r
}
}
class MapSequence is Sequence {
construct new(s, f) {
_s = s
_f = f
}
iterate(i) { _s.iterate(i) }
iteratorValue(i) { _f.call(_s.iteratorValue(i)) }
}
class SkipSequence is Sequence {
construct new(s, c) {
_s = s
_c = c
}
iterate(i) {
if (i) return _s.iterate(i)
i = _s.iterate(i)
var c = _c
while (c > 0 && i) {
i = _s.iterate(i)
c = c - 1
}
return i
}
iteratorValue(i) { _s.iteratorValue(i) }
}
class TakeSequence is Sequence {
construct new(s, c) {
_s = s
_c = c
}
iterate(i) {
if (!i) _t = 1 else _t = _t + 1
return _t > _c ? null : _s.iterate(i)
}
iteratorValue(i) { _s.iteratorValue(i) }
}
class WhereSequence is Sequence {
construct new(s, f) {
_s = s
_f = f
}
iterate(i) {
i = _s.iterate(i)
while (i) {
if (_f.call(_s.iteratorValue(i))) break
i = _s.iterate(i)
}
return i
}
iteratorValue(i) { _s.iteratorValue(i) }
}
class StringByteSequence is Sequence {
construct new(s) { _s = s }
[i] { _s.byteAt_(i) }
iterate(i) { _s.iterateByte_(i) }
iteratorValue(i) { _s.byteAt_(i) }
count { _s.byteCount_ }
}
class StringCodePointSequence is Sequence {
construct new(s) { _s = s }
[i] { _s.codePointAt_(i) }
iterate(i) { _s.iterate(i) }
iteratorValue(i) { _s.codePointAt_(i) }
count { _s.count }
}
class MapEntry {
construct new(k, v) {
_k = k
_v = v
}
key { _k }
value { _v }
toString { "%(key):%(value)" }
}
class MapKeySequence is Sequence {
construct new(m) { _m = m }
iterate(i) { _m.iterate(i) }
iteratorValue(i) { _m.keyIteratorValue_(i) }
}
class MapValueSequence is Sequence {
construct new(m) { _m = m }
iterate(i) { _m.iterate(i) }
iteratorValue(i) { _m.valueIteratorValue_(i) }
}
class String is Sequence {
  bytes { StringByteSequence.new(this) }
  codePoints { StringCodePointSequence.new(this) }
}
class List is Sequence {
  toString { "[" + join(", ") + "]" }
  addAll(other) {
    for (element in other) add(element)
    return other
  }
  sort() { sort {|low, high| low < high } }
  sort(cmp) {
    if (!(cmp is Fn)) Fiber.abort("Comparer must be a function.")
    quicksort_(0, count - 1, cmp)
    return this
  }
  quicksort_(lo, hi, cmp) {
    if (lo < hi) {
      var p = partition_(lo, hi, cmp)
      quicksort_(lo, p - 1, cmp)
      quicksort_(p + 1, hi, cmp)
    }
  }
  partition_(lo, hi, cmp) {
    var p = this[hi]
    var i = lo - 1
    for (j in lo..(hi - 1)) {
      if (cmp.call(this[j], p)) {
        i = i + 1
        var t = this[i]
        this[i] = this[j]
        this[j] = t
      }
    }
    var t = this[i + 1]
    this[i + 1] = this[hi]
    this[hi] = t
    return i + 1
  }
}
class Map is Sequence {
  keys { MapKeySequence.new(this) }
  values { MapValueSequence.new(this) }
  toString {
    var first = true
    var result = "{"
    for (key in keys) {
      if (!first) result = result + ", "
      first = false
      result = result + "%(key): %(this[key])"
    }
    return result + "}"
  }
  iteratorValue(iter) {
    return MapEntry.new(keyIteratorValue_(iter), valueIteratorValue_(iter))
  }
}
class System {
  static print() { writeString_("\n") }
  static print(object) {
    writeObject_(object)
    writeString_("\n")
    return object
  }
  static printAll(sequence) {
    for (object in sequence) writeObject_(object)
    writeString_("\n")
  }
  static write(object) {
    writeObject_(object)
    return object
  }
  static writeAll(sequence) {
    for (object in sequence) writeObject_(object)
  }
  static writeObject_(obj) {
    var string = obj.toString
    if (string is String) {
      writeString_(string)
    } else {
      writeString_("[invalid toString]")
    }
  }
}
'''

RANDOM_WREN_SOURCE = r'''class Random {
  sample(list) {
    if (list.count == 0) Fiber.abort("Not enough elements to sample.")
    return list[int(list.count)]
  }
  sample(list, count) {
    if (count > list.count) Fiber.abort("Not enough elements to sample.")
    var result = []
    if (count * 5 < list.count) {
      var picked = {}
      for (i in (list.count - count)...list.count) {
        var index = int(i + 1)
        if (picked.containsKey(index)) index = i
        picked[index] = true
        result.add(list[index])
      }
    } else {
      for (i in 0...list.count) {
        if (int(list.count - i) < count - result.count) {
          result.add(list[i])
        }
      }
    }
    return result
  }
  shuffle(list) {
    if (list.isEmpty) return
    for (i in 0...(list.count - 1)) {
      var from = int(i, list.count)
      var temp = list[from]
      list[from] = list[i]
      list[i] = temp
    }
  }
}
'''

GEN_DRIVER_C = r'''
#include "compiler/mw_compiler.h"
#include "vm/mw_mwb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void err_cb(MwVM *vm, MwErrorType t, const char *m, int ln, const char *msg) {
  (void)vm; (void)t;
  fprintf(stderr, "[gen_core_rom] %s:%d: %s\n", m ? m : "<core>", ln, msg ? msg : "");
}

int main(int argc, char **argv) {
  if (argc != 3) return 2;
  FILE *f = fopen(argv[1], "rb");
  if (!f) return 3;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  char *src = (char *)malloc((size_t)sz + 1u);
  size_t nr = fread(src, 1u, (size_t)sz, f);
  src[nr] = '\0';
  fclose(f);

  static uint8_t arena[512u * 1024u];
  MwConfig cfg;
  mw_config_init(&cfg);
  cfg.error_fn = err_cb;
  /* Use 64KB arena? No, 512KB so compiler fits, with core_bootstrap=true skipped during init */
  MwVM *vm = mw_vm_init_static(arena, sizeof(arena), &cfg);
  if (!vm) { free(src); return 4; }

  MwValue root_fn = MW_VAL_NULL;
  MwResult cr = mw_compile_source(vm, "<core>", src, nr, &root_fn);
  free(src);
  if (cr != MW_RESULT_OK) { mw_vm_free(vm); return 5; }

  static uint8_t mwb[256u * 1024u];
  size_t mwb_len = 0u;
  MwResult er = mw_mwb_emit(vm, root_fn, mwb, sizeof(mwb), &mwb_len);
  if (er != MW_RESULT_OK) { mw_vm_free(vm); return 6; }
  if (mw_mwb_verify(mwb, mwb_len) != MW_RESULT_OK) { mw_vm_free(vm); return 7; }

  FILE *of = fopen(argv[2], "wb");
  if (!of || fwrite(mwb, 1u, mwb_len, of) != mwb_len) { mw_vm_free(vm); return 8; }
  fclose(of);
  mw_vm_free(vm);
  return 0;
}
'''


def fmt_c_array(name: str, data: bytes, word_bytes: int = 4) -> str:
    assert len(data) % word_bytes == 0
    if word_bytes == 8:
        words = struct.unpack(f"<{len(data)//8}Q", data)
        lines = [f"static const uint64_t {name}[{len(words)}] MW_ROM_SECTION = {{"]
        for i in range(0, len(words), 4):
            chunk = ", ".join(f"0x{w:016X}ULL" for w in words[i:i+4])
            comma = "," if i + 4 < len(words) else ""
            lines.append(f"  {chunk}{comma}")
        lines.append("};")
        return "\n".join(lines)
    words = struct.unpack(f"<{len(data)//4}I", data)
    lines = [f"static const uint32_t {name}[{len(words)}] MW_ROM_SECTION = {{"]
    for i in range(0, len(words), 8):
        chunk = ", ".join(f"0x{w:08X}u" for w in words[i:i+8])
        comma = "," if i + 8 < len(words) else ""
        lines.append(f"  {chunk}{comma}")
    lines.append("};")
    return "\n".join(lines)


def build_profile(tmp: Path, tag: str, cmake_args: list[str], core_src: Path, rand_src: Path):
    bdir = tmp / f"build_{tag}"
    subprocess.run(
        ["cmake", "-S", str(ROOT), "-B", str(bdir),
         "-DMW_ENABLE_TESTS=OFF", "-DMW_OPT_DEBUG_NAMES=OFF",
         "-DCMAKE_C_FLAGS=-DMW_SKIP_CORE_ROM_BOOT=1", *cmake_args],
        check=True, capture_output=True, text=True
    )
    subprocess.run(["cmake", "--build", str(bdir), "--target", "mwren", "-j"],
                   check=True, capture_output=True, text=True)
    drv = tmp / "gen_driver.c"
    drv.write_text(GEN_DRIVER_C, encoding="utf-8")
    exe = tmp / f"gen_{tag}"
    defs = []
    for a in cmake_args:
        if a.startswith("-D"):
            k, v = a[2:].split("=", 1)
            v = "1" if v == "ON" else ("0" if v == "OFF" else v)
            defs.append(f"-D{k}={v}")
    defs.append("-DMW_OPT_DEBUG_NAMES=0")
    subprocess.run(
        ["cc", "-std=c99", "-O2", *defs,
         f"-I{ROOT}/include", f"-I{ROOT}/src",
         str(drv), str(bdir / "libmwren.a"), "-lm", "-o", str(exe)],
        check=True, capture_output=True, text=True
    )
    core_mwb = tmp / f"core_{tag}.mwb"
    rand_mwb = tmp / f"rand_{tag}.mwb"
    subprocess.run([str(exe), str(core_src), str(core_mwb)], check=True)
    subprocess.run([str(exe), str(rand_src), str(rand_mwb)], check=True)
    return core_mwb.read_bytes(), rand_mwb.read_bytes()


def main():
    tmp = Path(tempfile.mkdtemp(prefix="mw_core_rom_"))
    try:
        core_src = tmp / "core.wren"
        rand_src = tmp / "rand.wren"
        core_src.write_text(CORE_WREN_SOURCE, encoding="utf-8")
        rand_src.write_text(RANDOM_WREN_SOURCE, encoding="utf-8")

        c32f32, r32f32 = build_profile(tmp, "32f32", ["-DMW_VALUE_BITS=32", "-DMW_OPT_FLOAT64=OFF"], core_src, rand_src)
        c32f64, r32f64 = build_profile(tmp, "32f64", ["-DMW_VALUE_BITS=32", "-DMW_OPT_FLOAT64=ON"],  core_src, rand_src)
        c64,    r64    = build_profile(tmp, "64",    ["-DMW_VALUE_BITS=64"],                         core_src, rand_src)

        out = [
            "/* ===========================================================================",
            " * MicroWren Hybrid ROM Core (src/core/mw_core_rom.inc)",
            " * Auto-generated by tools/gen_core_rom.py — DO NOT EDIT DIRECTLY.",
            " * Pre-compiled zero-copy Flash XIP .mwb images for Sequence/List/Map/String/",
            " * System/Random HOFs. Works identically with MW_OPT_COMPILER=0 and 1!",
            " * =========================================================================== */",
            "",
            "#if MW_VALUE_BITS == 64",
            fmt_c_array("k_mw_core_rom_mwb", c64, word_bytes=8),
            "#if MW_OPT_RANDOM",
            fmt_c_array("k_mw_random_rom_mwb", r64, word_bytes=8),
            "#endif",
            "#elif MW_OPT_FLOAT64",
            fmt_c_array("k_mw_core_rom_mwb", c32f64),
            "#if MW_OPT_RANDOM",
            fmt_c_array("k_mw_random_rom_mwb", r32f64),
            "#endif",
            "#else",
            fmt_c_array("k_mw_core_rom_mwb", c32f32),
            "#if MW_OPT_RANDOM",
            fmt_c_array("k_mw_random_rom_mwb", r32f32),
            "#endif",
            "#endif",
            "",
        ]
        OUT_INC.write_text("\n".join(out), encoding="utf-8")
        print(f"Generated {OUT_INC}: 32/f32=({len(c32f32)}B+{len(r32f32)}B), "
              f"32/f64=({len(c32f64)}B+{len(r32f64)}B), 64=({len(c64)}B+{len(r64)}B)")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
