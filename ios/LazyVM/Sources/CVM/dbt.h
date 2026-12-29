/* LazyDBT — ARM64->ARM64 dynamic binary translation core.
 * Portable C11, no external dependencies. Embedder provides guest memory
 * and an executable code-cache region; core does the rest.
 * See DESIGN.md for architecture. Two modes: EL0 flat guest (default)
 * and EL1 system mode (Phase 4, sys/SYS_DESIGN.md): dbt_config.
 * system_mode + machine callbacks, dbt_sys_reset() entry. System mode
 * is additive: every EL0 field below keeps its offset and meaning, the
 * system state is appended to dbt_state, and new trap kinds/config
 * fields are appended to their structs (ABI extension, 2026-12-22;
 * embedders must recompile, EL0 semantics unchanged).
 */
#ifndef LAZYDBT_H
#define LAZYDBT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* EL1 system-mode architectural state (Phase 4). Embedded in dbt_state
 * as `sys`; only meaningful when dbt_config.system_mode is set (the
 * interpreter oracle uses the same struct). Banked SPs: dbt_state.sp is
 * always the ACTIVE stack pointer; sp_el0/sp_el1 hold the banked values
 * (the active bank's field is synced from sp before any bank switch or
 * SP_ELx access, so read them only via the core/interpreter). daif is
 * 4 bits: D=8 A=4 I=2 F=1 (DAIFSet immediate order); MRS DAIF returns
 * daif<<6. el is 0 or 1; spsel is the SP-select bit. The last_* fields
 * are diagnostics (most recent exception / undef / store PA for SMC
 * invalidation after an interpreter-stepped store), not guest state. */
typedef struct dbt_sys_state {
    uint64_t sp_el0, sp_el1;
    uint64_t elr_el1, spsr_el1, esr_el1, far_el1, vbar_el1;
    uint64_t sctlr_el1, ttbr0_el1, ttbr1_el1, tcr_el1;
    uint64_t mair_el1, amair_el1, cpacr_el1, cntkctl_el1;
    uint64_t daif, el, spsel;
    uint64_t tpidr_el0, tpidrro_el0, tpidr_el1, contextidr_el1;
    uint64_t par_el1, afsr0_el1, afsr1_el1, csselr_el1;
    uint64_t mdscr_el1;                 /* RAZ/WI-ish debug storage */
    uint64_t pmcr_el0, pmuserenr_el0, pmselr_el0, pmxevtyper_el0;
    uint64_t pminten_el1, pmcntenset_el0;
    uint64_t last_store_pa, last_store_size; /* interp-step SMC check */
    uint64_t last_exc_pc, last_exc_esr;      /* diagnostics */
    uint64_t last_undef_pc; uint32_t last_undef_insn;
    uint64_t exc_count, irq_count, wfi_count;
    /* Phase 5 multicore (appended): vCPU identity (MPIDR Aff0) and
     * the WFE/SEV event register (1 = event pending). */
    uint64_t cpu_id, event_reg;
    /* SVC tracing diagnostics (appended, Arch iter5): always-on,
     * recorded in dbt_sys_handle_insn's SVC branch before exception
     * entry, so DBT and interpreter agree. Overhead is a few stores
     * on an already-exiting path (SVC always leaves translated code
     * for the dispatcher); no per-insn cost. svc_last_nr is x8 at
     * the SVC (Linux syscall nr), svc_last_pc the SVC insn PC.
     * svc_hist[nr] for nr < 511; nr >= 511 clamps into svc_hist[511]
     * (so the top bucket means ">=511", incl. garbage/huge x8).
     * svc_ring holds the last 16 SVCs; svc_ring_head is the next
     * write index (oldest entry when svc_count >= 16, entries are
     * in chronological order starting there). Ring el is the EL the
     * SVC was issued from (0 = userspace syscall, 1 = kernel SVC,
     * unusual). Reset zeroes all of it (memset in reset_state). */
    uint64_t svc_count;
    uint64_t svc_last_nr, svc_last_pc;
    uint64_t svc_hist[512];
    struct { uint64_t nr, pc, x0, el; } svc_ring[16];
    uint64_t svc_ring_head;
} dbt_sys_state;

/* Guest architectural state. Layout is part of the ABI between translated
 * code and runtime: offsets below are used by the emitter. Do not reorder
 * without updating emitter constants (they are generated from offsetof). */
typedef struct dbt_state {
    uint64_t x[31];        /* x0..x30 (x30 = LR) */
    uint64_t sp;
    uint64_t pc;           /* guest PC of next instruction to execute */
    uint64_t nzcv;         /* NZCV in bits 31..28, as MRS NZCV format */
    uint64_t fpcr;
    uint64_t fpsr;
    __uint128_t v[32];     /* FP/SIMD register file */
    /* runtime scratch (not guest-visible) */
    uint64_t budget;       /* remaining back-edge budget */
    uint64_t exit_pc;      /* guest PC requested on dispatcher exit */
    uint64_t fault_addr;   /* faulting guest address on memory trap */
    uint32_t trap_kind;    /* dbt_trap_kind */
    uint32_t trap_insn;    /* raw encoding on unimplemented/system trap */
    dbt_sys_state sys;     /* EL1 system mode (appended; EL0 offsets kept) */
} dbt_state;

typedef enum dbt_trap_kind {
    DBT_TRAP_NONE = 0,
    DBT_TRAP_EXIT,          /* guest reached embedder exit PC / budget end */
    DBT_TRAP_SVC,
    DBT_TRAP_BRK,
    DBT_TRAP_HLT,
    DBT_TRAP_UNIMPLEMENTED, /* encoding not covered; pc+insn are precise */
    DBT_TRAP_SYSTEM,        /* privileged/system instruction */
    DBT_TRAP_MEM_FAULT,     /* load/store outside guest window */
    DBT_TRAP_BUDGET,        /* instruction budget exhausted, pc precise */
    /* System mode only (appended): guest exceptions (SVC, aborts, IRQ)
     * are taken internally at the vector and never surface here. */
    DBT_TRAP_WFI,           /* WFI executed, pc = next insn; embedder
                               sleeps until an interrupt may be pending
                               (even masked wakes WFI), then resumes.
                               Also PSCI CPU_SUSPEND (x0 = 0). */
    DBT_TRAP_HVC,           /* HVC not handled as PSCI (reserved: core
                               handles PSCI + undefs the rest today) */
    DBT_TRAP_SMC,           /* SMC: pc = SMC insn, x0-x3 = args; embedder
                               may resume at pc+4 with x0 = result */
    DBT_TRAP_SYS_OFF,       /* PSCI SYSTEM_OFF: clean guest poweroff */
    DBT_TRAP_SYS_RESET,     /* PSCI SYSTEM_RESET */
    DBT_TRAP_CPU_OFF,       /* Phase 5: PSCI CPU_OFF on a multicore
                               embedder (psci_cpu_on set): this vCPU
                               stops; pc = next insn. Single-vCPU
                               embedders still see SYS_OFF. */
} dbt_trap_kind;

/* Cross-vCPU invalidation kinds for dbt_sys_request_invalidate /
 * sys_callbacks.tlb_broadcast (Phase 5). Values match dbt_sys.h. */
enum {
    DBT_INV_ALL = 0,      /* TLB + all blocks */
    DBT_INV_VA_ASID = 1,  /* va + asid (also global entries for va) */
    DBT_INV_ASID = 2,     /* all entries/blocks for asid */
    DBT_INV_VA_ALL = 3,   /* va, every ASID */
    DBT_INV_TLB_ALL = 4,  /* TLB only */
    DBT_INV_SMC_PA = 5,   /* va = PA of stored code, asid = length */
};

/* Machine callbacks for system mode (SYS_DESIGN.md section 7). The core
 * never depends on sys/machine.h; the embedder wires its machine model
 * through this table. bus_* access physical addresses (size 1/2/4/8),
 * return false on unmapped (core raises an external abort). tick() is
 * called at dispatcher entries / budget expiry so the embedder can
 * advance machine time from its own clock (the core is freestanding
 * and has no clock; it may be NULL if the embedder ticks externally).
 * Timer callbacks back CNTV/CNTP sysregs; cntfrq/cntvct back
 * CNTFRQ_EL0/CNTVCT_EL0/CNTPCT_EL0. ram_base/ram_size describe the RAM
 * window: in DBT system mode they must match guest_base/guest_size
 * (guest_mem is the host pointer to that RAM); the interpreter uses
 * them to tell RAM from device pages. */
typedef struct dbt_sys_callbacks {
    void *opaque;
    bool (*bus_read)(void *opaque, uint64_t pa, unsigned size, uint64_t *val);
    bool (*bus_write)(void *opaque, uint64_t pa, unsigned size, uint64_t val);
    bool (*irq_pending)(void *opaque, unsigned cpu);
    bool (*fiq_pending)(void *opaque, unsigned cpu);
    void (*tick)(void *opaque);
    uint64_t (*cntfrq)(void *opaque);
    uint64_t (*cntvct)(void *opaque);
    uint64_t (*timer_read_ctl)(void *opaque, bool virt);
    void (*timer_write_ctl)(void *opaque, bool virt, uint64_t v);
    uint64_t (*timer_read_cval)(void *opaque, bool virt);
    void (*timer_write_cval)(void *opaque, bool virt, uint64_t v);
    void (*timer_write_tval)(void *opaque, bool virt, uint64_t v);
    int64_t (*timer_read_tval)(void *opaque, bool virt);
    uint64_t ram_base, ram_size;
    /* Phase 5 multicore (appended; zero/NULL = single vCPU, Phase 4
     * behaviour unchanged). cpu_id is this vCPU's MPIDR Aff0.
     * psci_cpu_on: start target vCPU at entry with x0 = context_id;
     * return PSCI status (0 success, -2 already on, -3 invalid).
     * Its presence also switches CPU_OFF to DBT_TRAP_CPU_OFF and
     * MPIDR.U to 0. psci_affinity_info: 0 on, 1 off, 2 on-pending.
     * tlb_broadcast: cross-vCPU invalidation rendezvous; the
     * embedder must dbt_sys_request_invalidate() every other
     * online vCPU and wait until each has applied it
     * (dbt_sys_applied_seq) before returning. While waiting it
     * should dbt_sys_apply_pending() its own ctx so simultaneous
     * broadcasts cannot deadlock. Timing (LazyVM v0.3 lane B):
     * guest TLBI / IC / SMC-store invalidations apply locally at
     * once, but the broadcast is deferred + coalesced in the
     * core (VMALLE1/ALL absorb, VA/SMC dedupe by page) and sent
     * at the guest DSB that architecturally completes the
     * maintenance -- several calls may then arrive back-to-back
     * from one flush. A flush also happens before any dbt_run
     * return (budget/WFI/trap) and on queue overflow, both
     * earlier than the DSB and therefore safe. The one immediate
     * path is the host API dbt_invalidate_range(), whose caller
     * is outside guest execution and may rely on synchronous
     * peer invalidation. sev_broadcast: SEV executed; set
     * peer event registers (dbt_sys_set_event) and wake their WFE
     * waits. Its presence enables WFE trapping to the embedder
     * (DBT_TRAP_WFI with trap_insn = WFE encoding); without it WFE
     * is a NOP (architecturally allowed spurious wake, single vCPU).
     * host_cntvct: embedder declares guest CNTFRQ == host CNTFRQ and
     * CNTVCT == CNTPCT, so translated code may inline
     * MRS CNTVCT_EL0 + a core-maintained epoch offset instead of
     * exiting per read (kernel sched_clock rate). The core verifies
     * the frequency match on aarch64 before inlining. */
    unsigned cpu_id;
    int (*psci_cpu_on)(void *opaque, uint64_t target_cpu,
                       uint64_t entry, uint64_t context_id);
    int (*psci_affinity_info)(void *opaque, uint64_t target_cpu);
    void (*tlb_broadcast)(void *opaque, int kind, uint64_t va,
                          uint64_t asid);
    void (*sev_broadcast)(void *opaque);
    bool host_cntvct;
} dbt_sys_callbacks;

typedef struct dbt_config {
    uint8_t *guest_mem;     /* host pointer to guest RAM */
    uint64_t guest_base;    /* guest VA of guest_mem[0] */
    uint64_t guest_size;    /* bytes */
    uint8_t *code_cache;    /* executable region (embedder-allocated) */
    size_t   code_cache_size;
    /* Called after emitting/patching host code in [p, p+n).
     * iOS: sys_icache_invalidate. Linux arm64: __builtin___clear_cache. */
    void (*icache_flush)(void *p, size_t n);
    /* Toggle write access to code cache (iOS MAP_JIT write-protect).
     * May be NULL if region is RWX. writable=true before emit/patch. */
    void (*code_writable)(bool writable);
    bool wrap_mask_memory;  /* opt-in: mask instead of bounds-check (no faults) */
    /* System mode (appended): guest_mem/guest_base/guest_size become
     * the RAM window (host pointer / RAM PA base / RAM size); guest
     * VAs translate through the stage-1 MMU + software TLB, devices go
     * through sys_callbacks. wrap_mask_memory must be false. The core
     * copies the callback struct. */
    bool system_mode;
    const dbt_sys_callbacks *sys_callbacks;
    /* Dual-mapped code cache (appended): when non-NULL, code_cache is
     * the execute view and code_write_cache is a writable alias of the
     * same pages (same size/offset layout); the core writes emitted and
     * chain-patched words through the alias and executes/branches via
     * code_cache. icache_flush still receives execute-view pointers.
     * NULL = single RWX/MAP_JIT region, writes go to code_cache. */
    uint8_t *code_write_cache;
    /* Optional monotonic clock for translation-time accounting
     * (appended). now_ns returns nanoseconds; core accumulates
     * stats.translate_ns around block emission. NULL = not measured
     * (translate_ns stays 0). */
    uint64_t (*now_ns)(void *opaque);
    void *now_opaque;
} dbt_config;

typedef struct dbt_ctx dbt_ctx;

dbt_ctx *dbt_create(const dbt_config *cfg);
void dbt_destroy(dbt_ctx *ctx);
dbt_state *dbt_get_state(dbt_ctx *ctx);

/* The config this context was created with (core's copy; a NULL
 * icache_flush in the embedder's config is reported as the core's
 * default flush). Pointer is owned by ctx and valid until
 * dbt_destroy. Lets the dbt_interp_step/run adapter recover the
 * guest-memory window from a dbt_ctx. */
const dbt_config *dbt_get_config(dbt_ctx *ctx);

/* Run guest code starting at state->pc until a trap/exit/budget end.
 * budget_backedges: bound on loop iterations before DBT_TRAP_BUDGET
 * (0 = inf, still exits on traps). Counted in translated code: each
 * direct back-edge and each indirect branch (br/blr/ret, any
 * direction -- the inline indirect-cache path cannot cheaply test
 * direction, and counting all of them keeps the bound sound for
 * indirect loops) decrements it. It is a termination bound, not an
 * exact instruction count; on DBT_TRAP_BUDGET state->pc is the precise
 * next guest pc and the embedder may resume with a fresh budget.
 * Returns trap kind; state is fully synced. */
dbt_trap_kind dbt_run(dbt_ctx *ctx, uint64_t budget_backedges);

/* Invalidate translated blocks overlapping guest range (SMC / host writes
 * to guest code). Safe to call between dbt_run invocations. System
 * mode: the peer SMC_PA broadcast is immediate (host-API semantics;
 * guest SMC stores defer to the guest DSB, see tlb_broadcast). */
void dbt_invalidate_range(dbt_ctx *ctx, uint64_t guest_addr, uint64_t len);

/* System mode: reset the vCPU to the Linux/arm64 boot state — EL1h,
 * DAIF masked, SCTLR_EL1.M=0, PC = pc, x0 = x0_dtb, x1-x3 = 0, all
 * other state zeroed, TLB + block cache flushed. Call before dbt_run
 * (and to reboot). No-op fields in EL0 mode except pc/x0. */
void dbt_sys_reset(dbt_ctx *ctx, uint64_t pc, uint64_t x0_dtb);
/* Phase 5: reset as vCPU cpu_id (MPIDR Aff0 = cpu_id); x0 is the
 * PSCI context_id for a secondary, DTB pointer for the primary. */
void dbt_sys_reset_cpu(dbt_ctx *ctx, uint64_t pc, uint64_t x0,
                       unsigned cpu_id);
void dbt_flush_all(dbt_ctx *ctx);
/* Phase 5 cross-vCPU invalidation: request is thread-safe (called
 * from another vCPU's thread); the target applies queued requests
 * at its next dispatcher loop top, before IRQ poll, and bumps its
 * applied sequence. Returns the sequence number to wait for.
 * dbt_sys_apply_pending applies now (call only from the thread that
 * owns ctx, e.g. inside tlb_broadcast while waiting for peers). */
uint64_t dbt_sys_request_invalidate(dbt_ctx *ctx, int kind,
                                    uint64_t va, uint64_t asid);
uint64_t dbt_sys_applied_seq(dbt_ctx *ctx);
void dbt_sys_apply_pending(dbt_ctx *ctx);
/* Set this vCPU's WFE event register (thread-safe; SEV broadcast). */
void dbt_sys_set_event(dbt_ctx *ctx);

/* Statistics for code-quality / speed proof. */
typedef struct dbt_stats {
    uint64_t blocks_translated;
    uint64_t guest_insns_translated;
    uint64_t host_insns_emitted;
    uint64_t dispatcher_entries;
    uint64_t chain_patches;
    uint64_t chain_hits;        /* NOT counted (counting would tax the
                                   chained hot path); always 0.
                                   dispatcher_entries is the proxy */
    uint64_t indirect_exits;    /* indirect branches that missed the
                                   inline indirect cache and exited to
                                   the dispatcher (hits stay in code) */
    uint64_t traps;
    uint64_t invalidations;
    uint64_t code_cache_used;
    uint64_t code_cache_flushes;
    uint64_t indirect_cache_fills; /* entries installed in the inline
                                      indirect-branch cache */
    /* System mode (appended; zero in EL0 mode). */
    uint64_t sys_exceptions;    /* exception entries taken (all ECs) */
    uint64_t sys_irqs;          /* IRQ/FIQ entries */
    uint64_t sys_wfi_exits;     /* WFI traps returned to embedder */
    uint64_t sys_tlb_fills;     /* software-TLB fills from the walker */
    uint64_t sys_mem_slow;      /* mem slow-path exits (miss/device) */
    uint64_t sys_insn_exits;    /* sysreg/exception insn dispatcher exits */
    uint64_t sys_walks;         /* stage-1 walks (fetch + slow path) */
    /* Phase 5 profile split of sys_insn_exits (appended). */
    uint64_t sys_insn_cntvct;   /* MRS CNTVCT/CNTPCT exits */
    uint64_t sys_insn_daif;     /* DAIFSet/Clr + MSR DAIF exits */
    uint64_t sys_insn_eret_svc; /* ERET/SVC/HVC/BRK exits */
    uint64_t sys_insn_tlbi;     /* TLBI exits */
    uint64_t sys_insn_other;    /* other sysreg/SYS exits */
    /* Phase 5 mem slow-path split + hottest other-insn (appended). */
    uint64_t sys_mem_force;     /* force-interp (align/LDTR/excl) */
    uint64_t sys_mem_fault;     /* walk failed -> abort */
    uint64_t sys_mem_device;    /* walk ok but device/non-RAM */
    uint64_t sys_mem_el0;       /* slow paths taken at EL0 */
    uint32_t sys_insn_other_last; /* most recent other-insn encoding */
    uint64_t sys_insn_other_last_count; /* exits with that encoding */
    /* Final-push profile: top sys-insn exit encodings (Rt masked
     * off), all buckets. 16 slots, evict-min on insert; counts are
     * exact for resident encodings, a lower bound after eviction. */
    uint32_t sys_insn_top_enc[16];
    uint64_t sys_insn_top_count[16];
    /* Optimization phase (appended). */
    uint64_t mem_slow_exits;    /* EL0 conservative-check slow exits
                                   (near-end valid accesses + faults) */
    /* Profile counters (appended). Static emitted-site counts are
     * per translated block; dynamic helper calls are
     * dispatcher_entries + indirect_exits + mem_slow_exits.
     * Executed memory-check count is deliberately not counted in
     * translated code (would tax the hot path); mem_checks_emitted
     * vs mem_proven_emitted is the static check density. */
    uint64_t mem_checks_emitted;
    uint64_t mem_proven_emitted;
    uint64_t smc_checks_emitted;
    uint64_t spill_loads_emitted;  /* unpinned/vreg state loads */
    uint64_t spill_stores_emitted; /* unpinned/vreg state stores */
    uint64_t translate_ns;      /* emission time via cfg.now_ns */
    uint64_t translate_calls;
    uint64_t host_insns_live;   /* host insns in live blocks (excl.
                                   reopt/SMC retranslations) */
    uint64_t guest_insns_live;
    uint64_t reopt_blocks;      /* hot blocks re-optimized (tier 2) */
    uint64_t reopt_ns;          /* tier-2 retranslation time */
    /* Build 7 PIC (appended). Hits stay in translated code and are
     * not counted (would tax the hit path); installs/demotions/
     * dispatcher misses from PIC sites are exact. */
    uint64_t pic_sites_emitted;
    uint64_t pic_installs;
    uint64_t pic_replacements;
    uint64_t pic_demotions;
    uint64_t pic_unpatches;
    uint64_t pic_misses;        /* indirect exits from PIC sites */
    uint64_t idiom_blocks;      /* tier-2 blocks with NEON idiom */
    uint64_t leaf_blocks;       /* tier-2 leaf frame-light blocks */
    /* Tier-2 loop regalloc (appended): split-entry loop versions
     * with loop-carried cache slots (P0) + pin remapping (P1).
     * loop_versions counts emitted loop versions (reopt
     * retranslations included, like idiom/leaf); loop_remaps sums
     * remapped guest regs over those versions; loop_rejected
     * counts self-loop tier-2 blocks that passed shape/exclusion
     * checks but failed the profitability gate (no loop version);
     * loop_shuffle_insns sums entry-shuffle host insns emitted. */
    uint64_t loop_versions;
    uint64_t loop_remaps;
    uint64_t loop_rejected;
    uint64_t loop_shuffle_insns;
    /* Arch iter6 invalidation accounting (appended): counts of
     * sys_invalidate_local applications by kind (DBT_INV_* order:
     * all, va_asid, asid, va_all, tlb_all, smc_pa) plus blocks
     * freed by targeted (non-flush) invalidation. */
    uint64_t sys_inv_kind[8]; /* [7]=VMALLE1 scoped */
    uint64_t sys_inv_blocks_freed;
    /* Build 19 loop-carried mem proofs (appended):
     * loop_proof_bases sums invariant-base proofs over emitted
     * loop versions; loop_guard_insns sums entry-guard host insns
     * emitted; loop_guard_demotions counts guard failures that
     * demoted a pc to proof-free retranslation (dynamic, exact:
     * counted in the dispatcher, never in translated code). */
    uint64_t loop_proof_bases;
    uint64_t loop_guard_insns;
    uint64_t loop_guard_demotions;
    /* DSB-deferred broadcast coalescing (appended, LazyVM v0.3
     * lane B; zero unless system mode + tlb_broadcast).
     * deferred: requests queued as a new entry. coalesced:
     * requests eliminated without their own broadcast (dedupe
     * hit, absorbed on arrival, or queued entry removed by a
     * later absorber). flushes: flush operations that sent at
     * least one broadcast (guest DSB, dbt_run return, queue
     * overflow, reset). sent: tlb_broadcast calls made by the
     * core, deferred flushes and immediate host-API broadcasts
     * alike -- the rendezvous count. pending: gauge of entries
     * queued right now (filled by dbt_get_stats). */
    uint64_t sys_bcast_deferred;
    uint64_t sys_bcast_coalesced;
    uint64_t sys_bcast_flushes;
    uint64_t sys_bcast_sent;
    uint64_t sys_bcast_pending;
} dbt_stats;
void dbt_get_stats(dbt_ctx *ctx, dbt_stats *out);

/* Reference interpreter for the same subset (correctness oracle + fallback
 * single-step). Executes ONE guest instruction at state->pc.
 * Returns trap kind (DBT_TRAP_NONE if executed and pc advanced). */
dbt_trap_kind dbt_interp_step(dbt_ctx *ctx);
/* Run interpreter until trap/budget; budget is guest instructions. */
dbt_trap_kind dbt_interp_run(dbt_ctx *ctx, uint64_t budget_insns);

#ifdef __cplusplus
}
#endif
#endif
