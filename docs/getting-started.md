# Getting Started with MicroWren

MicroWren is a portable, pure-C99 port of [Wren 0.4](https://wren.io/) engineered for 32-bit microcontrollers, extended with **gradual optional static types**, **`#!strict` mode**, **unboxed value `struct`s**, **typed homogeneous lists (`List<T>`)**, **`ByteBuffer`**, and **zero-copy `.mwb` Flash XIP execution**.

Every valid Wren 0.4 program runs unchanged in MicroWren, and you can opt into static types and unboxed value types incrementally wherever you need deterministic memory usage or maximum speed.

---

## Prerequisites

- A C99 compiler (`clang`, `gcc`, or `msvc`; cross-compilers like `arm-none-eabi-gcc` and `riscv32-unknown-elf-gcc` work out of the box)
- CMake ≥ 3.16
- Python 3 (optional, for running the typed/conformance test suites and regenerating the single-file amalgamation)

---

## 1. Build MicroWren

### Default Host Build (32-bit tagged values, `float32`, sanitizers)

```bash
cmake -B build -DMW_ENABLE_TESTS=ON -DMW_ENABLE_SANITIZERS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

This produces:
- `build/libmwren.a` — the embeddable C99 library
- `build/mwren-cli` — command-line script & `.mwb` runner
- `build/mwren-cc` — host ahead-of-time optimizing compiler (`-O0`..`-O3`, `.mwb`, `--solidify`, `--emit-c-structs`)

### Other Useful Build Profiles

```bash
# Release host build (fastest execution)
cmake -B build-rel -DCMAKE_BUILD_TYPE=Release -DMW_ENABLE_TESTS=ON
cmake --build build-rel -j

# 64-bit IEEE-754 NaN-boxed double mode (exact upstream Wren 0.4 Num precision)
cmake -B build-64 -DMW_VALUE_BITS=64 -DMW_ENABLE_TESTS=ON
cmake --build build-64 -j

# Minimal MCU VM-only profile (no on-target compiler, no fibers, float32, switch dispatch)
cmake -B build-min \
  -DMW_OPT_COMPILER=OFF -DMW_OPT_FIBERS=OFF \
  -DMW_OPT_FLOAT64=OFF -DMW_DISPATCH_MODE=0
cmake --build build-min -j
```

See [Toolchain & Configuration](toolchain-and-config.md) for the complete list of compile-time flags and MCU presets.

---

## 2. Run Your First Script

Run an inline expression with `-e`:

```bash
./build/mwren-cli -e 'System.print("Hello from MicroWren!")'
```

Inspect the active build configuration with `--version` and memory/GC metrics with `--stats`:

```bash
./build/mwren-cli --version
./build/mwren-cli --stats -e 'System.print((1..10).reduce {|a, b| a + b })'
```

Or save a file `hello.wren`:

```wren
class Greeter {
  construct new(target) {
    _target = target
  }

  greet() {
    System.print("Hello, %(_target)!")
  }
}

Greeter.new("Cortex-M4").greet()
```

and execute it:

```bash
./build/mwren-cli hello.wren
```

---

## 3. Ahead-of-Time Compilation to `.mwb` (Flash XIP)

On constrained microcontrollers, you typically disable the on-target compiler (`MW_OPT_COMPILER=0`) and pre-compile scripts on the host with `mwren-cc` into a verified, 4-byte-aligned `.mwb` bytecode image that runs directly in place from Flash (`0` copies of bytecode or constants):

```bash
# Optimize and emit verified .mwb bytecode
./build/mwren-cc -O3 --target=arm --stats hello.wren -o hello.mwb

# Run the .mwb image directly
./build/mwren-cli --mwb hello.mwb
```

To embed bytecode directly into C firmware `.rodata` (using 0 bytes of SRAM for code):

```bash
./build/mwren-cc -O3 --target=arm --solidify hello_mwb.h --eval-const --symbol hello hello.wren
```

Then mount `hello_mwb_bytes` from Flash using `mw_load_bytecode()` (see [C99 Embedding API](embedding-c-api.md#9-loading-mwb-flash-xip-bytecode)).

---

## 4. Opting into `#!strict`, Gradual Types, and Value `struct`s

Start with idiomatic Wren, then add `#!strict`, type annotations, and unboxed `struct`s on hot paths for zero-allocation execution:

```wren
#!strict

struct Vec3 {
  var x: Float
  var y: Float
  var z: Float

  magSq() -> Float { return x * x + y * y + z * z }
}

var pos: Vec3 = Vec3.new(1.0, 2.0, 3.0)
var vel: Vec3 = Vec3.new(0.5, -0.25, 1.0)
var dt: Float = 0.1

for (step: Int in 0...1000) {
  pos.x = pos.x + vel.x * dt
  pos.y = pos.y + vel.y * dt
  pos.z = pos.z + vel.z * dt
}

System.print(pos.magSq())
```

In this loop:
- `pos` and `vel` are flattened across raw unboxed registers (`0` heap allocations).
- `step` is an unboxed `int32_t` loop counter.
- `pos.x + vel.x * dt` fuses into a single `FMA_F32` instruction under `mwren-cc -O3`.

---

## 5. Drop-In Single-File Amalgamation

If you are integrating MicroWren into an embedded firmware project without CMake, generate and drop `dist/mwren.h` + `dist/mwren.c` straight into your build:

```bash
python3 tools/amalgamate.py
```

Both files are freestanding ISO C99 with zero `<stdio.h>`, `<stdlib.h>`, or `<time.h>` dependencies and zero mutable globals.

---

## Next Steps

- [Language Tour](language-tour.md) — Complete Wren 0.4 language guide and MicroWren semantics
- [Gradual Types, `#!strict` & Value Structs](gradual-types.md) — Static typing, `struct`, `List<T>`, and performance guide
- [Standard Library Reference](stdlib.md) — Built-in classes, `ByteBuffer`, `Random`, and `Meta`
- [C99 Embedding API](embedding-c-api.md) — Static arenas, foreign bindings, DMA/C-struct views, and real-time budgets
- [Toolchain & Configuration](toolchain-and-config.md) — `mwren-cli`, `mwren-cc`, and `mwren_config.h` options
