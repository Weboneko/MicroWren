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

## Documentation

Browse the full documentation in [`docs/`](docs/README.md):

- **[Getting Started](docs/getting-started.md)** — Build, run scripts, compile `.mwb` bytecode, and write your first `#!strict` program
- **[Language Tour](docs/language-tour.md)** — Complete Wren 0.4 core syntax, OOP, closures, modules, fibers, and numeric modes
- **[Gradual Types, `#!strict` & Value Structs](docs/gradual-types.md)** — Static annotations, unboxed `struct`s, `List<T>`, `as` casts, and zero-alloc MCU patterns
- **[Standard Library Reference](docs/stdlib.md)** — All core classes, `ByteBuffer`, `random`, and `meta`
- **[C99 Embedding API & MCU Integration](docs/embedding-c-api.md)** — Static arenas, Slot API & GC safety, foreign bindings, DMA/C-struct views, and Flash XIP loading
- **[Toolchain, AOT Compiler & Build Configuration](docs/toolchain-and-config.md)** — `mwren-cli`, `mwren-cc`, `--solidify`, `--emit-c-structs`, and `mwren_config.h` presets

See [AGENTS.md](AGENTS.md) for the internal architecture specification, coding standards, and verification build matrix.

## License

MicroWren is licensed under the [Mozilla Public License 2.0 (MPL-2.0)](LICENSE). You may statically link or embed MicroWren in open-source or proprietary OSes and firmware; modifications to MicroWren's own source files must remain under MPL-2.0.
