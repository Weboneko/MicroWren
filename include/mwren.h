#ifndef MWREN_H
#define MWREN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mwren_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MW_VERSION_MAJOR  0
#define MW_VERSION_MINOR  1
#define MW_VERSION_PATCH  0
#define MW_VERSION_NUMBER ((MW_VERSION_MAJOR * 1000000) + (MW_VERSION_MINOR * 1000) + MW_VERSION_PATCH)
#define MW_VERSION_STRING "0.1.0"

/* Portable C99 static_assert for C-struct ABI layout checks */
#define MW_API_SA_CAT_(a, b) a##b
#define MW_API_SA_CAT(a, b)  MW_API_SA_CAT_(a, b)
#define MW_CHECK_STRUCT_LAYOUT(cond, id) \
  typedef char MW_API_SA_CAT(mw_abi_check_##id##_, __LINE__)[(cond) ? 1 : -1]

typedef struct MwVM MwVM;
typedef struct MwHandle MwHandle;

/* Pluggable allocator callback (optional when using static fixed-arena init). */
typedef void *(*MwReallocFn)(void *memory, size_t new_size, void *user_data);

/* Length-aware output callback for System.print / write. */
typedef void (*MwWriteFn)(MwVM *vm, const char *text, size_t length);

/* Freestanding clock callback (seconds) for System.clock. */
typedef double (*MwClockFn)(void *user_data);

/* Freestanding entropy seed callback for Random.new(). */
typedef uint32_t (*MwRandomSeedFn)(void *user_data);

/* Preemption tick callback: return false to abort with MW_RESULT_INSTRUCTION_LIMIT. */
typedef bool (*MwTickFn)(MwVM *vm);

/* Optional module source loader for `import "module"`. Return NULL if not found. */
typedef const char *(*MwLoadModuleFn)(MwVM *vm, const char *importer, const char *name,
                                      size_t *out_len);
typedef void (*MwLoadModuleCompleteFn)(MwVM *vm, const char *name, const char *source);

/* Foreign C method and foreign class lifecycle callbacks (Wren 0.4 compatible). */
typedef void (*MwForeignMethodFn)(MwVM *vm);
typedef void (*MwForeignFinalizerFn)(void *data, size_t size, void *user_data);

typedef struct {
  MwForeignMethodFn    allocate;
  MwForeignFinalizerFn finalize;
} MwForeignClassMethods;

typedef MwForeignMethodFn (*MwBindForeignMethodFn)(
    MwVM *vm, const char *module, const char *class_name, bool is_static,
    const char *signature);
typedef MwForeignClassMethods (*MwBindForeignClassFn)(
    MwVM *vm, const char *module, const char *class_name);

typedef enum {
  MW_ERROR_COMPILE,
  MW_ERROR_RUNTIME,
  MW_ERROR_STACK_TRACE,
  MW_ERROR_OUT_OF_MEMORY
} MwErrorType;

typedef void (*MwErrorFn)(MwVM *vm, MwErrorType type, const char *module, int line,
                          const char *message);

typedef enum {
  MW_RESULT_OK = 0,
  MW_RESULT_COMPILE_ERROR,
  MW_RESULT_RUNTIME_ERROR,
  MW_RESULT_OUT_OF_MEMORY,
  MW_RESULT_INVALID_BYTECODE,
  MW_RESULT_INSTRUCTION_LIMIT
} MwResult;

typedef enum {
  MW_TYPE_BOOL = 0,
  MW_TYPE_NUM,
  MW_TYPE_FOREIGN,
  MW_TYPE_LIST,
  MW_TYPE_MAP,
  MW_TYPE_NULL,
  MW_TYPE_STRING,
  MW_TYPE_BYTEBUFFER,
  MW_TYPE_UNKNOWN
} MwType;

/* Element types for zero-copy C-struct & DMA TypedList views */
typedef enum {
  MW_ELEM_U8 = 0,
  MW_ELEM_I8,
  MW_ELEM_U16,
  MW_ELEM_I16,
  MW_ELEM_U32,
  MW_ELEM_I32,
  MW_ELEM_F32,
  MW_ELEM_F64,
  MW_ELEM_BOOL,
  MW_ELEM_STRUCT
} MwElemType;

/* Zero-copy view flags */
#define MW_VIEW_RO       (1u << 0)
#define MW_VIEW_RW       (1u << 1)
#define MW_VIEW_VOLATILE (1u << 2)

/* .mwb load flags */
#define MW_LOAD_DEFAULT  0u
#define MW_LOAD_NO_EXEC  (1u << 0)
#define MW_LOAD_SKIP_CRC (1u << 1)

/* Foreign C-struct field descriptor for ABI verification */
typedef struct {
  const char *name;
  uint16_t    byte_offset;
  uint8_t     elem_type;
  uint8_t     pad;
} MwCStructField;

typedef struct {
  const char           *name;
  uint16_t              byte_size;
  uint8_t               align;
  uint8_t               field_count;
  const MwCStructField *fields;
} MwCStructDesc;

#define MW_STRUCT_FIELD(CType, field, mw_elem_type) \
  { #field, (uint16_t)offsetof(CType, field), (uint8_t)(mw_elem_type), 0u }

typedef struct {
  uint32_t arena_bytes;
  uint32_t heap_capacity;
  uint32_t heap_used;
  uint32_t heap_peak;
  uint32_t gc_count;
  uint32_t gc_bytes_reclaimed;
} MwVmStats;

typedef struct {
  /* Optional dynamic realloc callback (ignored when using mw_vm_init_static). */
  MwReallocFn    realloc_fn;
  MwWriteFn      write_fn;
  MwErrorFn      error_fn;
  MwClockFn              clock_fn;
  MwRandomSeedFn         random_seed_fn;
  MwTickFn               tick_fn;
  MwLoadModuleFn         load_module_fn;
  MwLoadModuleCompleteFn load_module_complete_fn;
  MwBindForeignMethodFn  bind_foreign_method_fn;
  MwBindForeignClassFn   bind_foreign_class_fn;

  /* Initial / fixed heap arena size in bytes (for dynamic mw_vm_new mode). */
  size_t         initial_heap_size;
  size_t         max_heap_size;

  /* Non-moving foreign handle pool capacity (default 32 when 0). */
  uint16_t       max_handles;
  uint16_t       tick_interval;

  /* Opaque pointer stored on the VM and passed to callbacks. */
  void          *user_data;
} MwConfig;

/* --- Version & Configuration --- */
int         mw_version_number(void);
const char *mw_version_string(void);
void        mw_config_init(MwConfig *config);

/* --- VM Lifecycle (Zero-Malloc Static Arena or Dynamic Allocator) --- */
size_t mw_vm_min_arena_size(uint16_t max_handles, size_t min_heap_bytes);
MwVM  *mw_vm_init_static(void *arena, size_t arena_size, const MwConfig *config);
MwVM  *mw_vm_new(const MwConfig *config);
void   mw_vm_free(MwVM *vm);
void   mw_collect_garbage(MwVM *vm);
void   mw_vm_get_stats(const MwVM *vm, MwVmStats *out_stats);

/* --- User Data & Real-Time Instruction Budget --- */
void    *mw_get_user_data(const MwVM *vm);
void     mw_set_user_data(MwVM *vm, void *user_data);
void     mw_set_instruction_limit(MwVM *vm, uint32_t max_instructions);
uint32_t mw_get_instructions_remaining(const MwVM *vm);

/* --- Slot API (Compacting-GC Safe; borrowed pointers valid until next VM alloc) --- */
bool           mw_ensure_slots(MwVM *vm, int num_slots);
int            mw_get_slot_count(const MwVM *vm);
MwType         mw_get_slot_type(const MwVM *vm, int slot);

bool           mw_get_slot_bool(const MwVM *vm, int slot);
int32_t        mw_get_slot_int(const MwVM *vm, int slot);
uint32_t       mw_get_slot_u32(const MwVM *vm, int slot);
float          mw_get_slot_float(const MwVM *vm, int slot);
double         mw_get_slot_double(const MwVM *vm, int slot);
const char    *mw_get_slot_bytes(const MwVM *vm, int slot, size_t *out_len);

void           mw_set_slot_null(MwVM *vm, int slot);
void           mw_set_slot_bool(MwVM *vm, int slot, bool value);
bool           mw_set_slot_int(MwVM *vm, int slot, int32_t value);
bool           mw_set_slot_u32(MwVM *vm, int slot, uint32_t value);
bool           mw_set_slot_float(MwVM *vm, int slot, float value);
bool           mw_set_slot_double(MwVM *vm, int slot, double value);
bool           mw_set_slot_string(MwVM *vm, int slot, const char *text);
bool           mw_set_slot_bytes(MwVM *vm, int slot, const uint8_t *bytes, size_t len);
bool           mw_set_slot_new_list(MwVM *vm, int slot);
bool           mw_set_slot_new_map(MwVM *vm, int slot);
void          *mw_set_slot_new_foreign(MwVM *vm, int slot, int class_slot, size_t size);
void          *mw_get_slot_foreign(const MwVM *vm, int slot, size_t *out_size);

/* --- List & Map Slot Accessors --- */
int            mw_get_list_count(const MwVM *vm, int slot);
bool           mw_get_list_element(MwVM *vm, int list_slot, int index, int element_slot);
bool           mw_set_list_element(MwVM *vm, int list_slot, int index, int element_slot);
bool           mw_insert_in_list(MwVM *vm, int list_slot, int index, int element_slot);
int            mw_get_map_count(const MwVM *vm, int slot);
bool           mw_get_map_contains_key(const MwVM *vm, int map_slot, int key_slot);
bool           mw_get_map_value(MwVM *vm, int map_slot, int key_slot, int value_slot);
bool           mw_set_map_value(MwVM *vm, int map_slot, int key_slot, int value_slot);
bool           mw_remove_map_value(MwVM *vm, int map_slot, int key_slot, int removed_slot);

/* --- Module Inspection, Host-to-Wren Calls & Fiber Abort --- */
bool           mw_has_module(const MwVM *vm, const char *module);
bool           mw_has_variable(const MwVM *vm, const char *module, const char *name);
bool           mw_get_variable(MwVM *vm, const char *module, const char *name, int slot);
MwHandle      *mw_make_call_handle(MwVM *vm, const char *signature);
MwResult       mw_call(MwVM *vm, MwHandle *method);
void           mw_abort_fiber(MwVM *vm, int slot);

/* --- Zero-Copy ByteBuffer, C-Struct ABI & DMA View API --- */
bool           mw_verify_c_struct_desc(const MwCStructDesc *desc);
#if MW_OPT_BYTEBUFFER
uint8_t       *mw_set_slot_new_bytebuffer(MwVM *vm, int slot, size_t size);
bool           mw_set_slot_bytebuffer_view(MwVM *vm, int slot, void *data, size_t size,
                                           uint32_t flags);
bool           mw_set_slot_c_struct_view(MwVM *vm, int slot, void *data, size_t count,
                                         const MwCStructDesc *desc, uint32_t flags);
uint8_t       *mw_get_slot_bytebuffer(const MwVM *vm, int slot, size_t *out_size);
const uint8_t *mw_get_slot_bytebuffer_const(const MwVM *vm, int slot, size_t *out_size);
bool           mw_update_bytebuffer_view(MwVM *vm, MwHandle *handle, void *new_ptr,
                                         size_t new_size);
void           mw_detach_bytebuffer_view(MwVM *vm, MwHandle *handle);
#endif

/* --- Non-Moving GC Handles --- */
MwHandle *mw_get_slot_handle(MwVM *vm, int slot);
void      mw_set_slot_handle(MwVM *vm, int slot, const MwHandle *handle);
void      mw_release_handle(MwVM *vm, MwHandle *handle);

/* --- Compiler / Source Execution (when MW_OPT_COMPILER == 1) --- */
#if MW_OPT_COMPILER
MwResult mw_interpret(MwVM *vm, const char *module, const char *source, size_t length);
#endif

/* --- Flash XIP .mwb Bytecode Loader --- */
MwResult mw_load_bytecode(MwVM *vm, const uint8_t *mwb_data, size_t mwb_len, uint32_t load_flags);

#ifdef __cplusplus
}
#endif

#endif /* MWREN_H */
