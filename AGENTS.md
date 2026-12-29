# AGENTS.md — MicroWren Engineering Guide & Architecture Spec (v2)

## 1. Project Identity & Mission

**MicroWren** is a diabolically optimized, portable, pure-C99 port of **Wren 0.4** extended with **gradual optional static types, `#!strict` mode, unboxed value `struct`s, and typed collections**, engineered from the ground up for **32-bit microcontrollers** (ARM Cortex-M0+/M4F/M7/M33, RISC-V RV32IMAC/RV32IMFC, ESP32-C3/C6/S3, RP2040/RP2350, STM32), while building and running natively on 64-bit hosts for development, whole-program optimizing AOT compilation, testing, fuzzing, and benchmarking.

### Non-Negotiable Priorities (in strict order)
1. **Absolute Correctness**: Zero undefined behavior, 100% Wren 0.4 backward compatibility (861/861 upstream tests pass untouched), deterministic OOM behavior (never crash, leak, or corrupt state on OOM), and moving-GC safety verified under `MW_STRESS_GC=1` and ASan/UBSan.
2. **Maximum Speed & Predictability**: 32-bit fixed-width Register VM, unboxed `i32`/`u32`/`f32`/`VFMA.F32`/value-`struct` fast paths, zero-shift `int31` dynamic fast paths, Constructor Fusion, Zero-Closure ROM dispatch, 512 B Global MLC, inline 4-instruction bump allocator, zero-copy Flash XIP execution, and bounded GC pauses via Dense-Prefix Skipping.
3. **Tiny Footprint**: Minimal Flash and SRAM so MicroWren fits alongside real firmware on constrained MCUs.
4. **Portability**: Freestanding-friendly strict ISO C99 with zero assembly required, zero `<stdio.h>`/`<stdlib.h>` in core library, and an amalgamated single-file release (`dist/mwren.h` + `dist/mwren.c`).

### Target Resource Budgets (32-bit MCU ARM Cortex-M4F Thumb-2 `-Os`)
- **VM-only tight (`MW_OPT_COMPILER=0`, minimal)**: `< 24 KB` Flash (`< 32 KB` with gradual types + structs + typed lists + verifier), `< 4 KB` minimum SRAM arena (~1.16 KB boot overhead).
- **VM + on-target single-pass register compiler (`MW_OPT_COMPILER=1`)**: `< 64 KB` Flash (target `~53 KB`), `< 12 KB` minimum SRAM, `< 1 KB` peak C stack.
- **Per-value & per-register size (`MW_VALUE_BITS=32`)**: `4 bytes` (`MwValue` and `MwReg`).
- **Object header overhead**: `4 bytes` (`MwObjHeader`, self-sizing for all 16 types).

---

## 2. Core Architectural Decisions

### 2.1 Value Representation (`include/mwren_config.h`, `src/vm/mw_value.h`)

All VM and runtime code MUST access values exclusively through the inline API in `mw_value.h`.

#### Mode A: 32-bit Tagged Arena-Offset Values (`MW_VALUE_BITS=32`, Default)
`typedef uint32_t MwValue;`

| Low Bits | Test | Meaning / Decoding |
|---|---|---|
| `0x00000000` | `v == 0u` | **`null`** (`memset(0)` initializes ref registers, locals, and fields to `null`). |
| `xxxxxxx1` | `(v & 1u) != 0u` | **Signed `int31`** (`[-1073741824, +1073741823]`). Zero-shift `+`/`-`/`<`/`&`/`\|`/`^`. |
| `xxxxxx00` (`v >= 8`) | `v != 0u && (v & 3u) == 0u` | **RAM Heap Object**: `(MwObj *)(vm->heap_base + v)` (zero shifts; offsets `0..7` reserved, `0` = OOM sentinel). Only tag traced/moved by GC. |
| `xxxxx010` (`v >= 0x0A`) | `(v & 7u) == 2u` | **ROM / Flash XIP Object**: `rom_id = v >> 27` (5 bits, up to 32 mounted images; Seg 0 = core ROM), `byte_off = (v >> 1) & 0x03FFFFFCu` (4B-aligned, up to 64 MiB/image). Never traced or moved by GC. |
| `xxxxx110` | `(v & 7u) == 6u` | **Immediates & Inline 0–3B Strings**: `0x06` = `false`, `0x0E` = `true`, `0x16` = `undefined`, `0x26` = `""`, `0x0000XX2E` = 1B str, `0x00YYXX36` = 2B str, `0xZZYYXX3E` = 3B str (arbitrary raw/UTF-8 bytes, 0 heap allocs!). |

- **1-instruction branchless falsy check**: `mw_is_falsy(v) == ((v & ~6u) == 0u)` (matches only `0` and `6`).
- **ROM Seg 0 Zero-Alloc Singletons**: `MW_ROM_NEG_ZERO` (`-0.0`), `MW_ROM_NAN`, `MW_ROM_POS_INF`, `MW_ROM_NEG_INF`, `MW_ROM_STR_OOM` (`"Out of memory."`).
- **Lossless 32-bit `Int`/`U32` boxing even with `MW_OPT_FLOAT64=0`**: `MwObjNum` (8B = 4B header + 4B payload) uses header `flags` (`00` = `float`/`double`, `01` = exact `uint32_t`, `10` = exact `int32_t`), keeping 32-bit bitwise ops and MCU peripheral registers lossless without `double` (`double` accessed via `memcpy` when `MW_OPT_FLOAT64=1`).
- **Canonicality Invariants** (asserted in debug builds): whole numbers in `int31` (except `-0.0`) are ALWAYS `int31`; strings of length `0..3` are ALWAYS inline immediates; `-0.0`/`NaN`/`±Inf` are ALWAYS ROM Seg 0 singletons; `-0.0` normalizes to `+0.0` in hashing and `mw_values_equal` while preserving `(-0).toString == "-0"` and `3 / -0 == -infinity`.

#### Mode B: 64-bit IEEE-754 NaN-Boxed Double (`MW_VALUE_BITS=64`)
`typedef uint64_t MwValue;`
- Quiet-NaN boxing (`QNAN = 0x7FFC000000000000ULL`, canonical NaN `0x7FF8000000000000ULL`). RAM objects (`0xFFFC... | off`) and ROM objects (`0xFFFE... | seg5 | off`) use arena/ROM offsets, sharing the exact same Compressor GC and `.mwb` XIP engine as 32-bit mode.

---

### 2.2 Unified 4-Byte Object Header & Compressor Sliding Mark-Compact GC (`src/mem/`)

```text
 31                   8  7   6    5      4   3        0
+-----------------------+-----+------+------+----------+
|        aux24          |flags| gray | mark | obj_type |
|       (24 bits)       |(2b) | (1b) | (1b) | (4 bits) |
+-----------------------+-----+------+------+----------+
```

- **16 `MwObjType` values (`0..15`)**: `NUM`, `STRING`, `RANGE`, `CLASS`, `INSTANCE`, `LIST`, `MAP`, `FN`, `CLOSURE`, `UPVALUE`, `FIBER`, `MODULE`, `FOREIGN`, `BYTEBUF`, `ARRAY`, `RAW_BYTES`. All Wave-2 typed/struct objects pack into existing `flags` bits (`INST_NO_REFS`, `LIST_TYPED_PRIM/POD/REF`, `RAW_STRUCT_POD`, `RAW_STRUCT_ARRAY`, `UPVALUE_RAW`) — every object stays strictly self-sizing from its 4B header.
- **Zero-`malloc` Static Arena Layout**:
  `[ MwVM (hot 128B first for Thumb/RVC) | MwHandle Pool | 512B MLC | live_bitmap (3.125%) | block_offset (1.5625% <=256KB) | 8B guard | <--- Movable Bump Heap [8 .. limit) ---> ]`
- **Compressor Sliding Mark-Compact GC (4.69% static metadata)**:
  1. **Mark**: Fixed 256 B gray stack + leaf fast paths + `gray`-bit linear overflow scan (0 `malloc`, handles 100% full heap).
  2. **Finalize & Index + Dense-Prefix Skipping**: Walk live prefix from `heap_start` clearing marks until `first_dead_off` (if `first_dead_off == heap_top`, skip Pass 3 & 4!). Finalize unmarked `FOREIGN` (UAF-free before overwrite!), populate `live_bitmap` + `block_offset[]` only for `[first_dead_off .. heap_top)`.
  3. **Fixup + Pass 3 Epilogue**: Update roots & live pointers via `mw_gc_forward` (`if (off < first_dead_off) return off;`, else O(1) popcount). Fix `klass->ref_bitmap_ext` and `vm->class_table[]` in the Pass 3 Epilogue after the heap scan!
  4. **Slide & Flush**: Start `memmove` at `first_dead_off` (never moves settled prefix!), flush `vm->mlc`.
- **GC Safety Invariants (CRITICAL — NEVER VIOLATE)**:
  1. **No raw `MwObj *` across allocations**: Hold `MwValue` in `MwRootScope` (`vm->temp_roots`) and re-dereference after any allocation.
  2. **Deterministic OOM**: Allocation returns offset `0` on OOM, signals zero-alloc `MW_ROM_STR_OOM`, unwinds cleanly, and returns `MW_RESULT_OUT_OF_MEMORY` — never `abort()`/`exit()`/`NULL` deref.
  3. **`MW_STRESS_GC=1` Forced-Relocation Poisoning**: Disables dense-prefix skip & inline bump alloc, alternates `heap_start` `8 ↔ 16` (with overlap-safe pre-`memmove` and 8 B headroom), and poisons freed tail with `0xDE` so 100% of objects move on every allocation.

---

### 2.3 32-Bit Fixed-Width Register VM, Inverted-Partition Frames & 3-Backend Dispatch (`src/vm/`)

- **Instruction Word (`uint32_t`, 4B-aligned, `OP` in LSB `[7:0]`)**: `ABC`, `AD`/`AsD`, `sE`, rare `AUX`. Dense `0x00..0x6F` (112 opcodes, hot-first for ARM `TBH` 224 B table).
- **Inverted-Partition Register Window (`[ Raw: 0..num_raw-1 | Ref: num_raw..max-1 ]`)**:
  - Single `MwReg *base` stack (`4 B/reg` in 32b, `8 B/reg` in 64b), **4 pinned registers** (`pc`, `base`, `vm`, `heap_base` — zero spills on Cortex-M0+!), **0 GC bitmaps per function** (GC scans disjoint `[reg_base + fn->num_raw_regs .. next_reg_base)` intervals).
  - **12-byte relocation-safe `MwCallFrame`** (`callee`, `pc_off`, `reg_base`, `owner_class_id`, `ret_reg`, `field_base` — zero raw pointers).
- **Fast Paths**: Zero-Closure ROM method dispatch, Constructor Fusion (`CALL_CTOR`/`CALL_CTOR_TYPED`), Inline 4-instruction bump allocator, 512 B Global MLC + sorted ROM own-method tables, Luau-style `FASTCALL`, `TAIL_CALL`, SWAR 4B Murmur3-32 + `MW_STR_ASCII_BIT`, zero-tombstone `Map` Probe #0, `FMA_F32` (`VFMA.F32`), instruction budget checked only on backward jumps & calls.
- **3 Dispatch Backends** sharing ONE `src/vm/mw_vm_ops.inc`: `MW_DISPATCH_TAILCALL` (Clang `preserve_none`+`musttail`), `MW_DISPATCH_GOTO` (`.rodata` computed-goto), `MW_DISPATCH_SWITCH` (ARM `TBH`/`TBB` & strict C99 fallback).

---

### 2.4 Gradual Static Types, Unboxed Value Structs & Dual-Layer Compilers (`src/compiler/`, `tools/mwren-cc/`)

- **Gradual Types (`MW_OPT_GRADUAL_TYPES=1`)**: 100% Wren 0.4 compatible (`1` new lexer token `->`, `0` new reserved keywords; contextual `struct`, reuses `as`, module-prolog `#!strict`). Supports `Int` (raw `i32`), `U32`, `U8`, `Float`, `Bool`, `Num`, `String`, `ByteBuffer`, `ClassName`, `T?`, `List<T>`, `Map<K,V>`, `(P...) -> R`, and unboxed value `struct`s with 2-phase GC-safe dual-entry (`entry_checked` / `entry_unchecked`) boundaries.
- **Layer 1 (`src/compiler/`, `MW_OPT_COMPILER=1`)**: Lua-5 `expdesc`/`discharge2reg` single-pass register compiler (**80 B `MwCompiler` on C stack → `< 1 KB` peak C stack**, zero AST, ~19–21 KB Flash).
- **Layer 2 (`tools/mwren-cc/`, `-O0`..`-O3`)**: Host whole-program SSA/CFG optimizer (type+interval inference on untyped Wren 0.4, CHA/RTA devirtualization, inlining, escape analysis + SRA, LICM/GVN, 2-class register coalescing) + `.mwb` XIP emission + **2-stage Berry-style ROM Solidification (`--solidify --eval-const`)**.
- **Hybrid ROM Core (`src/core/mw_core_rom.inc`)**: Pre-compiled core `.mwb` + ROM class descriptors + O(N) C primitives (`snprintf`-free float formatter, `strtod`-free parser, Two-Way O(1)-stack substring search) — ~0 B boot heap, works identically with `MW_OPT_COMPILER=0`.

---

## 3. Repository Layout

```text
MicroWren/
├── AGENTS.md                  # Architecture spec, invariants & build matrix
├── README.md                  # User overview & quickstart
├── CMakeLists.txt             # Strict C99 build, feature flags, tests, benchmarks
├── .clang-format / .editorconfig
├── include/
│   ├── mwren.h                # Public C99 embedding API + zero-copy C-struct/DMA views
│   └── mwren_config.h         # Compile-time configuration & feature flags
├── src/
│   ├── mem/                   # Static arena, Compressor mark-compact GC, root/handle pools
│   ├── vm/                    # MwValue, MwObj, opcodes, 3-backend Register VM, .mwb XIP verifier, C API
│   ├── core/                  # Core ROM Seg 0, C primitives, freestanding math/fmt, ByteBuffer, Fibers
│   └── compiler/              # Optional Layer-1 single-pass register compiler + .mwb emitter
├── tools/
│   ├── mwren-cli/             # Host runner / REPL CLI
│   ├── mwren-cc/              # Host AOT optimizing compiler (-O0..-O3, .mwb, --solidify, --emit-c-structs)
│   └── amalgamate.py          # Single-file release generator (dist/mwren.h + dist/mwren.c)
├── tests/
│   ├── unit/                  # Pure C99 unit tests (value, GC, OOM 1..N, VM, core, API, .mwb verifier)
│   ├── wren/                  # Upstream Wren 0.4 conformance runner (interp & PROT_READ XIP modes)
│   ├── typed/                 # Gradual types, #!strict, value structs, TypedList & boundary guard tests
│   └── fuzz/                  # libFuzzer harnesses (compiler, VM w/ budget, .mwb loader)
└── benchmarks/                # Head-to-head vs upstream Wren 0.4 + MCU workloads & size tracker
```

---

## 4. C99 Coding Standards & Portability Rules

1. **Strict ISO C99**: All library code MUST compile cleanly with:
   `-std=c99 -Wall -Wextra -Werror -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wundef` (plus `-Wdouble-promotion` when `MW_OPT_FLOAT64=0`).
2. **Freestanding-Friendly Libc Surface**:
   - Allowed in core library: `<stdint.h>`, `<stddef.h>`, `<stdbool.h>`, `<limits.h>`, `<string.h>`, and guarded `<math.h>` (`*f` only when `MW_OPT_FLOAT64=0`).
   - **Forbidden in core library**: `<stdio.h>`, `<stdlib.h>`, `<time.h>`, POSIX headers, or mutable globals. All I/O, clock, and RNG seeding go through `MwConfig` callbacks.
3. **Zero Undefined Behavior**: `memcpy` for unaligned/packed/float-bit access; unsigned arithmetic for wrapping/shifts/tags; explicit `uint8_t`/`int8_t` for byte/UTF-8 data; zero `sizeof(void*) == 4` assumptions.
4. **Naming**: `mw_<module>.{h,c}`, `MwPascalCase` types, `mw_snake_case` functions, `MW_UPPER_SNAKE_CASE` macros/enums.

---

## 5. Verification Build Matrix

```bash
# Default 32-bit / float32 + sanitizers
cmake -B build -DMW_ENABLE_TESTS=ON -DMW_ENABLE_SANITIZERS=ON && cmake --build build && ctest --test-dir build --output-on-failure

# 32-bit / float64 + sanitizers
cmake -B build-f64 -DMW_OPT_FLOAT64=ON -DMW_ENABLE_TESTS=ON -DMW_ENABLE_SANITIZERS=ON && cmake --build build-f64 && ctest --test-dir build-f64 --output-on-failure

# 64-bit NaN-boxed + sanitizers
cmake -B build-64 -DMW_VALUE_BITS=64 -DMW_ENABLE_TESTS=ON -DMW_ENABLE_SANITIZERS=ON && cmake --build build-64 && ctest --test-dir build-64 --output-on-failure

# GC Stress (forced relocation on every alloc) + OOM injector + sanitizers
cmake -B build-gc -DMW_STRESS_GC=ON -DMW_OPT_OOM_INJECT=ON -DMW_ENABLE_TESTS=ON -DMW_ENABLE_SANITIZERS=ON && cmake --build build-gc && ctest --test-dir build-gc --output-on-failure

# Minimal MCU VM-only profile (no compiler, no fibers, float32, switch dispatch)
cmake -B build-min -DMW_OPT_COMPILER=OFF -DMW_OPT_FIBERS=OFF -DMW_OPT_FLOAT64=OFF -DMW_DISPATCH_MODE=0 -DMW_ENABLE_TESTS=ON && cmake --build build-min && ctest --test-dir build-min --output-on-failure
```
