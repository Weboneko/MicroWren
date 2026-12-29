# MicroWren Documentation

Welcome to the official documentation for **MicroWren**—a pure-C99, 32-bit-MCU-optimized port of [Wren 0.4](https://wren.io/) with gradual optional static types, `#!strict` mode, unboxed value `struct`s, typed lists (`List<T>`), `ByteBuffer`, and zero-copy `.mwb` Flash XIP execution.

---

## Guides & References

| Guide | What You'll Find |
|---|---|
| **[Getting Started](getting-started.md)** | Building from source, running scripts with `mwren-cli`, AOT compiling to `.mwb` with `mwren-cc`, a first `#!strict` + `struct` program, and single-file amalgamation. |
| **[Language Tour](language-tour.md)** | Complete Wren 0.4 language reference: syntax, literals, strings & raw strings, operators & precedence, control flow, closures, classes, modules, fibers, and MicroWren numeric precision modes. |
| **[Gradual Types, `#!strict` & Value Structs](gradual-types.md)** | Static type annotations (`Int`, `U32`, `U8`, `Float`, `Bool`, `T?`, `(A) -> R`), `#!strict` modules, unboxed value `struct`s (fields + methods), `List<T>`, `as` casts, runtime `TypeError` boundary guards, and MCU hot-loop tips. |
| **[Standard Library Reference](stdlib.md)** | Every built-in class and method (`Object`, `Class`, `Bool`, `Null`, `Num`, `Sequence`, `String`, `List`, `Map`, `Range`, `Fn`, `Fiber`, `System`), MCU `ByteBuffer`, and optional `random` / `meta` modules. |
| **[C99 Embedding API & MCU Integration](embedding-c-api.md)** | Zero-`malloc` static arenas (`mw_vm_init_static`), `MwConfig` callbacks, compacting-GC Slot API safety, `MwHandle`, calling Wren from C, foreign classes & methods, instruction budgets, zero-copy `ByteBuffer`/DMA/C-struct views, and `.mwb` loading. |
| **[Toolchain, AOT Compiler & Build Configuration](toolchain-and-config.md)** | `mwren-cli`, `mwren-cc` (`-O0`..`-O3`, `--target`, `--solidify`, `--eval-const`, `--emit-c-structs`), amalgamation (`dist/mwren.{h,c}`), full `mwren_config.h` option matrix, and MCU build presets. |

---

## Quick Navigation by Goal

- **New to MicroWren or Wren?** Start with [Getting Started](getting-started.md), then read the [Language Tour](language-tour.md).
- **Writing fast, zero-allocation numeric or DSP code?** Jump straight to [Gradual Types, `#!strict` & Value Structs](gradual-types.md).
- **Looking up a method on `String`, `List`, `Map`, `Num`, `Fiber`, or `ByteBuffer`?** Check the [Standard Library Reference](stdlib.md).
- **Embedding MicroWren in C99 or microcontroller firmware?** Read [C99 Embedding API & MCU Integration](embedding-c-api.md) and [Toolchain & Configuration](toolchain-and-config.md).
- **Working on the VM, GC, or compiler internals?** See [AGENTS.md](../AGENTS.md) for the internal architecture specification, coding standards, and verification build matrix.
