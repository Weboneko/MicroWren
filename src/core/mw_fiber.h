#ifndef MW_FIBER_H
#define MW_FIBER_H

#include "vm/mw_vm.h"

/* ===========================================================================
 * Wren 0.4 Fiber Coroutine Primitives & VM Lifecycle Hooks
 *
 * 100% moving-GC-safe, zero-allocation fiber switches, zero mutable globals.
 * Suspended fibers record their pending return register index in
 * MwObjFiber->hdr.aux24 (preserved across Compressor GC).
 * =========================================================================== */

#if MW_OPT_FIBERS

#define MW_FIBER_PRIM_COUNT 15u

/* Static methods on Fiber */
bool mw_fiber_prim_new(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_current(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_abort(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_suspend(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_yield0(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_yield1(MwVM *vm, uint32_t ab, uint8_t arity);

/* Instance methods on Fiber */
bool mw_fiber_prim_call0(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_call1(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_try0(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_try1(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_transfer0(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_transfer1(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_transfer_error(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_error(MwVM *vm, uint32_t ab, uint8_t arity);
bool mw_fiber_prim_is_done(MwVM *vm, uint32_t ab, uint8_t arity);

/* Ordered primitive table entries matching mw_fiber_bind_all(vm, prim_base) */
#define MW_FIBER_PRIM_TABLE_ENTRIES \
  mw_fiber_prim_new,                \
  mw_fiber_prim_current,            \
  mw_fiber_prim_abort,              \
  mw_fiber_prim_suspend,            \
  mw_fiber_prim_yield0,             \
  mw_fiber_prim_yield1,             \
  mw_fiber_prim_call0,              \
  mw_fiber_prim_call1,              \
  mw_fiber_prim_try0,               \
  mw_fiber_prim_try1,               \
  mw_fiber_prim_transfer0,          \
  mw_fiber_prim_transfer1,          \
  mw_fiber_prim_transfer_error,     \
  mw_fiber_prim_error,              \
  mw_fiber_prim_is_done

/* Bind all 15 Wren 0.4 Fiber static & instance methods on MW_CLS_FIBER.
 * `prim_base` is the starting index of MW_FIBER_PRIM_TABLE_ENTRIES in vm->prim_table.
 * Returns false only on OOM. */
bool mw_fiber_bind_all(MwVM *vm, uint32_t prim_base);

/* Called by mw_slow_return when the active fiber finishes (ex->frame_count == 0).
 * If the fiber has a caller, switches vm->fiber to the caller, delivers ret_val into
 * the caller's pending return slot, syncs active_module, and returns true.
 * Returns false if no caller exists (VM should finish execution normally). */
bool mw_fiber_handle_return(MwVM *vm, MwValue ret_val);

/* Called by mw_vm_runtime_error for non-OOM runtime errors.
 * Walks the caller chain setting exec.error on every aborted fiber; if a fiber in
 * MW_FIBER_STATE_TRY with a valid caller is found, delivers the error to that caller,
 * switches vm->fiber to it, syncs active_module, and returns true (error caught!).
 * Returns false if uncaught (VM should abort with MW_RESULT_RUNTIME_ERROR). */
bool mw_fiber_handle_error(MwVM *vm, MwValue err_val);

#else /* !MW_OPT_FIBERS */

#define MW_FIBER_PRIM_COUNT 0u

static inline bool mw_fiber_bind_all(MwVM *vm, uint32_t prim_base) {
  MW_UNUSED(vm);
  MW_UNUSED(prim_base);
  return true;
}

static inline bool mw_fiber_handle_return(MwVM *vm, MwValue ret_val) {
  MW_UNUSED(vm);
  MW_UNUSED(ret_val);
  return false;
}

static inline bool mw_fiber_handle_error(MwVM *vm, MwValue err_val) {
  MW_UNUSED(vm);
  MW_UNUSED(err_val);
  return false;
}

#endif /* MW_OPT_FIBERS */

#endif /* MW_FIBER_H */
