# MicroWren

A diabolically optimized, freestanding-friendly pure-C99 port of [Wren 0.4](https://wren.io/) extended with **gradual optional static types, `#!strict` mode, unboxed value `struct`s, and typed collections**, engineered for **32-bit microcontrollers** (ARM Cortex-M, RISC-V RV32, ESP32, RP2040/RP2350, STM32) while running natively on 64-bit hosts.

## Highlights

- **32-bit & 64-bit Value Representations**: Default 4-byte LSB-tagged arena-offset values (`MW_VALUE_BITS=32`) with zero-shift `int31`, inline 0–3B strings, zero-copy Flash XIP ROM tags, and all-zero `null` — plus a compile-time `MW_VALUE_BITS=64` IEEE-754 NaN-boxed `double` mode.
- **Compressor Sliding Mark-Compact GC**: Zero-`malloc` static arena with 4-byte self-sizing object headers, Dense-Prefix Skipping, deterministic OOM handling, and forced-relocation stress verification (`MW_STRESS_GC=1`).
- **112-Opcode 32-Bit Register VM (3 Dispatch Backends)**: Inverted-partition `[Raw | Ref]` register frames, Clang `preserve_none`+`musttail`, computed-goto, and strict C99 `switch` backends sharing one opcode definition.
- **Gradual Static Types & Unboxed Value `struct`s**: 100% Wren 0.4 backward compatible with optional `#!strict`, `Int`/`U32`/`U8`/`Float`/`Bool`/`T?`, unboxed value `struct`s, `TypedList`, `FMA_F32`, and runtime boundary guards.
- **Dual-Layer Compilers & `.mwb` Flash XIP**: Optional on-target single-pass register compiler (`MW_OPT_COMPILER=1`) + host optimizing AOT compiler (`mwren-cc -O0..-O3`) emitting verified zero-copy `.mwb` bytecode.
- **Freestanding ISO C99 & Single-File Amalgamation**: Zero `<stdio.h>`/`<stdlib.h>`/`<time.h>` or mutable globals (`__BSS = 0 B`) in core library; generate `dist/mwren.h` + `dist/mwren.c` with `python3 tools/amalgamate.py`.

## Quick Start

```bash
# Build & run unit tests (32-bit / float32 + sanitizers)
cmake -B build -DMW_ENABLE_TESTS=ON -DMW_ENABLE_SANITIZERS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure

# Run a Wren script
./build/mwren-cli -e 'System.print("Hello from MicroWren!")'

# Compile to zero-copy .mwb Flash XIP bytecode and run
./build/mwren-cc -O3 benchmarks/vec3_fma_typed.wren -o vec3.mwb
./build/mwren-cli --mwb vec3.mwb

# Generate single-file amalgamation (dist/mwren.h + dist/mwren.c)
python3 tools/amalgamate.py
```

See [AGENTS.md](AGENTS.md) for the full architecture specification, coding standards, and verification build matrix.
