/* LazyDBT translator core internals. Not part of the embedder ABI. */
#ifndef LAZYDBT_INTERNAL_H
#define LAZYDBT_INTERNAL_H

#include "dbt.h"
#include "dbt_sys.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* Host register assignment inside translated code (DESIGN.md):
 *   x19 dbt_state*   EL0: x20 host-guest delta, x21 conservative
 *   bounds limit (guest_size-64; exact size when no interp slow
 *   path is linked), x22 guest base VA. System mode repurposes
 *   x20/x21/x22 = RAM host base / TLB base / TLB class.
 *   x23..x28 pinned guest x0..x5, x0..x7 pinned guest x6..x13,
 *   x29/x30 pinned guest x29/x30 (see pin_host in dbt_emit.c;
 *   trampoline fill/spill must match)
 *   x8 budget counter (also CASP pair half, saved/restored there),
 *   x9..x12 operand scratches (x8/x9 + x10/x11 are the even pairs
 *   CASP needs),
 *   x13 guest addr, x14 host addr,
 *   x15 bounds/SMC temp, x16 stub temp, x17 saved NZCV (see dbt_emit.c)
 *   v0..v7 pinned guest v0..v7 (build 15, trampoline fill/spill),
 *   v16..v21 FP/SIMD scratches (guest v8..v31 live in state)
 * x18 is never touched (platform register). x29/x30 belong to the
 * dispatcher trampoline frame.
 *
 * dbt_state is allocated with a 256-byte runtime prefix in front of it;
 * x19 points at the state, so runtime slots live at negative offsets.
 * Embedders only ever see the dbt_state pointer. */
#define DBT_STATE_PREFIX 256
#define DBT_RT_SMC_LO   (-16)  /* ldp x15,x16,[x19,#-16] -> lo, span */
#define DBT_RT_SMC_SPAN (-8)
#define DBT_RT_TPIDR    (-32)  /* guest TPIDR_EL0  */
#define DBT_RT_TPIDRRO  (-40)  /* guest TPIDRRO_EL0 */
#define DBT_RT_ICACHE   (-48)  /* indirect cache base (EL0 or sys) */
#define DBT_RT_RAM_BASE (-64)  /* system mode: RAM PA base */
#define DBT_RT_RAM_SIZE (-72)  /* system mode: RAM size */
#define DBT_RT_CNTVCT_OFF (-80) /* guest-host CNTVCT epoch offset */
#define DBT_RT_SMC_END (-88) /* EL0: absolute code-span end VA
                                      (smc_lo+smc_span, or guest_base
                                      when span empty); build 14 SMC
                                      check is ldur/sub x13/tbnz */
#define DBT_RT_SMC_BITMAP (-96) /* system mode: page_code bitmap base
                                      (per-4K RAM page, 1 = translated
                                      blocks present), 0 = unavailable
                                      (emitter falls back to span) */
#define DBT_RT_DEFER_PENDING (-104) /* system mode + tlb_broadcast:
                                      nonzero while cross-vCPU
                                      invalidations are queued for
                                      DSB-deferred broadcast (count).
                                      Owner-thread only: written by
                                      the dispatcher, read by the
                                      inline DSB check in translated
                                      code. Always 0 single-vCPU. */

/* Inline indirect-branch cache: direct-mapped guest-PC -> host-code
 * table checked in translated code at every br/blr/ret (see
 * dbt_emit.c). Build 7: tag is the plain guest pc compared exactly
 * (the old pc|1 tag aliased odd targets onto the aligned block,
 * skipping the precise alignment fault). Empty entries are preset
 * tag 0 -> dbt_icache_empty_miss, so target 0 misses precisely.
 * Index mixes high pc
 * bits down so blocks 16 KiB apart do not systematically alias:
 *   idx = ((pc ^ (pc >> 14)) >> 2) & (DBT_ICACHE_ENTRIES - 1)
 * The emitter reproduces this hash flag-free (eor/ubfm/lsl). */
#define DBT_ICACHE_ENTRIES 4096
typedef struct dbt_icache_entry {
    uint64_t tag;        /* guest_pc; empty preset tag 0 -> miss stub */
    uint8_t *host_code;  /* block entry in code cache */
} dbt_icache_entry;
static inline size_t dbt_icache_index(uint64_t pc) {
    return (size_t)(((pc ^ (pc >> 14)) >> 2) &
                    (DBT_ICACHE_ENTRIES - 1));
}
/* System mode gets a much larger indirect cache (iter5): the
 * kernel+systemd working set thrashes 4096 entries (boot10 systemd
 * leg: ~13M indirect exits + ~13M PIC misses per cpu). EL0 stays
 * 4096. Same hash, wider mask; the emitter's ubfm imms is 16 sys
 * (15-bit index) vs 13 EL0 (12-bit), pinned by the static assert
 * below. iter6: 131072 entries (boot12: 72K live blocks vs 32768
 * direct-mapped entries, indirect exits 3.2M/cpu by t=1000s;
 * 131072 x 32B = 4 MiB, same host insn count).
 * iter7: 2-way set-associative, 131072 sets x 2 ways x 32B =
 * 8 MiB. Boot13: ~100k+ live blocks in a direct-mapped 131072
 * table -> constant collision eviction; indirect exits 28M/cpu
 * (79% of dispatcher) with pic_misses ~= indirect_exits
 * (polymorphic ret sites demote/exceed bimorphic PIC, so the
 * icache is the only path). Way-0 hit path insn count unchanged;
 * way-1 check runs only on way-0 tag/class miss. Index below
 * returns the SET; entries are [set*2, set*2+1].
 * iter7b: 4-way (boot22: 146k blocks cum/63k freed, live ~83k,
 * indirect 43.6M ~= pic_misses 43.5M at t=6544s -- kernel ret
 * sites exceed bimorphic PIC and 2-way sets still collision-
 * evict hot blocks). 131072 sets x 4 x 32B = 16 MiB, set stride
 * 128B (lsl #7); way checks sequential, way-0 path unchanged. */
#define DBT_SYS_ICACHE_SETS 131072
#define DBT_SYS_ICACHE_WAYS 4
#define DBT_SYS_ICACHE_ENTRIES (DBT_SYS_ICACHE_SETS * DBT_SYS_ICACHE_WAYS)
static inline size_t dbt_sys_icache_index(uint64_t pc) {
    return (size_t)(((pc ^ (pc >> 14)) >> 2) &
                    (DBT_SYS_ICACHE_SETS - 1));
}

/* Internal exit kinds carried in state.trap_kind between translated code
 * and the dispatcher. Never returned to the embedder. */
#define DBT_KIND_DIRECT   0x100  /* direct exit; trap_insn = exit index */
#define DBT_KIND_INDIRECT 0x101  /* br/blr/ret; fault_addr = owner block pc, ~0 = empty-icache sentinel */
#define DBT_KIND_SMC      0x102  /* store hit code span; fault_addr=addr
                                    (system mode: host addr), trap_insn =
                                    access size, exit_pc=next */
#define DBT_KIND_SYS_MEM  0x103  /* system mem slow path: exit_pc=insn pc,
                                    fault_addr=VA, trap_insn=size |
                                    write<<8 | force-interp<<9 */
#define DBT_KIND_SYS_INSN 0x104  /* system insn exit: exit_pc=insn pc,
                                    trap_insn=raw encoding */
#define DBT_KIND_MEM_SLOW 0x105  /* EL0 conservative bounds check
                                    failed: exit_pc=insn pc,
                                    fault_addr=guest addr,
                                    trap_insn=size | write<<8.
                                    Dispatcher interpreter-steps the
                                    one insn precisely (valid access
                                    in the last 64B, or true fault). */
#define DBT_KIND_LOOP_GUARD 0x106 /* EL0 loop-proof entry guard
                                    failed before any guest effect:
                                    exit_pc=block head, canonical
                                    state. Dispatcher demotes the
                                    pc (sticky set, cleared on
                                    flush) and retranslates it
                                    without loop proofs. */

/* System-mode software TLB (SYS_DESIGN.md section 2): direct-mapped,
 * host-pointer entries. host_flags = host RAM page pointer | PF flags
 * (low bits, page-aligned pointer). Device pages are never filled
 * (slow path -> bus). class_key = (ASID<<1)|EL at fill time.
 * Phase 5: entries with PF_GLOBAL match any ASID at the same EL
 * inline (kernel TTBR1 pages survive context switches without
 * refill thrash); va_page stores VA>>12 so the tag compare reuses
 * the index shift. iter5: 32768 entries (was 4096; kernel+systemd
 * working set thrash, same boot10 evidence as the sys icache).
 * Sys-only by construction (EL0 has no TLB). 32768 x 32B = 1 MiB.
 * The emitter's and-imm mask (#32767, imms 14) hardcodes this
 * size, pinned by the static assert below. */
#define DBT_TLB_ENTRIES 32768
_Static_assert(DBT_SYS_ICACHE_SETS == 131072 &&
               DBT_TLB_ENTRIES == 32768,
               "emit_icache_check/mem_prologue_sys imms hardcode sizes");
typedef struct dbt_tlb_entry {
    uint64_t va_page;
    uint64_t host_flags;
    uint64_t class_key;
    uint64_t pad;
} dbt_tlb_entry;
static inline size_t dbt_tlb_index(uint64_t va) {
    return (size_t)((va >> 12) & (DBT_TLB_ENTRIES - 1));
}
/* System indirect cache: EL0 entry shape plus class key. */
typedef struct dbt_sys_icache_entry {
    uint64_t tag;        /* guest_pc; empty preset tag 0 -> miss stub */
    uint8_t *host_code;
    uint64_t class_key;  /* tlb class at fill time */
    uint64_t pad;
} dbt_sys_icache_entry;

/* State field offsets used by emitter + trampoline. The trampoline .S
 * hardcodes these; static asserts in dbt_runtime.c pin them. */
#define OFF_X(n)   ((int)offsetof(dbt_state, x) + 8 * (n))
#define OFF_SP     ((int)offsetof(dbt_state, sp))
#define OFF_PC     ((int)offsetof(dbt_state, pc))
#define OFF_NZCV   ((int)offsetof(dbt_state, nzcv))
#define OFF_FPCR   ((int)offsetof(dbt_state, fpcr))
#define OFF_FPSR   ((int)offsetof(dbt_state, fpsr))
#define OFF_V(n)   ((int)offsetof(dbt_state, v) + 16 * (n))
#define OFF_BUDGET ((int)offsetof(dbt_state, budget))
#define OFF_EXIT_PC ((int)offsetof(dbt_state, exit_pc))
#define OFF_FAULT  ((int)offsetof(dbt_state, fault_addr))
#define OFF_TRAP_KIND ((int)offsetof(dbt_state, trap_kind))
#define OFF_TRAP_INSN ((int)offsetof(dbt_state, trap_insn))
#define OFF_SYS_TPIDR_EL0  ((int)offsetof(dbt_state, sys.tpidr_el0))
#define OFF_SYS_TPIDRRO    ((int)offsetof(dbt_state, sys.tpidrro_el0))
#define OFF_SYS_TPIDR_EL1  ((int)offsetof(dbt_state, sys.tpidr_el1))
#define OFF_SYS_DAIF       ((int)offsetof(dbt_state, sys.daif))
#define OFF_SYS_SP_EL0     ((int)offsetof(dbt_state, sys.sp_el0))
#define OFF_SYS_SP_EL1     ((int)offsetof(dbt_state, sys.sp_el1))
#define OFF_SYS_SPSEL      ((int)offsetof(dbt_state, sys.spsel))
#define OFF_SYS_CPU_ID     ((int)offsetof(dbt_state, sys.cpu_id))
#define OFF_SYS_FIELD(f)   ((int)offsetof(dbt_state, sys.f))

/* ---- instruction classification (dbt_decode.c) ---- */
typedef enum dbt_kind {
    K_UNIMPL = 0,      /* trap DBT_TRAP_UNIMPLEMENTED */
    K_SYSTEM,          /* trap DBT_TRAP_SYSTEM */
    K_TRAP,            /* svc/brk/hlt: trap_kind field set */
    K_ADR,
    K_ADD_SUB_IMM,
    K_LOGICAL_IMM,
    K_MOVE_WIDE,
    K_BITFIELD,
    K_EXTR,
    K_B_BL,            /* direct branch/call, terminal */
    K_BCOND,           /* terminal */
    K_CBZ,             /* cbz/cbnz, terminal */
    K_TBZ,             /* tbz/tbnz, terminal */
    K_BR_BLR_RET,      /* indirect, terminal */
    K_HINT,            /* nop/yield/other hints -> nop (never PAC/BTI) */
    K_BARRIER,         /* dmb/dsb/isb/clrex pass through */
    K_MRS_MSR,         /* nzcv/fpcr/fpsr/tpidr_el0/tpidrro_el0 */
    K_LDST_SINGLE,     /* imm12 / unscaled / pre / post / reg-offset */
    K_LDST_PAIR,
    K_LDST_LITERAL,
    K_EXCLUSIVE,       /* ldxr/stxr/ldaxr/stlxr/ldar/stlr + pair excl */
    K_LSE,             /* ldadd family + swp */
    K_CAS,             /* cas (single) */
    K_CASP,            /* casp pair (W/X, acquire/release forms) */
    K_SIMD_LDST_MULTI, /* ld1-4/st1-4 multi-structure (1-4 regs) */
    K_SIMD_LDST_SINGLE,/* ld1-4/st1-4 single lane + ld1r-4r replicate */
    K_DP_LOGICAL_SHIFT,
    K_DP_ADDSUB_SHIFT,
    K_DP_ADDSUB_EXT,
    K_ADC_SBC,
    K_CCMP,            /* reg + imm forms */
    K_CSEL,
    K_DP1,             /* rbit/rev/clz/cls */
    K_DP2,             /* div/shift-var/crc32 */
    K_DP3,             /* madd/msub/mulh/long variants */
    K_FP1,             /* fmov/fabs/fneg/fsqrt/fcvt/frint */
    K_FP2,             /* fadd/fmul/... */
    K_FP3,             /* fmadd family */
    K_FP_CMP,
    K_FP_IMM,
    K_FP_CSEL,
    K_FP_CONVERT,      /* int<->fp, fmov gp<->fp, fixed point */
    K_SIMD_MODIMM,
    K_SIMD_3SAME,      /* vector + scalar (bit28) */
    K_SIMD_2MISC,      /* vector + scalar */
    K_SIMD_SHIFTIMM,   /* vector + scalar, incl narrowing */
    K_SIMD_ACROSS,
    K_SIMD_COPY,       /* dup/ins/umov/smov, vector + scalar dup */
    K_SIMD_EXT,
    K_SIMD_PERMUTE,    /* zip/uzp/trn */
    K_SIMD_3DIFF,      /* long/narrow three-different */
    K_SIMD_BYELEM,     /* vector + scalar by-element */
    K_SIMD_CRYPTO,     /* AES/SHA1/SHA256/SHA512/SHA3 (EOR3/BCAX/XAR/RAX1) */
    K_LDAPUR,          /* ldapur/stlur + sign-extending (RCPC) */
    K_DC_ZVA,          /* dc zva: zero 64B block (memset semantics) */
    K_SIMD_EXTRA,      /* three-same-extra: FP16, SDOT/UDOT, FCMLA/FCADD,
                          SQRDMLAH/SH, BFDOT/BFMMLA, MMLA, FMLAL/FMLSL */
} dbt_kind;

typedef struct dbt_decoded {
    dbt_kind kind;
    uint32_t insn;
    uint64_t pc;
    bool terminal;     /* block ends after this instruction */
    bool nzcv_use;     /* reads host NZCV */
    bool nzcv_def;     /* writes host NZCV (guest value) */
    bool is_mem;       /* load/store-class (bounds/SMC compare may clobber) */
    bool is_store;
    int trap_kind;     /* K_TRAP / K_UNIMPL / K_SYSTEM */
    uint64_t target;   /* direct branch target (K_B_BL/K_BCOND/K_CBZ/K_TBZ) */
} dbt_decoded;

/* Classify one guest instruction. Pure: no ctx state. Reserved/invalid
 * encodings of otherwise-supported families classify as K_UNIMPL so the
 * host never sees an encoding it would fault on. */
void dbt_decode(uint32_t insn, uint64_t pc, dbt_decoded *out);

/* Coverage table (for COVERAGE.md generation + tests). */
typedef struct dbt_coverage_row {
    const char *family;
    const char *status;   /* "implemented" / "traps" / "partial" */
    const char *notes;
} dbt_coverage_row;
extern const dbt_coverage_row dbt_coverage[];
extern const int dbt_coverage_count;

/* ---- blocks / context (dbt_runtime.c, dbt_emit.c) ---- */
#define DBT_MAX_GUEST_INSNS 64
/* 2 branch exits + conditional IRQ-unmask exits (MSR DAIF inline:
 * exit to dispatcher iff I/F unmasked; those exits must never
 * chain, or the IRQ poll they exist for is skipped). */
#define DBT_MAX_EXITS 8
#define DBT_HASH_INITIAL 16384

typedef struct dbt_block dbt_block;

typedef struct dbt_exit {
    uint64_t target_pc;
    uint32_t *patch_site;    /* stub word: nop, or b to target */
    uint32_t orig_word;      /* word to restore on unchain (nop) */
    /* Direct-branch chaining (Phase 2): when eligible (forward exit,
     * host NZCV already valid, so no budget/msr stub work to skip),
     * the body branch word itself is patched to branch straight to
     * the target block, saving the stub hop. direct_site is that
     * word (NULL if ineligible); patch_kind: 1=b 2=b.cond 3=cbz/cbnz
     * 4=tbz/tbnz. If the target is out of the branch's range the
     * stub word is patched instead (b range). patched records which
     * site currently holds the chain patch. */
    uint32_t *direct_site;
    uint32_t direct_orig;    /* body branch word (to stub) */
    int patch_kind;
    uint32_t *patched;
    dbt_block *owner;
    dbt_block *target;       /* non-NULL when chained */
    struct dbt_exit *next_in; /* target's incoming-chain list */
    struct dbt_exit *prev_in;
    bool valid;
    bool no_chain;           /* IRQ-unmask exit: dispatcher must run */
    bool is_pic;             /* bimorphic PIC branch (ret/blr) */
    bool backedge;           /* budget stub must run in finite mode;
                                direct patch only when budget infinite */
    bool loop_backedge;      /* tier-2 loop version: this exit is the
                                owner block's own self-loop branch;
                                chain target is owner->loop_entry
                                (only when owner == target), never
                                for foreign/icache/PIC arrivals */
} dbt_exit;

struct dbt_block {
    uint64_t guest_pc;
    uint64_t guest_end;      /* exclusive */
    uint64_t dep_end;        /* leaf template: SMC dependency end
                                (peeked exit insns), 0 = none; range
                                [guest_pc, dep_end) invalidates */
    uint64_t class_key;      /* system: (ASID|GLOBAL)<<1 | EL; EL0: 0 */
    uint64_t pa_page;        /* system: PA page of guest_pc (SMC);
                                EL0: guest_pc page */
    uint8_t *host_code;
    size_t host_size;
    /* Tier-2 loop regalloc: loop_entry is the split entry inside
     * this block's host code that only the block's own chained
     * self-backedge may target (residency: remapped pins + carried
     * cache slots live). host_code stays the normal entry for the
     * dispatcher, icache, PIC, and every foreign chain. NULL when
     * no loop version. loop_remaps = remapped guest regs (P1);
     * loop_state: 0 none, 1 active loop version, 2 rejected by the
     * profitability gate at tier-2 (recorded for stats/audit; the
     * block is plain tier-2 and is not re-decided until SMC/reopt
     * retranslates it). */
    uint8_t *loop_entry;
    int loop_remaps;
    int loop_state;
    int loop_proofs;        /* build 19 invariant-base proofs */
    dbt_exit exits[DBT_MAX_EXITS];
    int n_exits;
    dbt_exit *incoming;      /* exits in other blocks patched to here */
    uint64_t entries;        /* dispatcher entries (hotness signal) */
    int opt_level;           /* 1 = baseline, 2 = re-optimized */
    /* Bimorphic PIC (EL0 ret/blr build 8; sys br/blr/ret 2026-12-23,
     * high-VA targets only): two slots,
     * pic_exit[i].patch_site is the hit branch word, pic_lit_site[i]
     * the cached target guest-pc literal (0 = unarmed). Slot 0 is
     * the first-seen (dominant) target, slot 1 the second; a rare
     * third target is a sighting, never an instant demote (qsort_rec
     * returns to two recursive call sites + top-level caller).
     * pic_target_pc[i] is retained after SMC unpatch so the slot
     * rearms for the same pc. State: 0 empty, 1 installed,
     * 2 demoted (polymorphic; icache path only). */
    dbt_exit pic_exit[2];
    uint32_t *pic_lit_site[2];
    uint32_t *pic_budget_cbz, *pic_budget_cbnz, *pic_icache_site;
    uint64_t pic_target_pc[2];
    uint64_t pic_branch_pc;
    uint64_t pic_streak_pc;
    unsigned pic_sightings, pic_streak, pic_replacements;
    int pic_state;           /* 0 empty, 1 installed, 2 demoted */
    /* Arch iter6 invalidation lists (runtime-owned, doubly linked):
     * pa = blocks by PA page (SMC range), va = by guest_pc VA page
     * bucket, va_end = by guest_end-1 VA page bucket (only when it
     * differs from the start page), asid = by class ASID. These
     * replace whole-hash scans in dbt_invalidate_range /
     * sys_invalidate_local (hash is 128K entries at boot scale;
     * every TLBI/SMC paid a full scan under qemu-user). */
    struct dbt_block *pa_next, *pa_prev;
    struct dbt_block *va_next, *va_prev;
    struct dbt_block *va_end_next, *va_end_prev;
    struct dbt_block *asid_next, *asid_prev;
};

struct dbt_ctx {
    dbt_config cfg;
    uint8_t *state_alloc;    /* prefix + dbt_state */
    dbt_state *state;
    dbt_block **hash;        /* open addressing, tombstone = (void*)-1 */
    size_t hash_size;
    size_t hash_count;       /* live blocks */
    size_t hash_used;        /* live + tombstones */
    size_t code_used;        /* bump offset into code cache */
    uint32_t *page_refs;     /* per-4K-page translated-block refcount */
    uint8_t *page_code;      /* per-4K-page byte, 1 iff page_refs > 0;
                                [n_pages] is a permanent 1 sentinel so
                                a crossing store at RAM end exits.
                                NULL if unavailable (span fallback) */
    uint64_t n_pages;        /* 0 if guest too large for refcount array */
    uint64_t smc_lo, smc_span; /* flagged-code span for inline SMC check */
    dbt_icache_entry *icache; /* DBT_ICACHE_ENTRIES, runtime-owned */
    uint32_t *emit_buf;      /* translation scratch */
    size_t emit_cap_words;
    uint64_t generation;     /* bumped on flush (stale-block guard) */
    dbt_stats stats;
    /* System mode (Phase 4). */
    dbt_sys_callbacks sys_cb;      /* core copy of embedder callbacks */
    dbt_tlb_entry *tlb;
    dbt_sys_icache_entry *sys_icache;
    /* Arch iter6 invalidation indexes. pa_heads: n_pages entries
     * (NULL when page_refs unavailable -> hash-scan fallback).
     * va_heads: DBT_VA_BUCKETS buckets by VA page. asid_heads:
     * 65537 (ASID 0..65535 + global bucket 65536). TLB slot lists
     * per ASID bucket so TLBI ASIDE1 walks only that ASID's slots
     * instead of scanning all 32768 entries; tlb_slot_bucket[i]
     * is the bucket slot i is linked in, or -1 when empty. */
    dbt_block **pa_heads;
    dbt_block **va_heads;
    dbt_block **va_end_heads;
    dbt_block **asid_heads;
    int32_t *tlb_heads;
    int32_t *tlb_next, *tlb_prev, *tlb_slot_bucket;
    bool excl_valid;               /* interp slow-step monitor */
    uint64_t excl_addr;
    unsigned excl_size;
    /* Phase 5 cross-vCPU invalidation queue (thread-safe request,
     * applied by the owning thread at dispatcher loop top). */
    volatile int inv_lock;
    struct { int kind; uint64_t va, asid, seq; } inv_q[64];
    unsigned inv_head, inv_count;
    uint64_t inv_next_seq;         /* last issued seq */
    volatile uint64_t inv_applied; /* last applied seq */
    bool inv_overflow;             /* coalesce to flush-all */
    bool applying_pending;         /* suppress re-broadcast */
    /* DSB-deferred broadcast queue (LazyVM v0.3 lane B): guest
     * TLBI/IC/SMC-store invalidations apply locally at once but
     * the peer broadcast is queued + coalesced here until the
     * guest DSB that architecturally completes the maintenance
     * (or a dbt_run return / queue overflow, both earlier and
     * therefore safe). Only used when sys_cb.tlb_broadcast is
     * set; single-vCPU contexts never queue and translated code
     * is byte-identical. va is page-aligned for VA/SMC kinds;
     * SMC_PA asid = 4096 (one page per entry). Heap-allocated
     * in dbt_create only for system-mode + broadcast contexts:
     * an inline 1024-entry queue bloated every EL0 ctx by 24 KiB
     * (fuzz creates 1000 ctxs on a bump arena and segfaulted on
     * arena exhaustion). NULL otherwise. */
#define DBT_DEFER_MAX 1024
    struct dbt_defer_entry { int kind; uint64_t va, asid; } *defer_q;
    unsigned defer_count;
    bool defer_flushing;           /* re-entrancy guard: a request
                                      arriving mid-flush (from the
                                      broadcast callback) sends
                                      immediately instead of
                                      overwriting unsent entries */
    bool cntvct_inline;            /* host CNTVCT inline verified */
    bool budget_infinite;    /* current EL0 run: backedges may chain
                                direct, skipping the budget stub */
    int emit_opt_level;      /* opt level for next dbt_emit_block */
    /* Build 19 loop-proof demotion: pcs whose entry guard failed
     * (invariant range out of window / overlapping SMC span at
     * entry). Sticky until flush so a repeatedly-failing guard
     * retranslates once, not per entry; SMC invalidation keeps
     * the demotion (perf only, never correctness). Ring of 64:
     * eviction only risks a re-guard + re-demote cycle. */
    uint64_t loop_guard_demoted[64];
    unsigned loop_guard_demoted_next;
    bool emit_suppress_loop_proof; /* next emission: no proofs */
    /* Translate-time context for the emitter (system mode). */
    const uint8_t *emit_host_ptr;  /* host ptr of block start insn */
    uint64_t emit_pc;
    unsigned emit_el;
};

/* Trampoline (dbt_trampoline.S on aarch64, stub in dbt_runtime.c else).
 * dbt_enter fills pinned regs/NZCV/FPCR/FPSR from state, jumps to block;
 * translated code exits by branching to dbt_exit_trampoline, which spills
 * pinned regs, syncs NZCV/FPCR/FPSR, returns state.trap_kind. */
int dbt_enter(dbt_state *state, uint8_t *mem, uint64_t size,
              uint64_t base, void *block_code);
void dbt_exit_trampoline(void);
void dbt_icache_empty_miss(void); /* empty icache entry target */

/* Translate block at guest pc. Returns block, or NULL with *trap set
 * (pc outside guest memory / code cache too small even after flush).
 * May flush the whole cache (generation changes) to make room. */
dbt_block *dbt_translate(dbt_ctx *ctx, uint64_t pc, dbt_trap_kind *trap);

dbt_block *dbt_lookup(dbt_ctx *ctx, uint64_t pc);
dbt_block *dbt_lookup_class(dbt_ctx *ctx, uint64_t pc, uint64_t class_key);

/* Emit one block starting at pc into ctx->emit_buf (dbt_emit.c).
 * Caller guarantees pc is 4-aligned and inside guest memory. */
typedef struct dbt_emit_result {
    size_t host_words;
    uint64_t guest_end;
    int guest_insns;
    int n_exits;
    uint32_t stat_mem_checks, stat_mem_proven, stat_smc_checks;
    uint32_t stat_idiom;
    uint32_t stat_leaf;
    uint64_t dep_end;
    uint32_t stat_spill_loads, stat_spill_stores;
    /* Tier-2 loop regalloc result: loop_entry_off = word offset of
     * the split loop entry (-1 = no loop version), loop_remaps =
     * P1 remapped guest regs, loop_rejected = profitability-gate
     * rejection, stat_loop_shuffle = entry-shuffle host insns. */
    long loop_entry_off;
    int loop_remaps;
    bool loop_rejected;
    uint32_t stat_loop_shuffle;
    int loop_proofs;        /* build 19 invariant-base proofs */
    uint32_t stat_loop_guard; /* guard + demote stub host insns */
    struct { uint64_t target; size_t patch_word_off;
             long direct_word_off; /* -1 = stub-only chaining */
             int patch_kind; bool no_chain; bool backedge;
             bool loop_backedge; }
        exits[DBT_MAX_EXITS];
    long pic_lit_off[2];     /* word offsets of PIC tag literals, -1 */
    long pic_branch_off[2];  /* word offsets of PIC hit branches, -1 */
    long pic_budget_cbz_off, pic_budget_cbnz_off, pic_icache_off;
    uint64_t pic_branch_pc;
} dbt_emit_result;
void dbt_emit_block(dbt_ctx *ctx, uint64_t pc, dbt_emit_result *res);
void dbt_block_free(dbt_ctx *ctx, dbt_block *b); /* unchain + unlink pages */
dbt_block *dbt_translate_block(dbt_ctx *ctx, uint64_t pc, dbt_trap_kind *trap);
bool dbt_chain_exit(dbt_ctx *ctx, dbt_exit *x, dbt_block *target);
void dbt_unchain_exit(dbt_ctx *ctx, dbt_exit *x);
void dbt_update_smc_span(dbt_ctx *ctx);
/* Install/refresh the indirect-cache entry for a live block. */
void dbt_icache_fill(dbt_ctx *ctx, dbt_block *b);

static inline bool dbt_guest_range_ok(const dbt_ctx *ctx, uint64_t addr,
                                      uint64_t len) {
    uint64_t off = addr - ctx->cfg.guest_base;
    return off <= ctx->cfg.guest_size && len <= ctx->cfg.guest_size - off;
}
static inline uint32_t dbt_read_guest_insn(const dbt_ctx *ctx, uint64_t pc) {
    uint32_t w;
    memcpy(&w, ctx->cfg.guest_mem + (pc - ctx->cfg.guest_base), 4);
    return w;
}

/* Interpreter slow-step for system mode (dbt_interp.c, weak in core). */
dbt_trap_kind dbt_sys_interp_step(dbt_state *st,
                                  const dbt_sys_callbacks *cb,
                                  bool *excl_valid, uint64_t *excl_addr,
                                  unsigned *excl_size);

#endif
