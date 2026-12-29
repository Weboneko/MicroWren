# Gradual Static Types, `#!strict`, Value Structs & Typed Lists

MicroWren extends Wren 0.4 with an **optional, gradual static type system**, **unboxed value `struct`s**, and **typed homogeneous lists (`List<T>`)** designed specifically to eliminate boxing overhead and GC pressure on 32-bit microcontrollers.

- **100% Wren 0.4 backward compatible**: Untyped code runs unchanged.
- **Minimal syntax footprint**: Only **1** new token (`->`) and **0** new reserved keywords. `struct` is contextual (`var struct = 123` is still valid Wren), `as` is reused for casts, and `#!strict` is a module-prolog directive.
- **Hardware-native execution**: Annotated scalar variables (`Int`, `U32`, `U8`, `Float`, `Bool`) and value `struct` fields live in the VM's **raw unboxed register partition**—never boxed on the heap and never scanned by the GC.

Compile-time feature flags (all enabled by default):
- `MW_OPT_GRADUAL_TYPES=1` — type annotations, `#!strict`, `as` casts, runtime guards
- `MW_OPT_STRUCTS=1` — unboxed value `struct`s (requires `MW_OPT_GRADUAL_TYPES=1`)
- `MW_OPT_TYPED_LISTS=1` — unboxed `List<Int>` / `List<U32>` / `List<U8>` / `List<Float>` (requires `MW_OPT_GRADUAL_TYPES=1`)

---

## 1. Built-In Type Annotations

### Unboxed Raw Scalar Types

These types are stored unboxed in raw VM registers (4 bytes each, zero heap allocation):

| Type | Underlying Representation | Notes |
|---|---|---|
| `Int` | Signed 32-bit integer (`int32_t`) | Wrapping/native 32-bit arithmetic, fast integer loops & comparisons |
| `U32` | Unsigned 32-bit integer (`uint32_t`) | Lossless bitmasks, shifts, peripheral registers |
| `U8` | Unsigned 8-bit integer (`uint8_t`) | Byte values (`0..255`), sensor/buffer processing |
| `Float` | IEEE-754 single precision (`float32`) | Native MCU FPU arithmetic & `FMA_F32` (`a + b * c`) fusion |
| `Bool` | Raw unboxed boolean (`0` / `1`) | Direct unboxed branch instructions (`JMP_RAW_Z`) |

### Dynamic & Reference Types

These live in the GC-traced reference register partition:

| Type | Meaning |
|---|---|
| `Any` | Dynamic Wren value (default when unannotated) |
| `Void` | No return value (methods/functions) |
| `Null` | The `null` value |
| `Num` | Dynamic Wren `Num` |
| `String` | `String` instance (inline 0–3B or heap/ROM string) |
| `List` | Dynamic `List` instance |
| `Map` | `Map` instance |
| `Range` | `Range` instance |
| `ByteBuffer` | `ByteBuffer` instance |
| `Fn` | Function / closure (`Fn`) |
| `ClassName` | Any user-defined class name (checked with runtime class guard) |
| `StructName` | User-defined value `struct` (flattened across raw registers!) |

### Compound Types

| Syntax | Meaning |
|---|---|
| `T?` | Nullable type (allows `T` or `null`). Cannot be applied to `Void`, `Any`, or `Null`. |
| `(T1, T2) -> R` | Function type signature (maps to `Fn` at runtime; `() -> R` for 0 params) |
| `List<Int>`, `List<U32>`, `List<U8>`, `List<Float>` | Specialized unboxed homogeneous `TypedList` |
| `List<T>`, `Map<K, V>` | Generic collection annotation syntax (nested `>>` like `List<List<Int>>` is supported) |

---

## 2. Where Type Annotations Go

### Local & Module Variables

```wren
var count: Int = 0
var mask: U32 = 0xFF00FF00
var byte: U8 = 255
var gain: Float = 0.75
var active: Bool = true
var label: String? = null
```

### Typed `for` Loop Counters

Annotating a range loop variable keeps the loop counter, limit check, and increment completely unboxed in raw registers:

```wren
var sum: Int = 0
for (i: Int in 0...1000) {
  sum = sum + i
}
System.print(sum) // 499500
```

### Method Parameters & Return Types

Use `: Type` on parameters and `-> ReturnType` before the method body:

```wren
class FastMath {
  static dot(ax: Float, ay: Float, bx: Float, by: Float) -> Float {
    return ax * bx + ay * by
  }

  static fib(n: Int) -> Int {
    if (n < 2) return n
    var a: Int = 0
    var b: Int = 1
    for (i: Int in 1...n) {
      var t: Int = a + b
      a = b
      b = t
    }
    return b
  }
}

System.print(FastMath.dot(3.0, 4.0, 2.0, 5.0)) // 26
System.print(FastMath.fib(20))                 // 6765
```

### Explicit Casts with `as`

Convert between numeric, raw, and dynamic types explicitly using `expr as Type` (same precedence as `is`):

```wren
#!strict
var x: Int = 7
var f: Float = x as Float
var back: Int = (f * 2.5) as Int
System.print(back) // 17
```

Supported conversions:
- **Raw-to-raw scalar conversions**: `Int`/`U8`/`U32` ↔ `Float` convert numerically (`Float` → `Int` truncates toward zero).
- **Dynamic-to-typed boundary checks**: casting a dynamic `Any`/`Num` expression to `Int`/`U32`/`U8`/`Float`/`Bool` or a class/nullable type checks the runtime type (for example, casting a non-integer dynamic `Num` to `Int` raises `TypeError`).

---

## 3. `#!strict` Mode

Place `#!strict` at the top of a module (line 1) to enable strict unboxed numeric defaults for that module:

```wren
#!strict

var sum: Int = 0
for (i in 0...1000) {
  sum = sum + i
}
System.print(sum) // 499500
```

What `#!strict` changes in that module:
1. **Unboxed literals by default**:
   - Integer literals in `int32_t` range compile directly as raw `Int`.
   - Floating-point literals compile directly as raw `Float`.
   - `true` / `false` literals compile directly as raw `Bool`.
2. **Unboxed `for` loops by default**:
   - `for (i in 0...n)` treats `i` as raw `Int` automatically even without `: Int`.
3. **Zero-allocation numeric kernels**:
   - Combined with value `struct`s and `mwren-cc -O3`, arithmetic expressions like `p.x = p.x + v.x * dt` stay entirely in raw registers and fuse into `FMA_F32` (`VFMA.F32` on Cortex-M4F).

Because `#!strict` is scoped per module, you can write high-level glue code in plain dynamic Wren and put `#!strict` only on DSP, physics, control-loop, or protocol-parsing modules.

---

## 4. Unboxed Value `struct`s

Value `struct`s are composite value types whose fields are **flattened directly into contiguous raw VM registers**—no heap object header, no pointer chasing, and zero GC allocations on creation or field mutation.

### Declaring & Using a Value `struct`

```wren
#!strict

struct Vec3 {
  var x: Float
  var y: Float
  var z: Float
}

var p: Vec3 = Vec3.new(1.0, 2.0, 3.0)
p.x = p.x + 2.5
System.print(p.x + p.y + p.z) // 8.5
```

Key properties:
- **Contextual keyword**: `struct` is only recognized as a declaration when followed by `Name { ... }`. Writing `var struct = 123` continues to work identically to Wren 0.4.
- **Zero-alloc constructor**: `Vec3.new(x, y, z)` writes directly into the destination's flattened raw registers without allocating on the heap.
- **Zero-instruction field access**: Reading `p.x` or writing `p.x = ...` directly addresses the field's register slot inside `p`.
- **Value semantics**: Assigning `var q: Vec3 = p` copies the struct's fields by value (mutating `q.x` does not affect `p.x`).

### Methods & Getters on Value `struct`s

Value `struct`s can define methods and getters directly in their body. Inside a struct method, every struct field is exposed directly as a local variable:

```wren
struct Vec2 {
  var x: Float
  var y: Float

  lenSq() -> Float { return x * x + y * y }
  scaled(k: Float) -> Vec2 { return Vec2.new(x * k, y * k) }
}

class Geom {
  static add(a: Vec2, b: Vec2) -> Vec2 {
    return Vec2.new(a.x + b.x, a.y + b.y)
  }
}

var a = Vec2.new(3.0, 4.0)
var b: Vec2 = Geom.add(a, Vec2.new(0.0, 0.0))
System.print(b.lenSq()) // 25
```

> **Tip**: Direct `Vec2.new(...)` construction infers the `Vec2` type automatically (`var a = Vec2.new(...)`). When receiving a `struct` returned from a method call, annotate the destination variable (`var b: Vec2 = ...`) so the single-pass compiler unboxes the return value into raw registers.

### Struct Limits & C ABI Bridging

- Up to **16 fields** and **8 methods** per `struct`, and up to **32 struct types** per compilation unit.
- Struct fields can be any raw scalar (`Float`, `Int`, `U32`, `U8`, `Bool`) or nested value `struct`.
- Need to share a `struct` layout with C firmware or DMA buffers? Run `mwren-cc --emit-c-structs structs.h file.wren` to auto-generate matching C99 `typedef struct`, `MW_CHECK_STRUCT_LAYOUT` compile-time assertions, and `MwCStructDesc` descriptors (see [Toolchain & Configuration](toolchain-and-config.md#4-c-struct-abi-header-generation)).

---

## 5. Typed Homogeneous Lists (`List<T>`)

When `MW_OPT_TYPED_LISTS=1`, MicroWren provides packed, unboxed typed lists for the four numeric scalar types:

| Constructor | Backing Element Type | Bytes / Element |
|---|---|---|
| `List<Int>.new()` | `int32_t` | 4 B |
| `List<U32>.new()` | `uint32_t` | 4 B |
| `List<U8>.new()` | `uint8_t` | 1 B |
| `List<Float>.new()` | `float` | 4 B |

```wren
var samples = List<Float>.new()
samples.add(1.25)
samples.add(2.5)
samples.add(3.75)

samples[0] = 2.0
var total: Float = samples[0] + samples[1] + samples[2]
System.print(total) // 8.25
```

```wren
var buf = List<U8>.new()
for (i: Int in 0...4) {
  buf.add(i * 10)
}
System.print("%(buf[0]), %(buf[3])") // 0, 30
```

- Elements are stored densely in a raw backing buffer (not tagged `MwValue`s) so the GC never traces elements of a `List<T>`.
- Indexed reads/writes (`xs[i]`, `xs[i] = v`) on statically known `List<T>` variables use zero-boxing typed opcodes.
- Typed lists remain full `List` / `Sequence` instances, so standard methods like `.count`, `.add`, `.clear()`, and iteration work seamlessly.

---

## 6. Runtime Boundary Guards & `TypeError`

Typed and untyped code can freely call each other. When a dynamic caller invokes a typed method, MicroWren enforces the parameter type at the boundary and aborts the current fiber with a `TypeError` on mismatch:

```wren
class Guard {
  static doubleIt(n: Int) -> Int { return n * 2 }
}

Guard.doubleIt("not_a_number") // Runtime error: TypeError: Expected Num.
```

- Passing a `null` to a non-nullable parameter triggers a `TypeError`; passing `null` to a nullable parameter (`String?`, `MyClass?`) succeeds.
- Passing an instance of a subclass to a superclass-typed parameter succeeds (`Dog` satisfies `Animal`).

---

## 7. Performance Tips for MCU Hot Loops

1. **Put `#!strict` on compute modules** so integer/float literals and `for` loop counters never box.
2. **Use `Float` (`float32`) instead of `Num`** on Cortex-M4F / M33 / RV32F / ESP32-S3 for single-cycle hardware FPU math and `FMA_F32` fusion.
3. **Use value `struct`s for small vectors, colors, PID states, and complex numbers** to eliminate heap allocations completely inside control loops.
4. **Use `List<U8>` / `List<Int>` / `List<Float>` or `ByteBuffer`** instead of dynamic `List` for large numeric arrays—up to 4× less RAM (for `U8`) and zero GC marking cost.
5. **Compile with `mwren-cc -O3 --target=arm|xtensa|riscv`** to enable constant folding, FMA fusion, compare-and-branch fusion, GVN, copy propagation, DCE, and tail-call promotion.
6. **Avoid string interpolation (`%(...)`) inside tight loops**—keep formatting outside the hot path.
