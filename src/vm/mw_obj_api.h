#ifndef MW_OBJ_API_H
#define MW_OBJ_API_H

#include "mem/mw_mem.h"

/* ===========================================================================
 * Internal Object, Value, Collection & Class Dispatch Runtime API
 * All allocating functions are 100% moving-GC safe and return false on OOM.
 * =========================================================================== */

typedef struct {
  const uint8_t *ptr;
  uint32_t       len;
} MwStrSlice;

/* --- Canonical Numbers (32-bit int31 + lossless int32/uint32 + float32/64 & 64-bit NaN-box) --- */
bool     mw_is_num(const MwVM *vm, MwValue v);
MwFloat  mw_as_num(const MwVM *vm, MwValue v);
uint32_t mw_num_to_u32(const MwVM *vm, MwValue v);
int32_t  mw_num_to_i32(const MwVM *vm, MwValue v);
bool     mw_make_num(MwVM *vm, MwFloat d, MwValue *out);
bool     mw_make_i32(MwVM *vm, int32_t i, MwValue *out);
bool     mw_make_u32(MwVM *vm, uint32_t u, MwValue *out);

/* --- Canonical Strings (inline 0..3B + SWAR Murmur3-32 + MW_STR_ASCII_BIT) --- */
bool       mw_is_string(const MwVM *vm, MwValue v);
MwStrSlice mw_str_view(const MwVM *vm, MwValue v, uint8_t scratch[4]);
bool       mw_make_string(MwVM *vm, const uint8_t *bytes, size_t len, MwValue *out);
bool       mw_make_cstring(MwVM *vm, const char *cstr, MwValue *out);

/* --- Canonical Equality & Hashing (Wren 0.4 + -0.0/NaN/Struct consistency) --- */
bool     mw_values_equal(const MwVM *vm, MwValue a, MwValue b);
uint32_t mw_hash_value(const MwVM *vm, MwValue v);
bool     mw_map_is_valid_key(const MwVM *vm, MwValue v);
uint16_t mw_val_class_id(const MwVM *vm, MwValue v);

/* --- Core Containers & Objects --- */
bool mw_new_range(MwVM *vm, MwValue from, MwValue to, bool is_inclusive, MwValue *out);

bool mw_new_list(MwVM *vm, uint32_t initial_cap, MwValue *out);
bool mw_list_add(MwVM *vm, MwValue list_val, MwValue item);
bool mw_list_get(MwVM *vm, MwValue list_val, int32_t index, MwValue *out);
bool mw_list_set(MwVM *vm, MwValue list_val, int32_t index, MwValue item);
bool mw_list_insert(MwVM *vm, MwValue list_val, int32_t index, MwValue item);
bool mw_list_remove_at(MwVM *vm, MwValue list_val, int32_t index, MwValue *out_removed);

/* Typed homogeneous primitive lists (MW_LIST_FLAG_TYPED_PRIM -> 0 GC element scan!) */
bool mw_new_typed_list(MwVM *vm, uint8_t elem_shift, uint8_t prim_kind, uint32_t initial_cap,
                       MwValue *out);
bool mw_tlist_add_u32(MwVM *vm, MwValue list_val, uint32_t raw_word);
bool mw_tlist_get_u32(const MwVM *vm, MwValue list_val, int32_t index, uint32_t *out_word);
bool mw_tlist_set_u32(MwVM *vm, MwValue list_val, int32_t index, uint32_t raw_word);

/* Zero-tombstone power-of-2 Map with backward-shift deletion */
bool mw_new_map(MwVM *vm, uint32_t initial_cap, MwValue *out);
bool mw_map_get(const MwVM *vm, MwValue map_val, MwValue key, MwValue *out, bool *out_found);
bool mw_map_set(MwVM *vm, MwValue map_val, MwValue key, MwValue value);
bool mw_map_remove(MwVM *vm, MwValue map_val, MwValue key, MwValue *out_removed, bool *out_found);

/* Classes, Sorted Method Tables, MLC & Instances */
bool mw_class_table_ensure(MwVM *vm, uint16_t min_cap);
bool mw_new_class(MwVM *vm, MwValue name, MwValue superclass, uint8_t num_fields,
                  uint32_t own_ref_bitmap, bool is_foreign, uint16_t *out_cid, MwValue *out);
bool mw_class_bind_method(MwVM *vm, MwValue cls_val, MwMethodEntry entry);
bool mw_class_lookup_method(MwVM *vm, uint16_t class_id, uint16_t sym_id, MwMethodEntry *out);
bool mw_new_instance(MwVM *vm, uint16_t class_id, MwValue *out);

/* Functions, Closures, Upvalues, Fibers, Modules, Foreign, ByteBuffer */
bool mw_new_fn(MwVM *vm, MwValue module, const uint32_t *code, uint32_t code_words,
               const MwValue *consts, uint32_t const_count, uint8_t arity, uint8_t num_upvalues,
               uint8_t num_raw_regs, uint8_t max_regs, MwValue *out);
bool mw_new_closure(MwVM *vm, MwValue fn_val, uint16_t owner_class_id, MwValue *out);
bool mw_new_upvalue(MwVM *vm, MwValue fiber_val, uint32_t slot_idx, bool is_raw,
                    uint8_t raw_words, MwValue *out);
bool mw_new_fiber(MwVM *vm, MwValue callee, uint32_t initial_regs, uint32_t initial_frames,
                  MwValue *out);
bool mw_new_module(MwVM *vm, MwValue name, MwValue *out);
bool mw_new_foreign(MwVM *vm, uint16_t class_id, uint32_t data_size, MwValue *out);
bool mw_new_bytebuf(MwVM *vm, uint32_t byte_len, MwValue *out);

/* Global Method Symbol Interning */
bool mw_intern_symbol(MwVM *vm, const uint8_t *name, size_t len, uint16_t *out_sym);

#endif /* MW_OBJ_API_H */
