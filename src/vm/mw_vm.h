#ifndef MW_VM_H
#define MW_VM_H

#include "vm/mw_obj_api.h"
#include "vm/mw_opcodes.h"

/* ===========================================================================
 * Register VM Execution Engine API
 * =========================================================================== */

/* Active execution state helper (MW_OPT_FIBERS=1 -> active Fiber; 0 -> embedded MwVM.exec) */
static inline MwExecState *mw_vm_exec(MwVM *vm) {
#if MW_OPT_FIBERS
  MW_ASSERT(mw_is_ram_obj(vm->fiber));
  return &((MwObjFiber *)mw_as_ram_ptr(vm, vm->fiber))->exec;
#else
  return &vm->exec;
#endif
}

/* Primitive & Fastcall C handler signatures (relocation-proof slot index, NEVER raw MwReg*!) */
typedef bool (*MwPrimitiveFn)(MwVM *vm, uint32_t arg_base, uint8_t arity);
typedef bool (*MwFastcallFn)(MwVM *vm, MwReg *dst, const MwReg *args);

/* Always-fresh register slot accessor for C primitives (safe across compacting GC!) */
static inline MwReg *mw_vm_reg_at(MwVM *vm, uint32_t slot_idx) {
  MwExecState *ex = mw_vm_exec(vm);
  MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, ex->regs);
  return ((MwReg *)mw_raw_data(rb)) + slot_idx;
}

/* Initialize or reset execution state with a root callable (MwObjFn or MwObjClosure) */
bool mw_vm_prepare_call(MwVM *vm, MwValue callee, uint32_t initial_regs, uint32_t initial_frames);

/* Execute the current fiber/exec state until top-level return, error, OOM, or budget limit */
MW_HOT_FUNC MwResult mw_vm_run(MwVM *vm);

/* Convenience helper: prepare & run a compiled MwObjFn/MwObjClosure, returning R[0] */
MwResult mw_vm_exec_fn(MwVM *vm, MwValue callee, MwReg *out_result);

/* Set deterministic instruction budget (0 = unlimited; checked on backward jumps & calls) */
void     mw_vm_set_budget(MwVM *vm, uint32_t max_steps);
uint32_t mw_vm_get_budget_remaining(const MwVM *vm);

/* Register a C primitive or fastcall table on a VM instance (zero mutable globals) */
void mw_vm_set_runtime_tables(MwVM *vm, const MwPrimitiveFn *prims, uint32_t prim_count,
                              const MwFastcallFn *fastcalls, uint32_t fastcall_count);

/* Helper to abort current execution with a runtime error MwValue (returns MW_RESULT_RUNTIME_ERROR) */
MwResult mw_vm_runtime_error(MwVM *vm, MwValue err_val);

/* Invoke a method symbol on receiver in active api_slot_base + 0 with args in 1..arity */
MwResult mw_vm_call_symbol(MwVM *vm, uint16_t sym_id, uint8_t arity);

#endif /* MW_VM_H */
