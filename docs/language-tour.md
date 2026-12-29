# MicroWren Language Tour

MicroWren is **100% backward compatible with Wren 0.4**: every core syntax construct, class/metaclass rule, closure capture semantic, fiber operation, and standard library class behaves identically to upstream Wren 0.4.

This guide covers the full core language. For MicroWren's optional static types, `#!strict` mode, unboxed value `struct`s, and `List<T>`, see [Gradual Types, `#!strict` & Value Structs](gradual-types.md).

---

## 1. Lexical Structure

### Comments & Shebangs

```wren
// Single-line comment

/* Block comments can span multiple lines
   /* and nest arbitrarily deep! */
*/
```

A Unix shebang on line 1 (`#!/usr/bin/env mwren-cli`) is ignored by the lexer. A leading UTF-8 BOM (`0xEF 0xBB 0xBF`) is also stripped automatically.

> Note: `#!strict` on line 1 is **not** a shebang—it enables MicroWren's strict unboxed typing mode (see [`#!strict` Mode](gradual-types.md#3-strict-mode)).

### Identifiers & Naming Conventions

- Identifiers begin with an ASCII letter or underscore and continue with letters, digits, or underscores (`[A-Za-z_][A-Za-z0-9_]*`), up to **64 characters**.
- `_name` accesses an **instance field** on `this`.
- `__name` accesses a **static field** on the enclosing class.
- Module-level variables starting with an **uppercase** letter (like class names) may be forward-referenced before their definition in the same module. Lowercase variables must be declared before use.

### Reserved Keywords

MicroWren adds **zero** new reserved keywords beyond Wren 0.4:

```text
as        break     class     construct continue  else
false     for       foreign   if        import    in
is        null      return    static    super     this
true      var       while
```

(`struct` is contextual—`var struct = 123` remains valid Wren 0.4.)

### Newlines

Statements are separated by newlines (no semicolons). Newlines are ignored immediately after binary/prefix operators, `,`, `(`, `[`, and `{`, and before a chained `.method` call:

```wren
var result = [1, 2, 3, 4]
  .where {|x| x % 2 == 0 }
  .map {|x| x * 10 }
  .toList
```

---

## 2. Values & Literals

Every value in MicroWren is an object (instances of classes inheriting from `Object`).

### Booleans & `null`

```wren
var ok = true
var nope = false
var empty = null
```

**Truthiness**: Only `false` and `null` are falsy. Every other value—including `0`, `""`, and `[]`—is truthy.

### Numbers (`Num`)

```wren
var a = 42         // decimal integer
var b = -3.14159   // floating-point
var c = 1.5e-3     // scientific notation
var d = 0xDEADBEEF // hexadecimal literal
```

> **Note**: MicroWren number literals follow Wren 0.4 exact syntax (no `_` digit separators): decimal (`42`, `3.14`), scientific (`1e6`, `2.5e-4`), and hexadecimal (`0xFF`, `0x1000`).

#### Numeric Precision Modes

MicroWren supports three compile-time numeric profiles:

| Build Profile | Default `Num` Representation | Whole Integers |
|---|---|---|
| `MW_VALUE_BITS=32`, `MW_OPT_FLOAT64=0` *(default)* | Zero-alloc `int31` (`[-1073741824, 1073741823]`) + lossless boxed `int32`/`uint32` + IEEE-754 `float32` | Exact 32-bit bitwise ops & MCU registers without `double` |
| `MW_VALUE_BITS=32`, `MW_OPT_FLOAT64=1` | Zero-alloc `int31` + boxed IEEE-754 `double` | Exact up to 2^53 (full Wren 0.4 `Num` precision) |
| `MW_VALUE_BITS=64` | 64-bit NaN-boxed IEEE-754 `double` | 100% upstream Wren 0.4 `Num` precision |

In all modes, `-0.0` compares equal to `0` (`-0 == 0` is `true`) while preserving `(-0).toString == "-0"` and `1 / -0 == -Num.infinity`.

### Strings (`String`)

Strings are immutable UTF-8 byte sequences (arbitrary raw bytes are also allowed via `\xXX` or `String.fromByte`). In default 32-bit mode, strings of length **0 to 3 bytes** are packed directly inside the 32-bit value with **zero heap allocation**.

#### Normal Strings & Escapes

```wren
var s = "Hello, world!\n"
```

Supported escape sequences:

| Escape | Meaning | Escape | Meaning |
|---|---|---|---|
| `\"` | Double quote | `\n` | Newline (`0x0A`) |
| `\\` | Backslash | `\r` | Carriage return (`0x0D`) |
| `\%` | Literal `%` | `\t` | Tab (`0x09`) |
| `\0` | Null byte (`0x00`) | `\v` | Vertical tab (`0x0B`) |
| `\a` | Bell (`0x07`) | `\xXX` | Raw single byte (2 hex digits) |
| `\b` | Backspace (`0x08`) | `\uXXXX` | UTF-8 Unicode code point (4 hex digits) |
| `\e` | Escape (`0x1B`) | `\UXXXXXXXX` | UTF-8 Unicode code point (8 hex digits) |
| `\f` | Form feed (`0x0C`) | | |

#### String Interpolation

Any expression can be embedded with `%(...)` (up to 8 levels of nesting):

```wren
var x = 6
var y = 7
System.print("%(x) * %(y) = %(x * y)") // 6 * 7 = 42
```

#### Raw Strings

Triple-quoted strings `"""..."""` do not process escapes or interpolation. If the opening `"""` is followed only by spaces/tabs and a newline, that first line is stripped; similarly, a final line containing only whitespace before the closing `"""` is stripped:

```wren
var raw = """
Line 1 with \n literal and %(no_interp)
Line 2
"""
```

### Lists, Maps, and Ranges

```wren
// List
var nums = [10, 20, 30]
nums.add(40)
System.print(nums[0])   // 10
System.print(nums[-1])  // 40 (negative indices count from the end)
System.print(nums[1..2]) // [20, 30] (slice via Range)

// Map (keys can be Bool, Class, Null, Num, Range, or String)
var cfg = {
  "baud": 115200,
  "parity": "none",
  true: 1
}
cfg["stopBits"] = 1
System.print(cfg["baud"]) // 115200

// Ranges
var inclusive = 1..5    // 1, 2, 3, 4, 5
var exclusive = 0...5   // 0, 1, 2, 3, 4
```

---

## 3. Variables & Scoping

Variables are declared with `var` and are lexically block-scoped:

```wren
var a = "outer"
{
  var a = "inner"
  System.print(a) // inner
}
System.print(a)   // outer
```

- Uninitialized `var x` defaults to `null`.
- Shadowing a variable from an outer block is allowed; redeclaring a variable in the same scope is a compile error.
- Closures capture local variables **by reference** (upvalues), including across separate loop iterations (each `for`/`while` iteration creates a fresh scope for variables declared inside the loop body).

---

## 4. Operators & Precedence

From **highest** to **lowest** precedence (matching `src/compiler/mw_compiler.c`):

| Precedence | Operators | Description | Associativity |
|---|---|---|---|
| 1 (highest) | `.` `()` `[]` | Member access, call, subscript | Left |
| 2 | `-` `!` `~` | Unary negate, logical not, bitwise not | Right (prefix) |
| 3 | `*` `/` `%` | Multiply, divide, remainder | Left |
| 4 | `+` `-` | Add / concatenate, subtract | Left |
| 5 | `..` `...` | Inclusive / exclusive range | Left |
| 6 | `<<` `>>` | Bitwise left / logical-unsigned right shift | Left |
| 7 | `&` | Bitwise AND | Left |
| 8 | `^` | Bitwise XOR | Left |
| 9 | `\|` | Bitwise OR | Left |
| 10 | `<` `<=` `>` `>=` | Relational comparisons | Left |
| 11 | `is` `as` | Runtime type check (`is`), MicroWren cast (`as`) | Left |
| 12 | `==` `!=` | Value equality / inequality | Left |
| 13 | `&&` | Short-circuit logical AND (returns operand value) | Left |
| 14 | `\|\|` | Short-circuit logical OR (returns operand value) | Left |
| 15 (lowest) | `?:` `=` | Conditional ternary, assignment | Right |

- **Short-circuit value preservation**: `null || "fallback"` evaluates to `"fallback"`, and `1 && 2` evaluates to `2`.
- **Overloadable operators**: Every binary/unary/subscript operator except `&&`, `||`, `?:`, `=`, `is`, and `as` is a method call on the left operand and can be overridden in user classes.

---

## 5. Control Flow

### `if` / `else`

```wren
if (temp > 80) {
  System.print("hot")
} else if (temp < 10) {
  System.print("cold")
} else {
  System.print("ok")
}
```

Single-statement branches do not require braces: `if (done) return`.

### `while`

```wren
var n = 5
while (n > 0) {
  n = n - 1
}
```

### `for`

`for` works over any object implementing the iterator protocol (`iterate(iter)` / `iteratorValue(iter)`), such as `Range`, `List`, `Map`, `String`, `ByteBuffer`, or custom `Sequence` subclasses:

```wren
for (i in 0...5) {
  System.print(i) // 0, 1, 2, 3, 4
}

for (entry in {"a": 1, "b": 2}) {
  System.print("%(entry.key) = %(entry.value)")
}
```

Integer range loops (`for (i in a..b)` / `for (i in a...b)`) are compiled directly to fast register loop instructions without allocating a `Range` object.

### `break` and `continue`

Both `break` and `continue` work inside `while` and `for` loops:

```wren
var sum = 0
for (i in 1..10) {
  if (i % 2 == 0) continue
  if (i > 7) break
  sum = sum + i
}
System.print(sum) // 1 + 3 + 5 + 7 = 16
```

---

## 6. Functions & Closures

Functions are first-class `Fn` instances created with `Fn.new { ... }` and invoked via `.call(...)` (up to **16 parameters**):

```wren
var add = Fn.new {|a, b| a + b }
System.print(add.call(3, 4)) // 7
System.print(add.arity)      // 2
```

A single-line block body implicitly returns its expression; a multi-line body requires an explicit `return` to return a non-`null` value:

```wren
var makeCounter = Fn.new {
  var count = 0
  return Fn.new {
    count = count + 1
    return count
  }
}

var next = makeCounter.call()
System.print(next.call()) // 1
System.print(next.call()) // 2
```

### Block Arguments

Methods can accept a trailing closure argument directly after the call:

```wren
var doubled = [1, 2, 3].map {|x| x * 2 }.toList
System.print(doubled) // [2, 4, 6]
```

This is syntactic sugar for `[1, 2, 3].map(Fn.new {|x| x * 2 })`.

---

## 7. Classes & Object-Oriented Programming

```wren
class Point {
  // Constructor
  construct new(x, y) {
    _x = x
    _y = y
  }

  // Named secondary constructor
  construct origin() {
    _x = 0
    _y = 0
  }

  // Getters
  x { _x }
  y { _y }

  // Setters
  x=(v) { _x = v }
  y=(v) { _y = v }

  // Operator overloading
  +(other) { Point.new(_x + other.x, _y + other.y) }

  // Subscript getter and setter
  [index] { index == 0 ? _x : _y }
  [index]=(v) {
    if (index == 0) _x = v else _y = v
  }

  // Static method and static field
  static zero {
    if (!__zero) __zero = Point.origin()
    return __zero
  }

  toString { "(%(_x), %(_y))" }
}

var p = Point.new(3, 4) + Point.new(1, 2)
System.print(p) // (4, 6)
```

### Key Class Rules

- **Overloading by arity**: A class can define `foo`, `foo()`, `foo(a)`, and `foo(a, b)` simultaneously—they have distinct method signatures (`foo`, `foo()`, `foo(_)`, `foo(_,_)`).
- **Fields**: Up to **255 instance fields** per class hierarchy. Fields are always private to the class's own methods (`_field` is always on `this`). Uninitialized fields default to `null`.
- **Single Inheritance**: Use `class Sub is Super { ... }`. Call inherited methods or constructors with `super(...)` / `super.method(...)`.
- **Constructors**: A `construct` method cannot `return` a value (bare `return` is allowed); it automatically returns the new instance.
- **Foreign Classes & Methods**: Declare C-backed classes and methods with `foreign class Name { ... }` and `foreign method(...)` / `foreign static method(...)` (see [C99 Embedding API](embedding-c-api.md#7-foreign-classes-and-foreign-methods)).
- **Attributes**: Wren 0.4 class and method attributes (`#key`, `#key = "val"`, `#group(a = 1, b = true)`, runtime `#!attr`) are parsed by the compiler.

---

## 8. Modules & `import`

Every file or `mw_interpret` unit is a module with its own top-level scope.

```wren
// Execute module for side effects only
import "init"

// Import specific top-level variables
import "random" for Random

// Import multiple variables and alias with `as`
import "math_utils" for clamp, Vector as Vec
```

Built-in optional modules available without a filesystem loader:
- `import "random" for Random` (when `MW_OPT_RANDOM=1`)
- `import "meta" for Meta` (when `MW_OPT_META=1` and `MW_OPT_COMPILER=1`)

For user modules, `mwren-cli` resolves relative `.wren` paths from the importing file's directory; embedded hosts supply `MwConfig.load_module_fn`.

---

## 9. Concurrency with Fibers

When `MW_OPT_FIBERS=1` (enabled by default), MicroWren supports full Wren 0.4 cooperative coroutines via `Fiber`:

```wren
var counter = Fiber.new {
  for (i in 1..3) {
    Fiber.yield(i * 10)
  }
  return "done"
}

while (!counter.isDone) {
  System.print(counter.call())
}
// Output:
// 10
// 20
// 30
// done
```

### Error Handling with `Fiber.try()`

Wren has no `try`/`catch` syntax—runtime errors abort the current fiber and can be caught by the caller with `try()`:

```wren
var risky = Fiber.new {
  Fiber.abort("sensor disconnected")
}

var err = risky.try()
System.print("Caught: %(err)")        // Caught: sensor disconnected
System.print("Stored: %(risky.error)") // Stored: sensor disconnected
```

See [Standard Library Reference — `Fiber`](stdlib.md#fiber) for `transfer()`, `transferError()`, `suspend()`, and `Fiber.current`.

---

## 10. Implementation Limits

| Limit | Value |
|---|---|
| Maximum identifier length | 64 bytes |
| Maximum parameters per function / method | 16 |
| Maximum local variables per function | 256 (up to 120 raw + 120 ref registers) |
| Maximum upvalues per function | 256 |
| Maximum instance fields per class | 255 |
| Maximum string interpolation nesting | 8 |
| Maximum parse recursion depth | 64 |
| Maximum fields per value `struct` | 16 |
| Maximum methods per value `struct` | 8 |
| Maximum value `struct` definitions per module | 32 |
