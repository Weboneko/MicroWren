# Standard Library Reference

MicroWren ships a complete Wren 0.4 core standard library plus an MCU-oriented **`ByteBuffer`** class and optional **`random`** and **`meta`** modules.

All pure-Wren higher-order methods (`Sequence`, `List.sort`, `Map.keys`/`values`, `String.bytes`/`codePoints`, `System.print*`, `Random.sample`/`shuffle`) are pre-compiled into the **Hybrid ROM Core** (`src/core/mw_core_rom.inc`), so the full standard library works identically even when the on-target compiler is disabled (`MW_OPT_COMPILER=0`).

---

## Core Class Hierarchy

```text
Object
├── Bool
├── Class
├── Fiber          (when MW_OPT_FIBERS=1)
├── Fn
├── Null
├── Num
├── Sequence
│   ├── ByteBuffer (when MW_OPT_BYTEBUFFER=1)
│   ├── List       (including typed List<Int/U32/U8/Float>)
│   ├── Map
│   ├── Range
│   └── String
└── System
```

Optional modules (imported via `import`):
- `import "random" for Random` (when `MW_OPT_RANDOM=1`)
- `import "meta" for Meta` (when `MW_OPT_META=1` and `MW_OPT_COMPILER=1`)

---

## `Object`

Root base class of all objects.

| Signature | Description |
|---|---|
| `Object.same(obj1, obj2)` | Static. `true` if `obj1` and `obj2` are the exact same object (or equal value types: `Bool`, `Null`, `Num`, `Range`, `String`). |
| `!` | Logical NOT (`false` for truthy objects; overridden on `Bool` and `Null`). |
| `==(other)` / `!=(other)` | Default reference equality / inequality. |
| `is(class)` / `x is Class` | `true` if the receiver is an instance of `class` or a subclass. |
| `toString` | String representation (`"instance of <ClassName>"` by default). |
| `type` | Returns the receiver's `Class`. |

---

## `Class`

Metaclass for all classes.

| Signature | Description |
|---|---|
| `name` | The class's name as a `String`. |
| `supertype` | The superclass, or `null` for `Object`. |
| `attributes` | Class attributes map (or `null` if none). |
| `toString` | Returns `name`. |

---

## `Bool`

Instances are `true` and `false`.

| Signature | Description |
|---|---|
| `!` | Logical negation (`!true == false`, `!false == true`). |
| `toString` | `"true"` or `"false"`. |

---

## `Null`

Singleton class of `null`.

| Signature | Description |
|---|---|
| `!` | Returns `true`. |
| `toString` | Returns `"null"`. |

---

## `Num`

Numeric values. See [Numeric Precision Modes](language-tour.md#numeric-precision-modes) for 32-bit `int31`/`float32` vs 64-bit `double` details.

### Static Constants & Parsing

| Signature | Description |
|---|---|
| `Num.pi` | $\pi \approx 3.141592653589793$ |
| `Num.tau` | $2\pi \approx 6.283185307179586$ |
| `Num.nan` | IEEE-754 `NaN` |
| `Num.infinity` | Positive infinity (`+Inf`) |
| `Num.largest` | Largest finite representable float (`FLT_MAX` or `DBL_MAX`) |
| `Num.smallest` | Smallest positive normalized float |
| `Num.maxSafeInteger` | Largest exact consecutive integer |
| `Num.minSafeInteger` | Smallest exact consecutive integer |
| `Num.fromString(str)` | Parses decimal, scientific, or `0x` hex string into a `Num`, or returns `null` if invalid. |

### Operators

| Signature | Description |
|---|---|
| `-` | Unary negation. |
| `+(n)`, `-(n)`, `*(n)`, `/(n)`, `%(n)` | Arithmetic operators (`%` is IEEE floating-point remainder). |
| `<(n)`, `<=(n)`, `>(n)`, `>=(n)`, `==(n)`, `!=(n)` | Numeric comparisons (`NaN != NaN`). |
| `~`, `&(n)`, `\|(n)`, `^(n)`, `<<(n)`, `>>(n)` | 32-bit bitwise operators (lossless even with `MW_OPT_FLOAT64=0`). |
| `..(n)`, `...(n)` | Constructs an inclusive (`..`) or exclusive (`...`) `Range`. |

### Core Instance Methods

| Signature | Description |
|---|---|
| `abs` | Absolute value. |
| `floor`, `ceil`, `round`, `truncate` | Rounding operations. |
| `fraction` | Fractional part (`this - this.truncate`). |
| `sign` | `-1`, `0`, or `1` (`-0` returns `0`). |
| `sqrt` | Square root. |
| `min(other)`, `max(other)` | Smaller / larger of `this` and `other`. |
| `clamp(min, max)` | Clamps `this` to `[min, max]`. |
| `isNan`, `isInfinity`, `isInteger` | Boolean numeric predicates. |
| `toString` | Freestanding formatted string (`"nan"`, `"infinity"`, `"-infinity"`, `"-0"`, etc.). |

### Transcendental Math Methods (`MW_OPT_NUM_MATH=1`)

Enabled by default; set `MW_OPT_NUM_MATH=0` to strip `libm` transcendentals on ultra-small MCUs.

| Signature | Description |
|---|---|
| `sin`, `cos`, `tan` | Trigonometric functions (radians). |
| `asin`, `acos`, `atan` | Inverse trigonometric functions (radians). |
| `atan(x)` | Two-argument arctangent `atan2(this, x)`. |
| `cbrt` | Cube root. |
| `exp` | $e^x$. |
| `log`, `log2` | Natural logarithm ($\ln x$) and base-2 logarithm ($\log_2 x$). |
| `pow(power)` | Exponentiation `this ^ power`. |

---

## `Sequence`

Abstract base class providing lazy and eager collection operations for any subclass implementing `iterate(iter)` and `iteratorValue(iter)`.

| Signature | Description |
|---|---|
| `all(predicate)` | `true` if `predicate.call(elem)` is truthy for all elements (short-circuits). |
| `any(predicate)` | `true` if `predicate.call(elem)` is truthy for any element (short-circuits). |
| `contains(element)` | `true` if any element equals `element`. |
| `count` | Number of elements (O(N) default; O(1) on `List`, `Map`, `ByteBuffer`). |
| `count(predicate)` | Number of elements matching `predicate`. |
| `each(fn)` | Invokes `fn.call(elem)` for every element. |
| `isEmpty` | `true` if the sequence has no elements. |
| `map(fn)` | Lazy `Sequence` transforming each element with `fn`. |
| `where(predicate)` | Lazy `Sequence` yielding elements where `predicate` is truthy. |
| `skip(count)` | Lazy `Sequence` skipping the first `count` elements. |
| `take(count)` | Lazy `Sequence` yielding at most the first `count` elements. |
| `reduce(fn)` | Left-folds non-empty sequence using first element as initial accumulator. |
| `reduce(acc, fn)` | Left-folds sequence starting from `acc`. |
| `join()` / `join(sep)` | Converts elements via `toString` and concatenates with `""` or `sep`. |
| `toList` | Materializes all elements into a new `List`. |

```wren
var res = (1..20)
  .where {|n| n % 3 == 0 }
  .map {|n| n * n }
  .take(3)
  .toList
System.print(res) // [9, 36, 81]
```

---

## `String` (`is Sequence`)

Immutable UTF-8 string. Iterating directly over a `String` yields single-code-point strings.

### Static Methods

| Signature | Description |
|---|---|
| `String.fromCodePoint(cp)` | Returns a 1-code-point UTF-8 `String` for Unicode scalar `cp`. |
| `String.fromByte(byte)` | Returns a 1-byte `String` for raw byte `0..255`. |

### Instance Methods & Properties

| Signature | Description |
|---|---|
| `+(other)` | Concatenates two strings. |
| `*(count)` | Repeats string `count` times (non-negative integer). |
| `[index]` | Single code-point string at byte index (negative indices from end) or substring slice via `Range`. |
| `count` | Number of UTF-8 code points. |
| `byteCount` | Byte length of the string. |
| `bytes` | Indexable `Sequence` of raw byte values (`0..255`) with `.count` and `[i]`. |
| `codePoints` | Indexable `Sequence` of integer Unicode code points with `.count` and `[i]`. |
| `contains(sub)` | `true` if `sub` occurs anywhere in the string. |
| `startsWith(prefix)` | `true` if the string starts with `prefix`. |
| `endsWith(suffix)` | `true` if the string ends with `suffix`. |
| `indexOf(sub)` | Byte index of first occurrence of `sub`, or `-1`. |
| `indexOf(sub, start)` | Byte index of first occurrence at or after `start`, or `-1`. |
| `replace(from, to)` | Replaces all occurrences of `from` with `to`. |
| `split(delim)` | Splits into a `List` of substrings separated by `delim`. |
| `trim()` / `trim(chars)` | Trims leading & trailing whitespace (or characters in `chars`). |
| `trimStart()` / `trimStart(chars)` | Trims leading whitespace (or `chars`). |
| `trimEnd()` / `trimEnd(chars)` | Trims trailing whitespace (or `chars`). |
| `iterate(iter)` / `iteratorValue(iter)` | `Sequence` protocol (iterates UTF-8 code points as strings). |
| `toString` | Returns `this`. |

---

## `List` (`is Sequence`)

Growable, indexable array. Also serves as the runtime class of typed homogeneous lists (`List<Int>`, `List<U32>`, `List<U8>`, `List<Float>`).

### Static Methods

| Signature | Description |
|---|---|
| `List.new()` | Creates an empty dynamic list (`[]`). |
| `List.filled(size, element)` | Creates a list of length `size` filled with `element`. |
| `List<T>.new()` | Creates an unboxed typed list (`T` ∈ `Int`, `U32`, `U8`, `Float`; see [Typed Lists](gradual-types.md#5-typed-homogeneous-lists-listt)). |

### Instance Methods & Properties

| Signature | Description |
|---|---|
| `[index]` / `[range]` | Element access (negative index from end) or slice copy via `Range`. |
| `[index]=(value)` | Replaces element at `index`. |
| `+(other)` | Concatenates `this` and `other` into a new list. |
| `*(count)` | Repeats list elements `count` times into a new list. |
| `add(item)` | Appends `item` and returns `item`. |
| `addAll(other)` | Appends every element of sequence `other` and returns `other`. |
| `insert(index, item)` | Inserts `item` at `index` (supports negative indices; `-1` appends). |
| `removeAt(index)` | Removes and returns the element at `index`. |
| `remove(value)` | Removes first occurrence of `value` (returns it, or `null` if absent). |
| `clear()` | Removes all elements. |
| `count` | Number of elements. |
| `isEmpty` | `true` if `count == 0`. |
| `indexOf(value)` | Index of first element equal to `value`, or `-1`. |
| `swap(i0, i1)` | Swaps elements at `i0` and `i1`. |
| `sort()` / `sort(comparer)` | In-place quicksort (default ascending `<`, or custom `{|a, b| ... }`); returns `this`. |
| `iterate(iter)` / `iteratorValue(iter)` | `Sequence` protocol. |
| `toString` | Formats as `"[a, b, c]"`. |

---

## `Map` (`is Sequence`)

Hash table mapping keys (`Bool`, `Class`, `Null`, `Num`, `Range`, `String`) to arbitrary values. Iterating a `Map` yields `MapEntry` objects with `.key` and `.value`.

| Signature | Description |
|---|---|
| `Map.new()` | Static. Creates an empty map (`{}`). |
| `[key]` / `[key]=(value)` | Gets value for `key` (or `null` if absent) / inserts or updates `key`. |
| `containsKey(key)` | `true` if `key` exists in the map (even if its value is `null`). |
| `remove(key)` | Removes `key` and returns its previous value (or `null`). |
| `clear()` | Removes all entries. |
| `count` | Number of key-value entries. |
| `isEmpty` | `true` if `count == 0`. |
| `keys` | Lazy `Sequence` of map keys. |
| `values` | Lazy `Sequence` of map values. |
| `iterate(iter)` / `iteratorValue(iter)` | Iterates `MapEntry` items (`entry.key`, `entry.value`). |
| `toString` | Formats as `"{k1: v1, k2: v2}"`. |

---

## `Range` (`is Sequence`)

Numeric range constructed with `from..to` (inclusive) or `from...to` (exclusive). Supports both ascending (`1..5`) and descending (`5..1`) iteration.

| Signature | Description |
|---|---|
| `from` | Starting endpoint. |
| `to` | Ending endpoint. |
| `min` | Smaller of `from` and `to`. |
| `max` | Larger of `from` and `to`. |
| `isInclusive` | `true` for `..`, `false` for `...`. |
| `contains(value)` | `true` if `value` lies within the range bounds. |
| `iterate(iter)` / `iteratorValue(iter)` | Steps by `+1` or `-1` from `from` toward `to`. |
| `toString` | `"from..to"` or `"from...to"`. |

---

## `Fn`

First-class function or closure.

| Signature | Description |
|---|---|
| `Fn.new(block)` | Static. Returns the block argument as a `Fn` instance. |
| `arity` | Number of parameters declared by the function (`0..16`). |
| `call(...)` | Invokes the function with the exact matching number of arguments (`call()`, `call(a)`, …, up to 16 args). |
| `toString` | Returns `"<fn>"`. |

---

## `Fiber`

Cooperative coroutines (available when `MW_OPT_FIBERS=1`).

### Static Methods

| Signature | Description |
|---|---|
| `Fiber.new(fn)` | Creates a new fiber that will run `fn` (0 or 1 parameter). |
| `Fiber.current` | Returns the currently running `Fiber`. |
| `Fiber.yield()` / `Fiber.yield(value)` | Suspends the current fiber and returns `null` or `value` to its caller. |
| `Fiber.suspend()` | Suspends the current fiber and returns control directly to the C host (`mw_interpret`/`mw_call`). |
| `Fiber.abort(message)` | Aborts the current fiber with runtime error `message` (catchable by `try()`). |

### Instance Methods & Properties

| Signature | Description |
|---|---|
| `call()` / `call(value)` | Resumes the fiber, returning when it yields or completes (propagates errors). |
| `try()` / `try(value)` | Like `call`, but catches `Fiber.abort` / runtime errors and returns the error message (or `null` if no error). |
| `transfer()` / `transfer(value)` | Symmetric coroutine transfer: suspends current fiber and switches to target without pushing a caller link. |
| `transferError(error)` | Transfers control to the target fiber and immediately aborts it with `error`. |
| `error` | Error message if the fiber aborted, otherwise `null`. |
| `isDone` | `true` if the fiber has finished executing or aborted. |

---

## `System`

Host I/O, clock, and GC control. All methods are static and route through `MwConfig` callbacks (`write_fn`, `clock_fn`).

| Signature | Description |
|---|---|
| `System.print()` | Writes a newline. |
| `System.print(object)` | Writes `object.toString` followed by a newline; returns `object`. |
| `System.printAll(sequence)` | Writes every element's `toString` in `sequence`, then a newline. |
| `System.write(object)` | Writes `object.toString` without a trailing newline; returns `object`. |
| `System.writeAll(sequence)` | Writes every element's `toString` without a trailing newline. |
| `System.clock` | Elapsed seconds as a `Num` from `MwConfig.clock_fn` (returns `0` if unset). |
| `System.gc()` | Triggers an immediate Compressor mark-compact GC cycle. |

---

## `ByteBuffer` (`is Sequence`)

Available when `MW_OPT_BYTEBUFFER=1` (enabled by default). Provides bounds-checked, endian-explicit binary I/O—and can also wrap **zero-copy C/DMA buffers and C structs** created from C via `mw_set_slot_bytebuffer_view()` or `mw_set_slot_c_struct_view()`.

```wren
var pkt = ByteBuffer.new(12)
pkt.writeU32LE(0, 42)
pkt.writeF32LE(4, 23.5)
pkt.writeU16BE(8, 0xABCD)
pkt[10] = 0x55

System.print(pkt.readU32LE(0))   // 42
System.print(pkt.readF32LE(4))   // 23.5
System.print(pkt.readU16BE(8))   // 43981
System.print(pkt[10])            // 85
```

### Construction, Sizing & Bulk Operations

| Signature | Description |
|---|---|
| `ByteBuffer.new(size)` | Static. Allocates a zero-initialized `ByteBuffer` of `size` bytes. |
| `count` | Length in bytes. |
| `isEmpty` | `true` if `count == 0`. |
| `[offset]` / `[offset]=(val)` | Reads / writes unsigned byte (`U8`) at `offset`. |
| `fill(byte)` | Fills every byte in the buffer with `byte & 0xFF`. |
| `slice(start, length)` | Returns a new `ByteBuffer` copy of `[start, start + length)`. |
| `iterate(iter)` / `iteratorValue(iter)` | Iterates bytes (`0..255`) as a `Sequence`. |
| `toString` | Returns a summary string for the buffer. |

### Endian-Explicit Typed Readers & Writers

All offsets are in **bytes** and strictly bounds-checked (out-of-bounds or writes to a `MW_VIEW_RO` / detached view abort the fiber cleanly):

| Type | Read Methods | Write Methods | Width |
|---|---|---|---|
| Signed 8-bit | `readI8(off)` | `writeI8(off, val)` | 1 B |
| Unsigned 8-bit | `readU8(off)` | `writeU8(off, val)` | 1 B |
| Signed 16-bit | `readI16LE(off)`, `readI16BE(off)` | `writeI16LE(off, val)`, `writeI16BE(off, val)` | 2 B |
| Unsigned 16-bit | `readU16LE(off)`, `readU16BE(off)` | `writeU16LE(off, val)`, `writeU16BE(off, val)` | 2 B |
| Signed 32-bit | `readI32LE(off)`, `readI32BE(off)` | `writeI32LE(off, val)`, `writeI32BE(off, val)` | 4 B |
| Unsigned 32-bit | `readU32LE(off)`, `readU32BE(off)` | `writeU32LE(off, val)`, `writeU32BE(off, val)` | 4 B |
| IEEE-754 `float32` | `readF32LE(off)`, `readF32BE(off)` | `writeF32LE(off, val)`, `writeF32BE(off, val)` | 4 B |

---

## Optional Module: `random` (`MW_OPT_RANDOM=1`)

```wren
import "random" for Random

var rng = Random.new(12345)
System.print(rng.int(1, 7))        // integer in [1, 6]
System.print(rng.float())          // float in [0.0, 1.0)

var deck = [1, 2, 3, 4, 5]
rng.shuffle(deck)
System.print(rng.sample(deck, 2))
```

| Signature | Description |
|---|---|
| `Random.new()` | Seeds from `MwConfig.random_seed_fn` (or deterministic default seed if unset). |
| `Random.new(seed)` | Seeds with a `Num` or `List` of numbers. |
| `float()` | Random float in `[0.0, 1.0)`. |
| `float(end)` | Random float in `[0.0, end)`. |
| `float(start, end)` | Random float in `[start, end)`. |
| `int()` | Random 32-bit integer. |
| `int(end)` | Random integer in `[0, end)`. |
| `int(start, end)` | Random integer in `[start, end)`. |
| `sample(list)` | Returns one random element from non-empty `list`. |
| `sample(list, count)` | Returns a new `List` of `count` unique elements sampled from `list`. |
| `shuffle(list)` | Shuffles `list` in place (Fisher-Yates). |

---

## Optional Module: `meta` (`MW_OPT_META=1`, requires `MW_OPT_COMPILER=1`)

Runtime compilation and module reflection:

```wren
import "meta" for Meta

var fn = Meta.compileExpression("6 * 7")
System.print(fn.call()) // 42

Meta.eval("var dynamicVar = 99")
```

| Signature | Description |
|---|---|
| `Meta.compile(source)` | Compiles `source` statements into a 0-arity `Fn` (or returns `null` on compile error). |
| `Meta.compileExpression(expr)` | Compiles a single expression into a 0-arity `Fn` that evaluates and returns it. |
| `Meta.eval(source)` | Compiles and immediately executes `source` in the current module. |
| `Meta.getModuleVariables(moduleName)` | Returns a `List` of variable name `String`s defined in `moduleName`. |
