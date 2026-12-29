/* LazyDBT reference interpreter — standalone API.
 *
 * The interpreter is the correctness oracle for the translator and the
 * on-device interpreter baseline. It is a straightforward
 * fetch-decode-execute switch-dispatch interpreter (no pre-decode, no
 * caching): clarity and precise traps over speed, but written as a
 * competent interpreter, not a deliberately slow one.
 *
 * Two entry surfaces:
 *  1. Standalone (this header): interp_ctx owns a dbt_state plus guest
 *     memory parameters. Tests and benchmarks use this; it needs no
 *     translator core.
 *  2. dbt_interp_step/dbt_interp_run from dbt.h: thin adapter over a
 *     dbt_ctx. The adapter needs the embedder config (guest memory
 *     window) back from the core, so the core must expose:
 *         const dbt_config *dbt_get_config(dbt_ctx *ctx);
 *     The adapter references it as a weak symbol: if the core does not
 *     provide it, dbt_interp_step traps DBT_TRAP_UNIMPLEMENTED with
 *     pc/insn set (documented, never silently wrong) and the standalone
 *     API remains fully functional.
 *
 * Trap precision contract (both surfaces):
 *  - state.pc = address of the trapping instruction for SVC/BRK/HLT,
 *    DBT_TRAP_UNIMPLEMENTED, DBT_TRAP_SYSTEM and DBT_TRAP_MEM_FAULT.
 *    The embedder decides whether/how to advance pc and resume.
 *  - state.trap_kind / state.trap_insn are set on every trap;
 *    state.fault_addr is set on DBT_TRAP_MEM_FAULT.
 *  - No guest instruction is half-executed visibly: bounds are checked
 *    before any memory access, writeback addressing applies only after
 *    the access succeeds, and a faulting load leaves its destination
 *    register unchanged.
 *  - DBT_TRAP_BUDGET: pc = next instruction to execute (precise).
 *  - DBT_TRAP_EXIT is never produced by the interpreter (exit PCs are a
 *    translator/embedder concept); exit via SVC/BRK instead.
 *  - Budget 0 means run until trap (mirrors dbt_run).
 */
#ifndef LAZYDBT_INTERP_H
#define LAZYDBT_INTERP_H

#include "dbt.h"
#include "dbt_sys.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct interp_ctx {
    dbt_state st;          /* guest architectural state */
    uint8_t *mem;          /* host pointer to guest RAM */
    uint64_t base;         /* guest VA of mem[0] */
    uint64_t size;         /* guest RAM size in bytes */
    bool wrap_mask;        /* opt-in: mask offsets instead of faulting
                              (only if size is a power of two) */
    uint64_t insns_executed; /* total guest insns executed (stats) */
    /* Exclusive monitor (single-threaded guest: exact). */
    uint64_t tpidr_el0;    /* modelled system registers beyond dbt_state */
    uint64_t tpidrro_el0;
    bool excl_valid;
    uint64_t excl_addr;
    unsigned excl_size;
    /* System mode (Phase 4): when set, mem/fetch/sys-insn semantics
     * come from dbt_sys.c (walker, exception entry, sysregs, PSCI)
     * and guest exceptions are taken internally — interp_step returns
     * DBT_TRAP_NONE with st.pc at the vector. Embedder traps are
     * WFI/HLT/SMC/SYS_OFF/SYS_RESET/BUDGET only. mem/base/size are
     * unused (bus callbacks own memory). */
    bool system_mode;
    const dbt_sys_callbacks *sys_cb;
    bool excl_lock_held;  /* Phase 5: shared-monitor lock recursion guard */
    unsigned mem_align;   /* per-access alignment for SCTLR.A checks */
    bool mem_unpriv;      /* LDTR/STTR: EL0 permission view */
    unsigned irq_poll_ctr;
} interp_ctx;

/* Zero state, bind memory window. Caller then sets st.pc / st.sp / regs. */
void interp_init(interp_ctx *c, uint8_t *mem, uint64_t base, uint64_t size);

/* System-mode oracle: zero state, bind machine callbacks, reset to
 * EL1h boot state at pc with x0 = x0_dtb (dbt_sys_reset_state). */
void interp_sys_init(interp_ctx *c, const dbt_sys_callbacks *cb,
                     uint64_t pc, uint64_t x0_dtb);
/* Phase 5: as above for vCPU cpu_id (MPIDR Aff0, PSCI context in x0). */
void interp_sys_init_cpu(interp_ctx *c, const dbt_sys_callbacks *cb,
                         uint64_t pc, uint64_t x0, unsigned cpu_id);

/* Execute one guest instruction at st.pc. Returns trap kind
 * (DBT_TRAP_NONE if executed and pc advanced). */
dbt_trap_kind interp_step(interp_ctx *c);

/* Run until trap or budget_insns guest instructions executed
 * (0 = until trap). Returns trap kind. */
dbt_trap_kind interp_run(interp_ctx *c, uint64_t budget_insns);

/* Core hook the dbt.h adapter needs (see above). Declared here so the
 * core can implement it with a matching signature. */
const dbt_config *dbt_get_config(dbt_ctx *ctx);

#ifdef __cplusplus
}
#endif
#endif
