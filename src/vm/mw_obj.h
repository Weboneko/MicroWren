#ifndef MW_OBJ_H
#define MW_OBJ_H

#include "mw_value.h"

/* ===========================================================================
 * Unified 4-Byte Self-Sizing Object Header
 *
 * Bit layout of uint32_t word:
 *   [ 3..0 ] : MwObjType (4 bits, 16 types)
 *   [   4  ] : MW_HDR_MARK (GC mark bit)
 *   [   5  ] : MW_HDR_GRAY (GC gray / overflow-scan bit)
 *   [ 7..6 ] : flags (2 bits, type-specific sub-tag)
 *   [31..8 ] : aux24 (24 bits, type-specific inline length / count / class_id)
 * =========================================================================== */

typedef enum {
  MW_OBJ_NUM       = 0u,
  MW_OBJ_STRING    = 1u,
  MW_OBJ_RANGE     = 2u,
  MW_OBJ_CLASS     = 3u,
  MW_OBJ_INSTANCE  = 4u,
  MW_OBJ_LIST      = 5u,
  MW_OBJ_MAP       = 6u,
  MW_OBJ_FN        = 7u,
  MW_OBJ_CLOSURE   = 8u,
  MW_OBJ_UPVALUE   = 9u,
  MW_OBJ_FIBER     = 10u,
  MW_OBJ_MODULE    = 11u,
  MW_OBJ_FOREIGN   = 12u,
  MW_OBJ_BYTEBUF   = 13u,
  MW_OBJ_ARRAY     = 14u,
  MW_OBJ_RAW_BYTES = 15u
} MwObjType;

typedef struct {
  uint32_t word;
} MwObjHeader;

MW_STATIC_ASSERT(sizeof(MwObjHeader) == 4u, mw_obj_header_is_4_bytes);

#define MW_HDR_TYPE_MASK  0x0000000Fu
#define MW_HDR_MARK_BIT   0x00000010u
#define MW_HDR_GRAY_BIT   0x00000020u
#define MW_HDR_FLAGS_SHIFT 6u
#define MW_HDR_FLAGS_MASK  0x000000C0u
#define MW_HDR_AUX_SHIFT   8u

static inline uint32_t mw_hdr_make(MwObjType type, uint32_t flags, uint32_t aux24) {
  MW_ASSERT((flags & ~3u) == 0u);
  MW_ASSERT((aux24 & ~0x00FFFFFFu) == 0u);
  return ((uint32_t)type & MW_HDR_TYPE_MASK) |
         ((flags & 3u) << MW_HDR_FLAGS_SHIFT) |
         (aux24 << MW_HDR_AUX_SHIFT);
}

static inline MwObjType mw_hdr_type(MwObjHeader h) {
  return (MwObjType)(h.word & MW_HDR_TYPE_MASK);
}

static inline uint32_t mw_hdr_flags(MwObjHeader h) {
  return (h.word >> MW_HDR_FLAGS_SHIFT) & 3u;
}

static inline uint32_t mw_hdr_aux24(MwObjHeader h) {
  return h.word >> MW_HDR_AUX_SHIFT;
}

static inline bool mw_hdr_is_marked(MwObjHeader h) {
  return (h.word & MW_HDR_MARK_BIT) != 0u;
}

static inline bool mw_hdr_is_gray(MwObjHeader h) {
  return (h.word & MW_HDR_GRAY_BIT) != 0u;
}

/* Type-specific 2-bit flag meanings */
enum {
  /* MW_OBJ_NUM */
  MW_NUM_FLAG_FLOAT  = 0u, /* float (FLOAT64=0) or double (FLOAT64=1) */
  MW_NUM_FLAG_UINT32 = 1u, /* Exact uint32_t in [0x40000000, 0xFFFFFFFF] when FLOAT64=0 */
  MW_NUM_FLAG_INT32  = 2u, /* Exact int32_t outside int31 when FLOAT64=0 */
  MW_NUM_FLAG_ROM    = 3u, /* Immutable ROM Seg 0 float singleton */

  /* MW_OBJ_STRING (bit 0 = ASCII, bit 1 = ROM) */
  MW_STR_FLAG_ASCII  = 1u,
  MW_STR_FLAG_ROM    = 2u,

  /* MW_OBJ_RANGE */
  MW_RANGE_FLAG_INCLUSIVE = 1u,

  /* MW_OBJ_CLASS */
  MW_CLASS_FLAG_FOREIGN = 1u,
  MW_CLASS_FLAG_ROM     = 2u,

  /* MW_OBJ_INSTANCE */
  MW_INST_FLAG_ALL_REFS   = 0u, /* Pure dynamic Wren class: all slots traced, 0 class lookup */
  MW_INST_FLAG_NO_REFS    = 1u, /* Pure POD typed class: GC leaf! */
  MW_INST_FLAG_MIXED_REFS = 2u, /* Mixed ref+raw class: trace via class->ref_bitmap */
  MW_INST_FLAG_STRUCT_REF = 3u, /* Boxed value struct containing >= 1 ref field */

  /* MW_OBJ_LIST */
  MW_LIST_FLAG_UNTYPED          = 0u,
  MW_LIST_FLAG_TYPED_PRIM       = 1u, /* RAW_BYTES backing (GC leaf) */
  MW_LIST_FLAG_TYPED_STRUCT_POD = 2u, /* RAW_BYTES backing (GC leaf) */
  MW_LIST_FLAG_TYPED_STRUCT_REF = 3u, /* MwObjStructArray backing */

  /* MW_OBJ_MAP */
  MW_MAP_FLAG_UNTYPED = 0u,
  MW_MAP_FLAG_TYPED   = 1u,

  /* MW_OBJ_FN */
  MW_FN_FLAG_ROM   = 1u,
  MW_FN_FLAG_TYPED = 2u,

  /* MW_OBJ_UPVALUE (bit 0 = closed, bit 1 = raw unboxed) */
  MW_UV_FLAG_CLOSED = 1u,
  MW_UV_FLAG_RAW    = 2u,

  /* MW_OBJ_FIBER */
  MW_FIBER_STATE_ROOT  = 0u,
  MW_FIBER_STATE_TRY   = 1u,
  MW_FIBER_STATE_OTHER = 2u,

  /* MW_OBJ_BYTEBUF */
  MW_BB_MODE_OWNED    = 0u,
  MW_BB_MODE_VIEW_RW  = 1u,
  MW_BB_MODE_VIEW_RO  = 2u,
  MW_BB_MODE_DETACHED = 3u,

  /* MW_OBJ_ARRAY */
  MW_ARR_KIND_VAL          = 0u, /* MwValue[] (traced by GC) */
  MW_ARR_KIND_MAP_ENTRY    = 1u, /* MwMapEntry[] (traced by GC where key != UNDEFINED) */
  MW_ARR_KIND_CALL_FRAME   = 2u, /* MwCallFrame[] (owned/traced by MwObjFiber) */
  MW_ARR_KIND_METHOD_ENTRY = 3u, /* MwMethodEntry[] (traced by GC for RAM closures) */

  /* MW_OBJ_RAW_BYTES */
  MW_RAW_FLAG_BYTES        = 0u, /* Opaque bytes / POD TypedList backing (GC leaf) */
  MW_RAW_FLAG_STRUCT_POD   = 1u, /* Boxed POD value struct (GC leaf) */
  MW_RAW_FLAG_STRUCT_ARRAY = 2u, /* MwObjStructArray (ref-struct TypedList backing) */
  MW_RAW_FLAG_ROM_INLINE   = 3u  /* Immutable Flash data */
};

/* ===========================================================================
 * Base Object & All 16 Compact Object Struct Definitions
 * =========================================================================== */
typedef struct {
  MwObjHeader hdr;
} MwObj;

/* --- 0: MW_OBJ_NUM (boxed float/double, or lossless int32/uint32 in float32 mode) --- */
typedef struct {
  MwObjHeader hdr;
#if MW_OPT_FLOAT64
  uint8_t payload[8]; /* Alignment-safe via memcpy on Cortex-M0+/RV32 */
#else
  uint8_t payload[4]; /* float32 OR exact int32_t / uint32_t per hdr.flags */
#endif
} MwObjNum;

static inline MwFloat mw_obj_num_get_float(const MwObjNum *n) {
  uint32_t fl = mw_hdr_flags(n->hdr);
#if !MW_OPT_FLOAT64
  if (fl == MW_NUM_FLAG_UINT32) {
    uint32_t u;
    memcpy(&u, n->payload, sizeof(u));
    return (MwFloat)u;
  }
  if (fl == MW_NUM_FLAG_INT32) {
    int32_t s;
    memcpy(&s, n->payload, sizeof(s));
    return (MwFloat)s;
  }
#else
  MW_UNUSED(fl);
#endif
  MwFloat f;
  memcpy(&f, n->payload, sizeof(f));
  return f;
}

static inline void mw_obj_num_set_float(MwObjNum *n, MwFloat f) {
  memcpy(n->payload, &f, sizeof(f));
}

#if !MW_OPT_FLOAT64
static inline uint32_t mw_obj_num_get_u32(const MwObjNum *n) {
  uint32_t u;
  memcpy(&u, n->payload, sizeof(u));
  return u;
}

static inline int32_t mw_obj_num_get_i32(const MwObjNum *n) {
  int32_t s;
  memcpy(&s, n->payload, sizeof(s));
  return s;
}
#endif

/* --- 1: MW_OBJ_STRING (aux24 = byte length <= 16 MiB; flags bit 0 = ASCII) --- */
typedef struct {
  MwObjHeader hdr;
  uint32_t    hash;
  /* Followed by uint8_t bytes[len + 1] (NUL-terminated) */
} MwObjString;

static inline uint32_t mw_str_len(const MwObjString *s) {
  return mw_hdr_aux24(s->hdr);
}

static inline uint8_t *mw_str_bytes_mut(MwObjString *s) {
  return (uint8_t *)(s + 1);
}

static inline const uint8_t *mw_str_bytes(const MwObjString *s) {
  return (const uint8_t *)(s + 1);
}

/* --- 2: MW_OBJ_RANGE (12B in 32b, 24B in 64b) --- */
typedef struct {
  MwObjHeader hdr; /* flags bit 0 = is_inclusive */
  MwValue     from;
  MwValue     to;
} MwObjRange;

/* --- Compact Method & Inline Cache Entries (8 bytes exact on BOTH 32b and 64b!) --- */
typedef enum {
  MW_METHOD_NONE        = 0u,
  MW_METHOD_PRIMITIVE   = 1u, /* payload = index into k_primitives[] */
  MW_METHOD_FN_CALL     = 2u, /* payload = arity */
  MW_METHOD_BLOCK_RAM   = 3u, /* payload = RAM MwValue (32b off) to Closure/Fn */
  MW_METHOD_BLOCK_ROM   = 4u, /* payload = ROM MwValue (32b) to MwObjFn */
  MW_METHOD_CTOR_RAM    = 5u, /* Constructor Fusion (RAM init fn) */
  MW_METHOD_CTOR_ROM    = 6u, /* Constructor Fusion (ROM init fn) */
  MW_METHOD_FOREIGN     = 7u  /* payload = index into vm->foreign_methods[] */
} MwMethodType;

typedef struct {
  uint16_t symbol;  /* Sorted ascending for O(log M) binary search */
  uint8_t  type;    /* MwMethodType */
  uint8_t  arity;   /* Parameter count / flags */
  uint32_t payload; /* Compact 32-bit target (RAM off / ROM val / prim idx) */
} MwMethodEntry;

MW_STATIC_ASSERT(sizeof(MwMethodEntry) == 8u, mw_method_entry_is_8_bytes);

typedef struct {
  uint32_t key;    /* ((uint32_t)class_id << 16) | sym_id; 0 = empty */
  uint32_t target; /* Tagged dispatch target */
} MwMlcEntry;

MW_STATIC_ASSERT(sizeof(MwMlcEntry) == 8u, mw_mlc_entry_is_8_bytes);

/* --- 3: MW_OBJ_CLASS --- */
typedef struct {
  MwObjHeader hdr;            /* aux24 = (num_fields8 << 16) | class_id16 */
  MwValue     metaclass;      /* Class's metaclass */
  MwValue     superclass;     /* Superclass (MW_VAL_NULL for Object) */
  MwValue     name;           /* String */
  MwValue     methods;        /* MW_OBJ_ARRAY(METHOD_ENTRY) or MW_VAL_NULL */
  MwValue     attributes;     /* Map or MW_VAL_NULL */
  MwValue     ref_bitmap_ext; /* MW_OBJ_RAW_BYTES if num_fields > 32, else MW_VAL_NULL */
  uint32_t    ref_bitmap;     /* Inline ref-field bitmask for fields 0..31 */
  uint16_t    method_count;   /* Active sorted method entries */
  uint8_t     field_base;     /* Superclass field count (0 for Object subclasses) */
  uint8_t     inst_flags;     /* Default MwObjInstance hdr.flags (ALL_REFS/NO_REFS/MIXED) */
} MwObjClass;

static inline uint16_t mw_class_id(const MwObjClass *c) {
  return (uint16_t)(mw_hdr_aux24(c->hdr) & 0xFFFFu);
}

static inline uint8_t mw_class_num_fields(const MwObjClass *c) {
  return (uint8_t)((mw_hdr_aux24(c->hdr) >> 16u) & 0xFFu);
}

/* --- 4: MW_OBJ_INSTANCE (aux24 = (num_fields8 << 16) | class_id16) --- */
typedef struct {
  MwObjHeader hdr;
#if MW_VALUE_BITS == 64
  uint32_t    pad_; /* Ensures 8-byte alignment for MwValue fields[] in 64b mode */
#endif
  /* Followed by MwReg fields[num_fields] */
} MwObjInstance;

static inline uint16_t mw_inst_class_id(const MwObjInstance *inst) {
  return (uint16_t)(mw_hdr_aux24(inst->hdr) & 0xFFFFu);
}

static inline uint8_t mw_inst_num_fields(const MwObjInstance *inst) {
  return (uint8_t)((mw_hdr_aux24(inst->hdr) >> 16u) & 0xFFu);
}

static inline MwReg *mw_inst_fields(MwObjInstance *inst) {
  return (MwReg *)(inst + 1);
}

static inline const MwReg *mw_inst_fields_const(const MwObjInstance *inst) {
  return (const MwReg *)(inst + 1);
}

/* --- 5: MW_OBJ_LIST (untyped + typed primitive/struct lists) --- */
typedef struct {
  MwObjHeader hdr;      /* flags: UNTYPED / TYPED_PRIM / TYPED_STRUCT_POD / TYPED_STRUCT_REF */
  MwValue     data;     /* ARRAY(VAL) or RAW_BYTES or MwObjStructArray */
  uint32_t    count;
  uint32_t    capacity; /* Element capacity (0 on detached C view) */
} MwObjList;

/* --- 6: MW_OBJ_MAP (aux24 = capacity_mask = cap - 1; 0 tombstones!) --- */
typedef struct {
  MwValue key;   /* MW_VAL_UNDEFINED = empty slot */
  MwValue value;
} MwMapEntry;

typedef struct {
  MwObjHeader hdr;     /* aux24 = capacity_mask (power-of-2 - 1, or 0 when empty) */
  MwValue     entries; /* MW_OBJ_ARRAY(MAP_ENTRY) or MW_VAL_NULL */
  uint32_t    count;
} MwObjMap;

/* --- 7: MW_OBJ_FN --- */
typedef struct {
  MwObjHeader hdr;             /* flags bit 0 = ROM, bit 1 = TYPED */
  MwValue     module;          /* Owning MwObjModule (or MW_VAL_NULL for ROM templates) */
  MwValue     code;            /* MW_OBJ_RAW_BYTES of uint32_t instructions */
  MwValue     constants;       /* MW_OBJ_ARRAY(VAL) */
  MwValue     debug_name;      /* String or MW_VAL_NULL */
  MwValue     debug_lines;     /* MW_OBJ_RAW_BYTES (RLE) or MW_VAL_NULL */
  uint16_t    entry_unchecked; /* Word offset of unchecked typed entry (0 if untyped) */
  uint16_t    sig_id;          /* Type signature ID (0 if untyped) */
  uint8_t     arity;           /* Declared parameter count */
  uint8_t     num_upvalues;    /* 0..255 */
  uint8_t     num_raw_regs;    /* Inverted partition: [0..num_raw-1] = raw, [num_raw..max-1] = ref */
  uint8_t     max_regs;        /* Total frame register slots */
} MwObjFn;

/* --- 8: MW_OBJ_CLOSURE (aux24 = (owner_class_id16 << 8) | num_upvals8) --- */
typedef struct {
  MwObjHeader hdr;
  MwValue     fn; /* RAM or ROM MwObjFn */
  /* Followed by MwValue upvalues[num_upvals] */
} MwObjClosure;

static inline uint8_t mw_closure_num_upvalues(const MwObjClosure *cl) {
  return (uint8_t)(mw_hdr_aux24(cl->hdr) & 0xFFu);
}

static inline uint16_t mw_closure_owner_class_id(const MwObjClosure *cl) {
  return (uint16_t)((mw_hdr_aux24(cl->hdr) >> 8u) & 0xFFFFu);
}

static inline MwValue *mw_closure_upvalues(MwObjClosure *cl) {
  return (MwValue *)(cl + 1);
}

/* --- 9: MW_OBJ_UPVALUE (zero raw/self-interior pointers!) --- */
typedef struct {
  MwObjHeader hdr;          /* flags: CLOSED(1) | RAW(2); aux24 = slot_idx (or wc8<<16 | slot16) */
  MwValue     val_or_fiber; /* Open: owning Fiber; Closed(ref): MwValue; Closed(raw): word 0 */
  MwValue     next;         /* Open: next open upvalue; Closed(raw, wc>=2): word 1 */
  /* Trailing raw uint32_t words if RAW && wc > (2 * sizeof(MwValue) / 4) */
} MwObjUpvalue;

/* --- 12B/16B Relocation-Safe CallFrame (ZERO raw pointers!) --- */
typedef struct {
  MwValue  callee;         /* MwObjFn (0-closure!) or MwObjClosure */
  uint16_t pc_off;         /* Saved instruction word offset in fn->code */
  uint16_t reg_base;       /* Base index in fiber->regs[] */
  uint16_t owner_class_id; /* Defining class for Flash-XIP CALL_SUPER */
  uint8_t  ret_reg;        /* Caller destination register (0xFF = drop) */
  uint8_t  field_base;     /* Cached superclass field offset */
} MwCallFrame;

#if MW_VALUE_BITS == 32
MW_STATIC_ASSERT(sizeof(MwCallFrame) == 12u, mw_callframe_is_12_bytes_32b);
#else
MW_STATIC_ASSERT(sizeof(MwCallFrame) == 16u, mw_callframe_is_16_bytes_64b);
#endif

/* --- 10: MW_OBJ_FIBER / Unified MwExecState --- */
typedef struct {
  MwValue  regs;          /* MW_OBJ_ARRAY(VAL) storing MwReg[] */
  MwValue  frames;        /* MW_OBJ_ARRAY(CALL_FRAME) storing MwCallFrame[] */
  MwValue  open_upvalues; /* Head of open MwObjUpvalue list (or MW_VAL_NULL) */
  MwValue  error;         /* Runtime error MwValue (or MW_VAL_NULL) */
  uint32_t reg_top;       /* High-water active register count */
  uint16_t frame_count;   /* Active call frame count */
  uint16_t api_slot_base; /* C API slot base index (zero interior pointer!) */
} MwExecState;

typedef struct {
  MwObjHeader hdr;    /* flags = FiberState (ROOT/TRY/OTHER) */
  MwValue     caller; /* Caller MwObjFiber or MW_VAL_NULL */
  MwExecState exec;
} MwObjFiber;

/* --- 11: MW_OBJ_MODULE --- */
typedef struct {
  MwObjHeader hdr;
  MwValue     name;      /* String */
  MwValue     variables; /* MW_OBJ_ARRAY(VAL) */
  MwValue     var_names; /* MW_OBJ_ARRAY(VAL) of String */
  uint32_t    var_count;
} MwObjModule;

/* --- 12: MW_OBJ_FOREIGN (aux24 = class_id16; explicit byte size for self-sizing GC) --- */
typedef struct {
  MwObjHeader hdr;
  uint32_t    size; /* Payload byte length */
  /* Followed by uint8_t data[size] */
} MwObjForeign;

static inline uint16_t mw_foreign_class_id(const MwObjForeign *f) {
  return (uint16_t)(mw_hdr_aux24(f->hdr) & 0xFFFFu);
}

static inline uint8_t *mw_foreign_data(MwObjForeign *f) {
  return (uint8_t *)(f + 1);
}

/* --- 13: MW_OBJ_BYTEBUF (flags = MwByteBufMode: OWNED/VIEW_RW/VIEW_RO/DETACHED) --- */
typedef struct {
  MwObjHeader hdr;
  MwValue     backing; /* Owned MW_OBJ_RAW_BYTES (or MW_VAL_NULL for external view) */
  uint8_t    *ext_ptr; /* External C/DMA pointer (NULL when OWNED or DETACHED) */
  uint32_t    offset;  /* Byte offset into backing (zero-copy slice) */
  uint32_t    length;  /* Byte length (0 when DETACHED) */
} MwObjByteBuf;

/* --- 14: MW_OBJ_ARRAY (flags = MwArrKind; aux24 = element capacity) --- */
typedef struct {
  MwObjHeader hdr;
#if MW_VALUE_BITS == 64
  uint32_t    pad_; /* 8B alignment for MwValue / MwMapEntry / MwCallFrame elements */
#endif
  /* Followed by elements[capacity] */
} MwObjArray;

static inline uint32_t mw_arr_cap(const MwObjArray *a) {
  return mw_hdr_aux24(a->hdr);
}

static inline MwValue *mw_arr_vals(MwObjArray *a) {
  return (MwValue *)(a + 1);
}

static inline MwReg *mw_arr_regs(MwObjArray *a) {
  return (MwReg *)(a + 1);
}

static inline MwMapEntry *mw_arr_map_entries(MwObjArray *a) {
  return (MwMapEntry *)(a + 1);
}

static inline MwCallFrame *mw_arr_frames(MwObjArray *a) {
  return (MwCallFrame *)(a + 1);
}

static inline MwMethodEntry *mw_arr_methods(MwObjArray *a) {
  return (MwMethodEntry *)(a + 1);
}

/* --- 15: MW_OBJ_RAW_BYTES (flags = BYTES / STRUCT_POD / STRUCT_ARRAY / ROM_INLINE) --- */
typedef struct {
  MwObjHeader hdr; /* BYTES: aux24 = byte_len; STRUCT_POD: aux24 = (cid16 << 8) | words8 */
#if MW_VALUE_BITS == 64
  uint32_t    pad_; /* Ensures 8-byte alignment for MwReg / pointer payloads in 64-bit mode */
#endif
  /* Followed by uint8_t data[] */
} MwObjRawBytes;

static inline uint8_t *mw_raw_data(MwObjRawBytes *r) {
  return (uint8_t *)(r + 1);
}

static inline const uint8_t *mw_raw_data_const(const MwObjRawBytes *r) {
  return (const uint8_t *)(r + 1);
}

/* MW_OBJ_RAW_BYTES with flags == MW_RAW_FLAG_STRUCT_ARRAY */
typedef struct {
  MwObjHeader hdr;        /* aux24 = capacity_elems */
  uint16_t    class_id;   /* Struct descriptor ID */
  uint8_t     elem_slots; /* MwReg slots per struct element */
  uint8_t     pad_;
  uint32_t    len;        /* Active element count */
#if MW_VALUE_BITS == 64
  uint32_t    pad64_;
#endif
  /* Followed by MwReg slots[capacity_elems * elem_slots] */
} MwObjStructArray;

static inline MwReg *mw_struct_arr_slots(MwObjStructArray *sa) {
  return (MwReg *)(sa + 1);
}

/* ===========================================================================
 * Self-Sizing Object Function (strictly from the object's own header/fields)
 * Guarantees linear heap walks during Compressor GC Pass 2, 3, and 4.
 * =========================================================================== */
static inline uint32_t mw_obj_size(const MwObj *obj) {
  MwObjHeader h = obj->hdr;
  uint32_t aux = mw_hdr_aux24(h);
  uint32_t fl = mw_hdr_flags(h);
  uint32_t raw_size = 0u;

  switch (mw_hdr_type(h)) {
    case MW_OBJ_NUM:
      raw_size = (uint32_t)sizeof(MwObjNum);
      break;
    case MW_OBJ_STRING:
      raw_size = (uint32_t)sizeof(MwObjString) + aux + 1u;
      break;
    case MW_OBJ_RANGE:
      raw_size = (uint32_t)sizeof(MwObjRange);
      break;
    case MW_OBJ_CLASS:
      raw_size = (uint32_t)sizeof(MwObjClass);
      break;
    case MW_OBJ_INSTANCE: {
      uint32_t nfields = (aux >> 16u) & 0xFFu;
      raw_size = (uint32_t)sizeof(MwObjInstance) + nfields * (uint32_t)sizeof(MwReg);
      break;
    }
    case MW_OBJ_LIST:
      raw_size = (uint32_t)sizeof(MwObjList);
      break;
    case MW_OBJ_MAP:
      raw_size = (uint32_t)sizeof(MwObjMap);
      break;
    case MW_OBJ_FN:
      raw_size = (uint32_t)sizeof(MwObjFn);
      break;
    case MW_OBJ_CLOSURE: {
      uint32_t nup = aux & 0xFFu;
      raw_size = (uint32_t)sizeof(MwObjClosure) + nup * (uint32_t)sizeof(MwValue);
      break;
    }
    case MW_OBJ_UPVALUE: {
      raw_size = (uint32_t)sizeof(MwObjUpvalue);
      if ((fl & MW_UV_FLAG_RAW) != 0u) {
        uint32_t wc = (aux >> 16u) & 0xFFu;
        uint32_t inline_wc = (2u * (uint32_t)sizeof(MwValue)) / 4u;
        if (wc > inline_wc) {
          raw_size += (wc - inline_wc) * 4u;
        }
      }
      break;
    }
    case MW_OBJ_FIBER:
      raw_size = (uint32_t)sizeof(MwObjFiber);
      break;
    case MW_OBJ_MODULE:
      raw_size = (uint32_t)sizeof(MwObjModule);
      break;
    case MW_OBJ_FOREIGN: {
      const MwObjForeign *f = (const MwObjForeign *)obj;
      raw_size = (uint32_t)sizeof(MwObjForeign) + f->size;
      break;
    }
    case MW_OBJ_BYTEBUF:
      raw_size = (uint32_t)sizeof(MwObjByteBuf);
      break;
    case MW_OBJ_ARRAY: {
      uint32_t elem_sz = 0u;
      switch (fl) {
        case MW_ARR_KIND_VAL:          elem_sz = (uint32_t)sizeof(MwValue); break;
        case MW_ARR_KIND_MAP_ENTRY:    elem_sz = (uint32_t)sizeof(MwMapEntry); break;
        case MW_ARR_KIND_CALL_FRAME:   elem_sz = (uint32_t)sizeof(MwCallFrame); break;
        case MW_ARR_KIND_METHOD_ENTRY: elem_sz = (uint32_t)sizeof(MwMethodEntry); break;
        default: MW_UNREACHABLE();
      }
      raw_size = (uint32_t)sizeof(MwObjArray) + aux * elem_sz;
      break;
    }
    case MW_OBJ_RAW_BYTES:
      if (fl == MW_RAW_FLAG_STRUCT_POD) {
        uint32_t words = aux & 0xFFu;
        raw_size = (uint32_t)sizeof(MwObjRawBytes) + words * 4u;
      } else if (fl == MW_RAW_FLAG_STRUCT_ARRAY) {
        const MwObjStructArray *sa = (const MwObjStructArray *)obj;
        raw_size = (uint32_t)sizeof(MwObjStructArray) +
                   aux * (uint32_t)sa->elem_slots * (uint32_t)sizeof(MwReg);
      } else {
        raw_size = (uint32_t)sizeof(MwObjRawBytes) + aux;
      }
      break;
    default:
      MW_UNREACHABLE();
  }

  return mw_align_heap(raw_size);
}

#endif /* MW_OBJ_H */
