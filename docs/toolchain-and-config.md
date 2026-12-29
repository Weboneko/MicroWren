# Toolchain, AOT Compiler & Build Configuration

This page documents MicroWren's command-line tools (`mwren-cli`, `mwren-cc`), single-file amalgamation (`tools/amalgamate.py`), Flash XIP deployment workflow, and every compile-time option in [include/mwren_config.h](../include/mwren_config.h).

---

## 1. `mwren-cli` — Script & Bytecode Runner

```text
Usage: mwren-cli [-e "code" | --mwb file.mwb | file.wren] [--stats] [--version]
```

| Flag | Description |
|---|---|
| `file.wren` | Compile and run a Wren / MicroWren source file (requires `MW_OPT_COMPILER=1`). |
| `-e "code"` | Compile and run an inline source snippet. |
| `--mwb file.mwb` | Verify, mount, and execute a pre-compiled `.mwb` bytecode image (works with `MW_OPT_COMPILER=0`). |
| `--stats` | Print arena size, heap capacity, used/peak bytes, GC count, and bytes reclaimed to `stderr`. |
| `--version` | Print version and build profile (`bits`, `float64`, `dispatch`, `compiler`). |

### Module Resolution & Exit Codes

- `import "foo"` resolves relative to the importing file's directory and appends `.wren` automatically if omitted.
- Exit codes:
  - `0` — Success (`MW_RESULT_OK`)
  - `2` — Invalid CLI usage
  - `65` — Compile error (`MW_RESULT_COMPILE_ERROR`)
  - `70` — Runtime error, OOM, invalid bytecode, or instruction limit

---

## 2. `mwren-cc` — Host Optimizing AOT Compiler

`mwren-cc` compiles `.wren` scripts on a host machine using Layer-2 whole-program optimization passes, verifies the resulting `.mwb` image with the linear bytecode verifier, and emits binary `.mwb` images, solidified Flash XIP C headers, and/or C99 struct ABI headers.

```text
Usage: mwren-cc [-O0|-O1|-O2|-O3] [--target=generic|arm|xtensa|riscv]
                [--arena-kb <KB>] [-o out.mwb] [--solidify out.h] [--eval-const]
                [--symbol name] [--emit-c-structs out.h] [--dump] [--stats] <input.wren>
```

### Flags

| Flag | Default | Description |
|---|---|---|
| `-O0`, `-O1`, `-O2`, `-O3` | `-O2` | Optimization level (see passes below). |
| `--target=<arch>` | `generic` | Target MCU tuning profile: `generic`, `arm`, `xtensa`, or `riscv`. |
| `--arena-kb <KB>` | `2048` | Compiler host VM arena size in KiB (minimum `64`). |
| `-o <out.mwb>` | *(none)* | Write verified, 4-byte-aligned `.mwb` Flash XIP binary. |
| `--solidify <out.h>` | *(none)* | Emit a C99 header containing the `.mwb` image as a `static const` `.rodata` word array (`0` bytes SRAM). |
| `--eval-const` | off | Combined with `--solidify`, stamps `MW_MWB_FLAG_SOLIDIFIED` and refreshes the image CRC32. |
| `--symbol <name>` | `app` | Symbol prefix for `--solidify` macros (`<name>_mwb_bytes`, `<name>_mwb_size`, `<name>_mwb_words`). |
| `--emit-c-structs <out.h>` | *(none)* | Scan value `struct` definitions and emit matching C99 `typedef struct`, `MW_CHECK_STRUCT_LAYOUT`, and `MwCStructDesc` definitions. |
| `--dump` | off | Print human-readable 112-opcode disassembly of the emitted `.mwb` to `stdout`. |
| `--stats` | off | Print image size, function count, instruction counts before/after, and per-pass optimization counters to `stderr`. |

### Optimization Passes

`mwren-cc` tracks and applies the following passes (visible with `--stats`):
- Constant folding (`const`)
- Algebraic simplification (`alg`)
- Floating-point Fused Multiply-Add fusion `a + b * c` → `FMA_F32` (`fma`)
- Compare-and-jump fusion (`cmpjmp`)
- Immediate operand fusion (`imm`)
- Redundant move elision (`mov`)
- Copy propagation (`copy`)
- Global Value Numbering (`gvn`)
- Dead Code Elimination (`dce`)
- Tail-call promotion (`tail`)

Every emitted `.mwb` is automatically verified with `mw_mwb_verify()` before writing to disk.

---

## 3. Flash XIP Solidification Workflow

Deploy scripts into MCU Flash with **0 bytes of SRAM used for bytecode or constants** and **no on-target compiler**:

### Step 1: Compile & Solidify on Host

```bash
./build/mwren-cc -O3 --target=arm \
  --solidify firmware/control_mwb.h --eval-const --symbol control \
  --stats scripts/control.wren
```

This generates `firmware/control_mwb.h` containing:
- `control_mwb_words[]` (4-byte-aligned `uint32_t` array in 32-bit mode, or `uint64_t` in 64-bit mode)
- `control_mwb_bytes` (`const void *`)
- `control_mwb_size` (`size_t`)
- `control_mwb_word_count` (`size_t`)

### Step 2: Mount Directly from Flash in Firmware (`MW_OPT_COMPILER=0`)

```c
#include "mwren.h"
#include "control_mwb.h"

static uint8_t s_arena[8 * 1024];

void app_start(void) {
  MwConfig cfg;
  mw_config_init(&cfg);
  MwVM *vm = mw_vm_init_static(s_arena, sizeof(s_arena), &cfg);
  if (vm != NULL) {
    mw_load_bytecode(vm, control_mwb_bytes, control_mwb_size, MW_LOAD_DEFAULT);
    /* ... call Wren entry points via mw_call() ... */
    mw_vm_free(vm);
  }
}
```

> [!IMPORTANT]
> The `.mwb` image ABI (`MW_VALUE_BITS` and `MW_OPT_FLOAT64`) must match between `mwren-cc` and the target VM firmware. The verifier checks `value_bits` and `MW_MWB_FLAG_FLOAT64` automatically and returns `MW_RESULT_INVALID_BYTECODE` on mismatch.

---

## 4. C-Struct ABI Header Generation

To guarantee zero-copy layout agreement between MicroWren value `struct`s and C firmware structs:

```bash
./build/mwren-cc --emit-c-structs firmware/vec3_abi.h benchmarks/vec3_fma_typed.wren
```

For each `struct` in the source file, `mwren-cc` generates:
1. A C99 `typedef struct { ... } Vec3;`
2. Compile-time `MW_CHECK_STRUCT_LAYOUT(sizeof(Vec3) == ..., ...)` and per-field `offsetof(...)` assertions
3. A `static const MwCStructDesc mw_cstruct_desc_Vec3` descriptor ready to pass to `mw_set_slot_c_struct_view()`

---

## 5. Single-File Amalgamation

Regenerate the standalone C99 amalgamation whenever source files change:

```bash
python3 tools/amalgamate.py
```

Outputs:
- `dist/mwren.h` — combines `include/mwren_config.h` + `include/mwren.h`
- `dist/mwren.c` — combines all internal headers, VM, GC, core library, pre-compiled Hybrid ROM Core, and optional compiler into one freestanding translation unit.

---

## 6. Compile-Time Configuration Matrix (`include/mwren_config.h`)

Override any option via compiler `-D` flags, CMake `-DMW_*` options, or a custom header via `-DMW_USER_CONFIG_HEADER="my_config.h"`.

### Value Representation & Precision

| Option | Default | Values / Notes |
|---|---|---|
| `MW_VALUE_BITS` | `32` | `32` (4-byte LSB-tagged arena-offset values) or `64` (8-byte IEEE-754 NaN-boxed `double`). |
| `MW_OPT_FLOAT64` | `0` (32b) / `1` (64b) | `0` = `float32` + lossless boxed `int32`/`uint32`; `1` = `double`. Forced `1` when `MW_VALUE_BITS=64`. |
| `MW_OPT_INLINE_STR` | `1` (32b) / `0` (64b) | Pack 0–3 byte strings directly into 32-bit values with 0 heap allocations. |

### Language & Runtime Features

| Option | Default | Notes |
|---|---|---|
| `MW_OPT_GRADUAL_TYPES` | `1` | Gradual static types, `#!strict`, `as` casts, runtime guards. |
| `MW_OPT_STRUCTS` | `1` | Unboxed value `struct`s (requires `MW_OPT_GRADUAL_TYPES=1`). |
| `MW_OPT_TYPED_LISTS` | `1` | Unboxed `List<Int/U32/U8/Float>` (requires `MW_OPT_GRADUAL_TYPES=1`). |
| `MW_OPT_COMPILER` | `1` | On-target single-pass register compiler. Set `0` for Flash-XIP VM-only firmware. |
| `MW_OPT_COMPILER_PEEP` | `1` | On-target compiler peephole optimizations. |
| `MW_OPT_MWB_VERIFY` | `1` | Linear O(N) `.mwb` verifier (only disable for cryptographically signed Flash). |
| `MW_OPT_FIBERS` | `1` | Cooperative `Fiber` coroutines. |
| `MW_OPT_BYTEBUFFER` | `1` | MCU `ByteBuffer` class and zero-copy C/DMA views. |
| `MW_OPT_META` | `1` | Optional `import "meta" for Meta` module (requires `MW_OPT_COMPILER=1`). |
| `MW_OPT_RANDOM` | `1` | Optional `import "random" for Random` module. |
| `MW_OPT_NUM_MATH` | `1` | `libm` transcendental math (`sin`, `cos`, `tan`, `log`, `exp`, `pow`, `atan`, `cbrt`). |
| `MW_OPT_DEBUG_NAMES` | `1` | Preserve debug line tables and stack trace method names. |

### VM Dispatch, Caches & Memory Tuning

| Option | Default | Notes |
|---|---|---|
| `MW_DISPATCH_MODE` | Auto | `0` = `MW_DISPATCH_SWITCH` (C99 switch / ARM `TBH`), `1` = `MW_DISPATCH_GOTO` (computed-goto `.rodata`), `2` = `MW_DISPATCH_TAILCALL` (Clang `preserve_none` + `musttail`). |
| `MW_MLC_BITS` | `6` | Global Method Lookup Cache size = `(1 << MW_MLC_BITS) * 8` bytes. `6` = 512 B; set `5` (256 B) for tiny 4 KB SRAM MCUs. |
| `MW_MAX_ROM_IMAGES` | `32` | Max simultaneously mounted ROM/`.mwb` segments (`2..32`; Seg 0 is core ROM). |
| `MW_GC_GRAY_STACK_SIZE` | `64` | Fixed GC gray stack entries (4 B each; overflows safely to linear scan). |
| `MW_MAX_TEMP_ROOTS` | `32` | Fixed internal temporary root stack capacity (`MwValue` slots). |

### Linker Section Placement Hooks

| Macro | Default | Typical MCU Usage |
|---|---|---|
| `MW_HOT_FUNC` | `IRAM_ATTR` on Xtensa, else empty | Place hot VM loop in ITCM / IRAM. |
| `MW_DISPATCH_TABLE_ATTR` | `DRAM_ATTR` on Xtensa, else empty | Keep dispatch jump table in fast DRAM on SPI-Flash XIP chips. |
| `MW_ROM_SECTION` | empty | Custom linker section for Flash `.rodata` ROM tables. |

### Debug, Testing & Stress Flags

| Option | Default | Purpose |
|---|---|---|
| `MW_OPT_ASSERT` | `1` (debug) / `0` (`NDEBUG`) | Internal invariant assertions. |
| `MW_STRESS_GC` | `0` | Triggers full compacting GC with forced relocation on every allocation. |
| `MW_OPT_OOM_INJECT` | `0` | Enables deterministic allocation-countdown OOM fault injection for testing. |

---

## 7. Recommended MCU & Host Build Presets

### Ultra-Tiny Cortex-M0+ / 4 KB SRAM (VM-Only Flash XIP)

```bash
cmake -B build-m0 \
  -DMW_VALUE_BITS=32 -DMW_OPT_FLOAT64=OFF \
  -DMW_OPT_COMPILER=OFF -DMW_OPT_FIBERS=OFF \
  -DMW_OPT_RANDOM=OFF -DMW_OPT_NUM_MATH=OFF \
  -DMW_OPT_DEBUG_NAMES=OFF -DMW_DISPATCH_MODE=0 \
  -DCMAKE_C_FLAGS="-Os -DMW_MLC_BITS=5"
```

### Cortex-M4F / M33 / RP2350 DSP & Control Loops (Flash XIP + Gradual Types)

```bash
cmake -B build-m4f \
  -DMW_VALUE_BITS=32 -DMW_OPT_FLOAT64=OFF \
  -DMW_OPT_COMPILER=OFF -DMW_OPT_GRADUAL_TYPES=ON \
  -DMW_OPT_STRUCTS=ON -DMW_OPT_TYPED_LISTS=ON \
  -DMW_OPT_BYTEBUFFER=ON -DMW_DISPATCH_MODE=0 \
  -DCMAKE_C_FLAGS="-Os"
```

### ESP32-S3 / RP2040 Interactive On-Device Scripting

```bash
cmake -B build-mcu-script \
  -DMW_VALUE_BITS=32 -DMW_OPT_FLOAT64=OFF \
  -DMW_OPT_COMPILER=ON -DMW_OPT_GRADUAL_TYPES=ON \
  -DMW_OPT_BYTEBUFFER=ON -DMW_OPT_FIBERS=ON
```

### 64-Bit Host / Upstream Wren 0.4 Exact Numeric Mode

```bash
cmake -B build-64 \
  -DMW_VALUE_BITS=64 -DCMAKE_BUILD_TYPE=Release
```
