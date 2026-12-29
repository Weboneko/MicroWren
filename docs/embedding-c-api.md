# C99 Embedding API & MCU Integration Guide

MicroWren is designed to embed cleanly into **bare-metal microcontrollers, RTOS firmware, and 64-bit host applications** with strict ISO C99 portability:

- Zero `<stdio.h>`, `<stdlib.h>`, or `<time.h>` dependencies in the core library.
- Zero mutable global state (`__BSS = 0 B`): you can run multiple independent `MwVM` instances side by side.
- Zero `malloc` required when using `mw_vm_init_static()`.
- Deterministic Out-of-Memory (`MW_RESULT_OUT_OF_MEMORY`) and instruction-budget preemption (`MW_RESULT_INSTRUCTION_LIMIT`).

All public types and functions live in [include/mwren.h](../include/mwren.h) (or the single-header amalgamation `dist/mwren.h`).

---

## 1. Adding MicroWren to Your Project

### Option A: Single-File Amalgamation (Simplest for Firmware)

Generate `dist/mwren.h` and `dist/mwren.c` and drop both into your project:

```bash
python3 tools/amalgamate.py
```

Compile `dist/mwren.c` as C99 (`-std=c99`), passing any `-DMW_*` overrides or `-DMW_USER_CONFIG_HEADER="my_mw_config.h"`.

### Option B: CMake Static Library

Add MicroWren via `add_subdirectory()` and link against the `mwren` target:

```cmake
add_subdirectory(MicroWren)
target_link_libraries(my_app PRIVATE mwren)
```

---

## 2. VM Lifecycle & Zero-`malloc` Static Arenas

### Static Fixed-Arena Initialization (Recommended for MCUs)

MicroWren can run entirely inside a caller-provided byte buffer—no heap allocator needed:

```c
#include "mwren.h"
#include <stdio.h>
#include <string.h>

static void my_write(MwVM *vm, const char *text, size_t len) {
  (void)vm;
  fwrite(text, 1, len, stdout);
}

static void my_error(MwVM *vm, MwErrorType type, const char *mod, int line, const char *msg) {
  (void)vm;
  fprintf(stderr, "[%d %s:%d] %s\n", (int)type, mod ? mod : "main", line, msg ? msg : "");
}

int main(void) {
  /* 128 KB static SRAM arena (covers on-target mw_interpret compiler scratch;
   * VM-only .mwb Flash XIP builds run comfortably in 4–8 KB). */
  static uint8_t arena[128 * 1024];

  MwConfig cfg;
  mw_config_init(&cfg);
  cfg.write_fn = my_write;
  cfg.error_fn = my_error;

  MwVM *vm = mw_vm_init_static(arena, sizeof(arena), &cfg);
  if (vm == NULL) {
    return 1;
  }

  const char *src = "System.print(\"Hello from static SRAM!\")";
  MwResult res = mw_interpret(vm, "main", src, strlen(src));

  mw_vm_free(vm); /* Runs foreign finalizers; does not free `arena` */
  return res == MW_RESULT_OK ? 0 : 1;
}
```

Use `mw_vm_min_arena_size(max_handles, min_heap_bytes)` to compute the minimum arena size required for a given handle pool capacity and movable heap size.

### Dynamic Allocator Mode

On hosts or systems with `realloc`, supply `cfg.realloc_fn` and `cfg.initial_heap_size` (and optional `cfg.max_heap_size`) and call `mw_vm_new(&cfg)`:

```c
MwConfig cfg;
mw_config_init(&cfg);
cfg.realloc_fn = my_realloc; /* Same signature as Wren: realloc(ptr, new_size, user_data) */
cfg.initial_heap_size = 256 * 1024;
MwVM *vm = mw_vm_new(&cfg);
/* ... */
mw_vm_free(vm);
```

### Inspection & Explicit GC

```c
mw_collect_garbage(vm);

MwVmStats stats;
mw_vm_get_stats(vm, &stats);
/* stats.arena_bytes, stats.heap_capacity, stats.heap_used,
 * stats.heap_peak, stats.gc_count, stats.gc_bytes_reclaimed */
```

---

## 3. Configuration Callbacks (`MwConfig`)

Always initialize `MwConfig` with `mw_config_init(&cfg)` before setting fields:

| Field | Signature / Type | Purpose |
|---|---|---|
| `realloc_fn` | `void *(*)(void *mem, size_t new_size, void *ud)` | Allocator for `mw_vm_new` (ignored by `mw_vm_init_static`). |
| `write_fn` | `void (*)(MwVM *vm, const char *text, size_t len)` | Length-aware output callback for `System.print` / `System.write`. |
| `error_fn` | `void (*)(MwVM *vm, MwErrorType type, const char *mod, int line, const char *msg)` | Reports `MW_ERROR_COMPILE`, `MW_ERROR_RUNTIME`, `MW_ERROR_STACK_TRACE`, `MW_ERROR_OUT_OF_MEMORY`. |
| `clock_fn` | `double (*)(void *ud)` | Seconds provider for `System.clock`. |
| `random_seed_fn` | `uint32_t (*)(void *ud)` | Entropy seed provider for `Random.new()`. |
| `tick_fn` | `bool (*)(MwVM *vm)` | Periodic preemption hook (called every `tick_interval` ops); return `false` to abort with `MW_RESULT_INSTRUCTION_LIMIT`. |
| `load_module_fn` | `const char *(*)(MwVM *vm, const char *importer, const char *name, size_t *out_len)` | Resolves `import "name"` source code; return `NULL` if not found. |
| `load_module_complete_fn` | `void (*)(MwVM *vm, const char *name, const char *source)` | Optional cleanup called after MicroWren finishes compiling a loaded module buffer. |
| `bind_foreign_class_fn` | `MwForeignClassMethods (*)(MwVM *vm, const char *mod, const char *cls)` | Binds `allocate` and `finalize` callbacks for `foreign class`. |
| `bind_foreign_method_fn` | `MwForeignMethodFn (*)(MwVM *vm, const char *mod, const char *cls, bool is_static, const char *sig)` | Binds C functions for `foreign` methods. |
| `initial_heap_size` / `max_heap_size` | `size_t` | Arena sizing for `mw_vm_new`. |
| `max_handles` | `uint16_t` | Non-moving `MwHandle` pool size (default `32` when `0`). |
| `tick_interval` | `uint16_t` | Instruction interval between `tick_fn` polls. |
| `user_data` | `void *` | Opaque context pointer accessible via `mw_get_user_data(vm)` / `mw_set_user_data(vm, ud)`. |

### Return Codes (`MwResult`)

| Result | Meaning |
|---|---|
| `MW_RESULT_OK` | Execution or load succeeded. |
| `MW_RESULT_COMPILE_ERROR` | Syntax or compile-time error. |
| `MW_RESULT_RUNTIME_ERROR` | Uncaught runtime error / `Fiber.abort`. |
| `MW_RESULT_OUT_OF_MEMORY` | Deterministic OOM (VM remains intact and uncorrupted). |
| `MW_RESULT_INVALID_BYTECODE` | `.mwb` failed alignment, version, CRC32, or verifier check. |
| `MW_RESULT_INSTRUCTION_LIMIT` | Exceeded `mw_set_instruction_limit()` budget or `tick_fn` returned `false`. |

---

## 4. Real-Time Execution Budgets

Protect firmware watchdogs or time-sliced RTOS tasks by bounding VM execution:

```c
mw_set_instruction_limit(vm, 50000u); /* 0 = unlimited */
MwResult res = mw_call(vm, tick_handle);
if (res == MW_RESULT_INSTRUCTION_LIMIT) {
  /* Script exceeded budget; VM state is clean */
}
uint32_t left = mw_get_instructions_remaining(vm);
```

Instruction budgets are checked on backward jumps and function calls (minimal overhead in straight-line code). You can also install `cfg.tick_fn` + `cfg.tick_interval` to poll hardware timers or RTOS yield flags cooperatively.

---

## 5. Slot API & Compacting-GC Safety Rules

MicroWren uses a **Compressor Sliding Mark-Compact GC** that moves live objects in RAM during garbage collection. To stay 100% safe across compactions:

> [!WARNING]
> **Borrowed pointers (`mw_get_slot_bytes`, `mw_get_slot_foreign`, `mw_get_slot_bytebuffer`) are only valid until the next VM operation that can allocate** (such as `mw_set_slot_string`, `mw_set_slot_new_*`, `mw_insert_in_list`, `mw_set_map_value`, `mw_call`, or `mw_collect_garbage`). Re-fetch the pointer from its slot after any allocation, or pin long-lived values in an `MwHandle`.

### Ensuring & Inspecting Slots

```c
bool   mw_ensure_slots(MwVM *vm, int num_slots);
int    mw_get_slot_count(const MwVM *vm);
MwType mw_get_slot_type(const MwVM *vm, int slot);
```

`MwType` values: `MW_TYPE_BOOL`, `MW_TYPE_NUM`, `MW_TYPE_FOREIGN`, `MW_TYPE_LIST`, `MW_TYPE_MAP`, `MW_TYPE_NULL`, `MW_TYPE_STRING`, `MW_TYPE_BYTEBUFFER`, `MW_TYPE_UNKNOWN`.

### Primitives & Strings

| Read from Slot | Write to Slot |
|---|---|
| `mw_get_slot_bool(vm, slot)` | `mw_set_slot_null(vm, slot)` |
| `mw_get_slot_int(vm, slot)` (`int32_t`) | `mw_set_slot_bool(vm, slot, val)` |
| `mw_get_slot_u32(vm, slot)` (`uint32_t`) | `mw_set_slot_int(vm, slot, val)` |
| `mw_get_slot_float(vm, slot)` (`float`) | `mw_set_slot_u32(vm, slot, val)` |
| `mw_get_slot_double(vm, slot)` (`double`) | `mw_set_slot_float(vm, slot, val)` |
| `mw_get_slot_bytes(vm, slot, &out_len)` | `mw_set_slot_double(vm, slot, val)` |
| | `mw_set_slot_string(vm, slot, cstr)` |
| | `mw_set_slot_bytes(vm, slot, ptr, len)` |

> Note: `mw_set_slot_*` functions that may allocate return `bool` (`false` on OOM). `mw_get_slot_bytes()` works seamlessly for both heap strings and inline 0–3B immediate strings.

### Lists & Maps

```c
/* Lists */
mw_set_slot_new_list(vm, list_slot);
int  n = mw_get_list_count(vm, list_slot);
bool ok1 = mw_insert_in_list(vm, list_slot, -1, elem_slot); /* -1 appends */
bool ok2 = mw_get_list_element(vm, list_slot, idx, out_slot);
bool ok3 = mw_set_list_element(vm, list_slot, idx, val_slot);

/* Maps */
mw_set_slot_new_map(vm, map_slot);
int  m = mw_get_map_count(vm, map_slot);
bool has = mw_get_map_contains_key(vm, map_slot, key_slot);
bool ok4 = mw_set_map_value(vm, map_slot, key_slot, val_slot);
bool ok5 = mw_get_map_value(vm, map_slot, key_slot, out_slot);
bool ok6 = mw_remove_map_value(vm, map_slot, key_slot, removed_slot);
```

### Non-Moving GC Handles (`MwHandle`)

To retain a Wren object (or a compiled call signature) across multiple host calls and GC cycles:

```c
MwHandle *h = mw_get_slot_handle(vm, slot); /* Returns NULL if handle pool is full */
/* ... later, after arbitrary GC cycles ... */
mw_set_slot_handle(vm, 0, h);
/* Always release handles when done! */
mw_release_handle(vm, h);
```

---

## 6. Calling Wren from C

Look up a module variable (like a class or object), create a reusable call handle for the method signature, populate slot `0` (receiver) and slots `1..N` (arguments), and call `mw_call()`:

```c
if (mw_has_module(vm, "app") && mw_has_variable(vm, "app", "Controller")) {
  MwHandle *h_step = mw_make_call_handle(vm, "step(_,_)");

  mw_ensure_slots(vm, 3);
  mw_get_variable(vm, "app", "Controller", 0); /* receiver */
  mw_set_slot_float(vm, 1, 24.5f);             /* arg 1 */
  mw_set_slot_float(vm, 2, 0.01f);             /* arg 2 */

  if (mw_call(vm, h_step) == MW_RESULT_OK) {
    float out = mw_get_slot_float(vm, 0);      /* return value is in slot 0 */
    (void)out;
  }

  mw_release_handle(vm, h_step);
}
```

Method signature format matches Wren 0.4:
- Getter: `"value"`
- 0-arg method: `"reset()"`
- 2-arg method: `"step(_,_)"`
- Setter: `"speed=(_)"`
- Subscript getter/setter: `"[_]"`, `"[_]=(_)"`

---

## 7. Foreign Classes and Foreign Methods

Foreign classes attach inline C struct payloads directly inside MicroWren heap objects, with deterministic finalization on GC or `mw_vm_free()`.

### Wren Side

```wren
foreign class Counter {
  construct new(init) {}
  foreign add(delta)
  foreign value
  foreign static fail()
}
```

### C Side

```c
typedef struct {
  int32_t value;
} CounterData;

static void counter_allocate(MwVM *vm) {
  int32_t init = mw_get_slot_int(vm, 1); /* Read args BEFORE allocating! */
  CounterData *c = (CounterData *)mw_set_slot_new_foreign(vm, 0, 0, sizeof(CounterData));
  if (c != NULL) {
    c->value = init;
  }
}

static void counter_finalize(void *data, size_t size, void *user_data) {
  (void)data; (void)size; (void)user_data;
  /* Release any OS/hardware resources held by `data` (never call VM alloc APIs here) */
}

static void counter_add(MwVM *vm) {
  CounterData *c = (CounterData *)mw_get_slot_foreign(vm, 0, NULL);
  int32_t delta = mw_get_slot_int(vm, 1);
  c->value += delta;
  mw_set_slot_int(vm, 0, c->value);
}

static void counter_value(MwVM *vm) {
  CounterData *c = (CounterData *)mw_get_slot_foreign(vm, 0, NULL);
  mw_set_slot_int(vm, 0, c->value);
}

static void counter_fail(MwVM *vm) {
  mw_set_slot_string(vm, 0, "hardware fault");
  mw_abort_fiber(vm, 0); /* Aborts current Wren fiber cleanly with slot 0 error */
}

static MwForeignClassMethods bind_class(MwVM *vm, const char *mod, const char *cls) {
  (void)vm; (void)mod;
  MwForeignClassMethods m = { NULL, NULL };
  if (strcmp(cls, "Counter") == 0) {
    m.allocate = counter_allocate;
    m.finalize = counter_finalize;
  }
  return m;
}

static MwForeignMethodFn bind_method(MwVM *vm, const char *mod, const char *cls,
                                     bool is_static, const char *sig) {
  (void)vm; (void)mod;
  if (strcmp(cls, "Counter") == 0) {
    if (!is_static && strcmp(sig, "add(_)") == 0) return counter_add;
    if (!is_static && strcmp(sig, "value") == 0)  return counter_value;
    if (is_static  && strcmp(sig, "fail()") == 0) return counter_fail;
  }
  return NULL;
}
```

---

## 8. Zero-Copy `ByteBuffer`, DMA Views & C-Struct ABI Verification

When `MW_OPT_BYTEBUFFER=1`, C firmware can expose raw memory, DMA ring buffers, or C structs directly to MicroWren with **zero copying**:

### View Flags

| Flag | Behavior |
|---|---|
| `MW_VIEW_RO` | Read-only from Wren (writes abort the fiber). |
| `MW_VIEW_RW` | Readable and writable from Wren. |
| `MW_VIEW_VOLATILE` | Marks hardware/DMA-backed memory. |

### Exposing a C Struct or DMA Buffer to Wren

```c
typedef struct {
  uint32_t seq;
  float    temp_c;
  uint16_t flags;
  uint16_t pad;
} SensorPacket;

MW_CHECK_STRUCT_LAYOUT(sizeof(SensorPacket) == 12u, sensor_packet_12b);

static const MwCStructField k_pkt_fields[] = {
  MW_STRUCT_FIELD(SensorPacket, seq,    MW_ELEM_U32),
  MW_STRUCT_FIELD(SensorPacket, temp_c, MW_ELEM_F32),
  MW_STRUCT_FIELD(SensorPacket, flags,  MW_ELEM_U16)
};

static const MwCStructDesc k_pkt_desc = {
  "SensorPacket",
  (uint16_t)sizeof(SensorPacket),
  4u, /* alignment */
  3u, /* field_count */
  k_pkt_fields
};

/* Verify descriptor layout (also auto-generated by `mwren-cc --emit-c-structs`) */
if (mw_verify_c_struct_desc(&k_pkt_desc)) {
  SensorPacket pkt = { 42u, 23.5f, 0x0007u, 0u };
  mw_set_slot_c_struct_view(vm, 1, &pkt, 1u, &k_pkt_desc, MW_VIEW_RW);
}
```

Other `ByteBuffer` C API functions:
- `mw_set_slot_new_bytebuffer(vm, slot, size)` — allocates a GC-managed `ByteBuffer` and returns its `uint8_t *` pointer.
- `mw_set_slot_bytebuffer_view(vm, slot, data, size, flags)` — creates a zero-copy view over an arbitrary C buffer.
- `mw_get_slot_bytebuffer(vm, slot, &out_size)` / `mw_get_slot_bytebuffer_const(vm, slot, &out_size)` — gets the backing byte pointer.
- `mw_update_bytebuffer_view(vm, handle, new_ptr, new_size)` — re-points an existing view handle (e.g. double-buffered DMA ping-pong swap with 0 allocations!).
- `mw_detach_bytebuffer_view(vm, handle)` — safely detaches a view before freeing/reclaiming C memory so any stale Wren reference cannot cause a use-after-free.

---

## 9. Loading `.mwb` Flash XIP Bytecode

Execute pre-compiled `.mwb` bytecode directly from Flash / `.rodata` (works even when `MW_OPT_COMPILER=0`):

```c
#include "app_mwb.h" /* Generated by `mwren-cc --solidify app_mwb.h --symbol app` */

MwResult res = mw_load_bytecode(vm, app_mwb_bytes, app_mwb_size, MW_LOAD_DEFAULT);
```

Load flags:
- `MW_LOAD_DEFAULT` (`0`) — verify image + CRC32, mount in `rom_images[]`, and execute entry module.
- `MW_LOAD_NO_EXEC` — verify and mount without running the entry function immediately.
- `MW_LOAD_SKIP_CRC` — skip IEEE CRC32 check (use only for trusted/signed internal Flash when boot latency is critical).

Up to `MW_MAX_ROM_IMAGES - 1` user `.mwb` images (default 31) can be mounted simultaneously alongside core ROM Seg 0.
