/* LazyDBT block emitter: guest ARM64 -> host ARM64.
 *
 * Same-ISA strategy: most guest instructions are re-emitted as the same
 * host instruction word with register fields renamed:
 *   guest x0-x5  -> host x23-x28, x6-x13 -> host x0-x7,
 *   guest x29/x30 -> host x29/x30 (pinned across chained blocks;
 *   host caller-saved regs are free inside translated code, which
 *   never calls out -- exits branch to the trampoline, which spills
 *   every pinned reg before restoring the host frame)
 *   other guest regs + sp -> dbt_state slots, via scratches
 *   guest v0-v7  -> host v0-v7 (pinned across chained blocks,
 *   trampoline fill/spill like pinned GPRs; build 15 FP lane --
 *   matvec 4.20x was state load/store forwarding chains per FP op)
 *   guest v8-v31 -> dbt_state slots, via host v16-v19 scratches
 *   guest x31    -> SP or XZR exactly as the encoding dictates
 * Control flow becomes exit stubs (patchable for direct chaining);
 * indirect branches check an inline direct-mapped PC->host cache
 * before exiting to the dispatcher; loads/stores get an inline
 * flat-memory bounds check with an
 * out-of-line precise-fault stub; stores additionally check the
 * translated-code span for SMC.
 *
 * NZCV invariant: host NZCV is the guest NZCV at every block boundary.
 * The only emitted sequences that clobber flags are the bounds/SMC
 * compares. Before the first such compare the flags are saved to x17
 * (mrs) -- always, even if dead in-block, because a fault/SMC exit
 * exposes precise NZCV. They are restored (msr) lazily: only before
 * the next flag consumer (nzcv_ensure_host), at exit stubs, and in
 * fault/SMC stubs -- never eagerly after a memory op, so a run of
 * loads/stores between cmp and b.cond pays one mrs + one msr total.
 * Invariant throughout: host_valid || x17_valid.
 */
#include "dbt_internal.h"
#include <assert.h>

/* Weak: conservative bounds check (offset <= guest_size-64, one
 * compare, 64B window proof) is only emitted when the interpreter
 * slow path is linked to replay near-end accesses precisely
 * (DBT_KIND_MEM_SLOW in dbt_runtime.c). */
__attribute__((weak)) extern dbt_trap_kind dbt_interp_step(dbt_ctx *ctx);

/* Build 16 win 3 ablation switches (compile-time, default on):
 * DBT_PROOF_SMC_INF: a one-sided SMC check (pass <=> addr >=
 * span_end) records proof hi=+inf instead of a finite window.
 * DBT_PROOF_LOOKAHEAD: widen the conservative bounds window (cap
 * 512B) to cover future same-base imm-offset accesses in-block. */
#ifndef DBT_PROOF_SMC_INF
#define DBT_PROOF_SMC_INF 1
#endif
#ifndef DBT_PROOF_LOOKAHEAD
#define DBT_PROOF_LOOKAHEAD 1
#endif

/* Tier-2 loop regalloc ablation switches (compile-time, default
 * on; docs/tier2-loop-regalloc.md): DBT_LOOP_CARRY = P0
 * loop-carried cache slots via split entry; DBT_LOOP_REMAP = P1
 * pin remapping of displaced zero-mention x0-x13 pins to hot
 * unpinned x14-x28 in the loop version only. Both off reproduces
 * build-16 tier-2 emission byte-for-byte (unit-asserted).
 * DBT_LOOP_REMAP_MAX caps remaps per loop version. */
#ifndef DBT_LOOP_CARRY
#define DBT_LOOP_CARRY 1
#endif
#ifndef DBT_LOOP_REMAP
#define DBT_LOOP_REMAP 1
#endif
#ifndef DBT_LOOP_REMAP_MAX
#define DBT_LOOP_REMAP_MAX 8
#endif

/* Build 19 loop-carried mem proofs (compile-time, default on):
 * DBT_LOOP_PROOF: in a tier-2 loop version, imm-offset accesses
 * whose base register is never written in the loop body get their
 * bounds (+SMC for stores) check hoisted to a guard at the normal
 * entry; the proof is seeded into the body proof tables, so every
 * backedge iteration skips the check. Guard failure exits with
 * DBT_KIND_LOOP_GUARD before any guest effect; the dispatcher
 * demotes that pc (sticky set) and retranslates without proofs,
 * so a faulting/never-reached access keeps exact semantics.
 * Flag off reproduces build-18 emission (ablation baseline). */
#ifndef DBT_LOOP_PROOF
#define DBT_LOOP_PROOF 1
#endif
#define DBT_LOOP_PROOF_MAX_BASES 2
#define DBT_LOOP_PROOF_MAX_WIDTH 4096 /* flag-free guard imm12 */

#define F(insn, hi, lo) (((insn) >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))
#define BIT(insn, b) (((insn) >> (b)) & 1u)
#define NOP_WORD 0xD503201Fu
static int64_t sext(uint64_t v, int bits) {
    return (int64_t)(v << (64 - bits)) >> (64 - bits);
}

typedef struct pending_stub {
    int type;            /* 0 = mem fault, 1 = SMC, 2 = combine fault,
                            3 = system mem slow path, 4 = EL0 mem slow,
                            5 = DSB deferred-broadcast flush exit
                            (size = DSB insn word, pc = DSB pc) */
    int branch_idx;      /* conditional branch word to patch */
    int branch_kind;     /* 0=b.cond 1=cbnz x16 2=tbnz x16,#63 */
    bool nzcv_restore;   /* msr nzcv,x17 in stub (false: flag-free) */
    uint64_t pc;         /* faulting insn pc (fault) */
    uint32_t size;       /* access size (SMC / combine single) */
    uint64_t next_pc;    /* SMC resume pc */
    /* combine-fault (type 2) only: first access is at x13+delta1
     * (x13 = min address), second at the other half. */
    uint64_t pc2;
    int rt1;             /* guest rt of first access */
    int delta1;          /* 0 or access size */
    int cache_dirty_mask; /* intra-block cache slots dirty at branch */
    bool sp_x13;         /* leaf SMC stub: commit SP=x13 first */
    bool is_store_c;
    int size_c;          /* 2 = W, 3 = X */
} pending_stub;

typedef struct exit_info {
    uint64_t target;
    bool backedge;
    bool nzcv_restore;   /* msr nzcv,x17 before patch word */
    bool fallthrough;    /* stub placed right after body, no branch */
    int branch_idx;      /* body branch word, -1 if fallthrough */
    int branch_kind;     /* 0=b 1=b.cond 2=cbz/cbnz 3=tbz/tbnz */
    int patch_word_idx;  /* filled when stub emitted */
    int direct_word_idx; /* body branch if direct-chain eligible */
    bool no_chain;       /* IRQ-unmask exit: never patch to target */
    int cache_dirty_mask; /* merged-branch exit: commit in stub */
    int cache_budget_mask; /* self-loop deferral: commit only on
                              budget-exhaust exit, not chain path */
    bool loop_backedge;    /* loop version self-loop exit: stub
                              canonicalizes on budget exhaust and
                              on the unchained exit path (after the
                              patch word); chain/direct target is
                              loop_entry, residency live */
    int loop_reload_mask;  /* carried cache slots invalid at this
                              self-backedge (evicted/flushed in the
                              body): stub reloads them from state
                              before the patch word; direct patch
                              disabled so the reload always runs */
} exit_info;

typedef struct emit {
    dbt_ctx *ctx;
    uint32_t *buf;
    size_t cap;
    int n;                       /* words emitted */
    uint64_t block_pc;
    bool host_valid;             /* host NZCV == guest NZCV */
    bool x17_valid;              /* x17 holds guest NZCV */
    int next_scratch;
    exit_info exits[DBT_MAX_EXITS];
    int n_exits;
    pending_stub pending[512];
    int n_pending;
    /* BL/BLR return-address literals: ldr x30,[pc,#lit] (1 insn)
     * instead of movz/movk (2) per call; literal placed at block end. */
    int bl_lit_idx[8];
    uint64_t bl_lit_val[8];
    int n_bl_lits;
    bool has_indirect;
    uint64_t indirect_pc;        /* branch pc */
    int indirect_src;            /* host reg holding target */
    bool indirect_pic;           /* bimorphic PIC (EL0 ret/blr, sys all) */
    int ind_budget_cbz, ind_budget_cbnz, ind_budget_b;
    int ind_pic_ldr[2], ind_pic_cbnz[2], ind_pic_patch[2];
    int ind_pic_fall;            /* sys: inline icache check after PIC */
    int ind_icache_cbnz;         /* inline icache miss branch (br/sys) */
    int ind_miss[8];             /* branch word idxs -> miss stub */
    int n_ind_miss;
    int ind_icache_site;         /* demoted-PIC icache stub start */
    /* NEON idiom (tier-2 EL0): guard-fail branches -> scalar copy;
     * scalar backedge patch word pre-patched to scalar copy. */
    int idiom_fail[40];
    int n_idiom_fail;
    int idiom_scalar_start;
    int idiom_back_exit;
    int idiom_fall_b;            /* scalar fallthrough -> exit stub */
    int stat_idiom;
    /* Phase 2 intra-block analyses. consts: guest GP regs with a
     * known constant value at this point in the block (adr/movewide/
     * add-imm/mov-reg propagation). range/smc: interval of offsets
     * from base guest reg range_base already proven in-bounds /
     * outside the SMC span by an earlier access in this block. Both
     * proofs are sound only while the base register is unchanged
     * (write-set invalidation in dbt_emit_block) and, for SMC, while
     * the span cannot change -- it cannot during block execution,
     * only in the dispatcher between blocks. */
    bool const_valid[31];
    uint64_t const_val[31];
    /* Build 14 V6 known-zero bits: bits proven 0 in each guest reg
     * at this point in the block (AND-imm mask, UBFX width, unsigned
     * narrow load). Consumer: reg-offset access with a const base
     * whose whole masked-index range fits the guest window needs no
     * bounds check. Cleared by note_write/note_write_all like consts;
     * producers install after apply_writes (pending_known_zero). */
    uint64_t known_zero[31];
    /* Multi-slot range/SMC proofs (optimization phase): 4 slots each
     * keyed by (base, index, option, shift); index=-1 for imm-offset
     * accesses. A conservative bounds check proves a 64B window, so
     * streaming accesses to alternating bases (memcpy src/dst) hit
     * proofs instead of evicting a single slot every access. */
    struct proof_slot {
        bool valid;
        int base, index, option, shift;
        int64_t lo, hi;          /* proven [addr+lo, addr+hi);
                                    SMC hi may be INT64_MAX (win 3) */
    } range_slots[4], smc_slots[4];
    int range_next, smc_next;    /* round-robin replacement */
    uint32_t mem_window;         /* window proven by last prologue */
    uint32_t mem_window_hint;    /* pair/combine: widen proof to 64B;
                                    singles check exact access so
                                    stack accesses near the top of
                                    the window never slow-exit */
    bool mem_off_valid;          /* x15 = bounds offset (SMC reuse) */
    /* Static profile counters (optimization phase): emitted check /
     * spill sites per block, accumulated into dbt_stats. Dynamic
     * helper-call counts are dispatcher_entries/indirect_exits/
     * mem_slow_exits; executed mem-check count is not counted in
     * translated code (counting would tax the hot path). */
    uint32_t stat_mem_checks, stat_mem_proven, stat_smc_checks;
    uint32_t stat_spill_loads, stat_spill_stores;
    uint64_t smc_next_override; /* SMC resume pc (combined pair) */
    /* combine-fault info for the next mem_prologue pending stub */
    bool combine_pending;
    uint64_t combine_pc2;
    int combine_rt1, combine_delta1, combine_size;
    bool combine_is_store;
    /* System mode (Phase 4): baked at translate time; SCTLR/CPACR
     * writes flush all blocks, so these cannot go stale in a live
     * block. x20 = RAM host base, x21 = TLB base, x22 = TLB class
     * key (trampoline args repurposed by the dispatcher). */
    bool sys;
    int opt_level;               /* 1 baseline, 2 hot re-optimized */
    unsigned el;
    bool mmu_on, align_a, sa, fp_trapped;
    uint64_t cur_pc;
    uint32_t cur_insn;
    const dbt_decoded *dec;      /* block insns (win 3 lookahead);
                                    NULL in idiom/leaf emission */
    int dec_n, cur_i;            /* dec count / current index */
    bool cur_merged;     /* cond branch merged into block (build 8) */
    unsigned mem_align;  /* natural alignment required (exclusives) */
    bool mem_reg_offset; /* single ld/st: host [x13,x20], skip x14 */
    bool force_slow;     /* LDTR/STTR: EL0 permission view */
    /* Build 8 intra-block register caching (EL0 only): the two most
     * used unpinned guest regs (x14-x28 / SP=31) in this block live
     * in host x11/x12 for the block's duration. Lazy load on first
     * use, dirty commit before every terminal branch / trap and in
     * every fault/SMC/slow pending stub (snapshot mask), so state
     * is coherent at every observable exit and slots are empty at
     * block boundaries (direct chaining unaffected). Scratch pool
     * shrinks to x9/x10; alloc_scratch evicts a non-in-use slot
     * (commit + invalidate) under pressure. cache_off disables for
     * idiom bodies, CASP, and stub emission (build-7 behavior). */
    int cache_guest[2];  /* guest reg 14-28 or 31=SP, -1 = unassigned */
    bool cache_valid[2]; /* slot holds current guest value */
    bool cache_dirty[2]; /* slot newer than state slot */
    bool cache_inuse[2]; /* operand of the insn being emitted */
    bool cache_off;
    int self_defer_mask; /* slots overwritten before read/trap on
                            block re-entry (build 10) */
    uint32_t stat_cache_loads, stat_cache_commits;
    /* Build 12 Tier-1 live-value tables (EL0, !cache_off only).
     * scratch_alias: guest value live in host x9/x10 after its
     * state commit, or after a src_reg state load into that
     * scratch (build 16 win 4; forwarding deletes the reload,
     * including duplicate operands in the same insn). extract: a
     * flag-free extract result live in a pinned/cache host reg.
     * addr: guest address live in host x13 (formation CSE).
     * Pending entries install after apply_writes so note_write(rd)
     * does not kill the value just produced. All cleared by
     * note_write/note_write_all/alloc_scratch as documented at
     * each site; state is always committed before an alias
     * exists, so fault/SMC/exit stubs need no changes. */
    int scratch_alias[2];        /* guest reg in x9/x10, -1 none */
    int pending_alias[2];        /* guest reg, -1 none */
    struct {
        bool valid;
        int kind;                /* 0=AND-imm mask, 1=bitfield */
        int src;                 /* guest rn */
        uint64_t key;            /* mask64 / packed bitfield */
        int host;                /* pinned/cache host reg */
        int owner;               /* guest owning host reg */
        int alias_guest;         /* guest also holding value, -1 */
    } extract[4];
    int extract_next;
    struct {
        bool valid;
        int kind, src, host, owner;
        uint64_t key;
    } pending_extract;
    int pend_alias_entry;        /* extract idx for alias install */
    int pend_alias_guest;        /* -1 none */
    struct {
        bool valid;
        int base, index, option, shift;
        int64_t offset;
    } addr;
    bool leaf_no_wb;             /* leaf template: skip SP wb commit */
    bool pending_sp_x13;         /* leaf SMC stub: commit SP from x13 */
    int stat_leaf;
    /* Tier-2 loop regalloc (EL0 tier-2 self-loop merged blocks):
     * split entry -- normal entry runs the entry shuffle (spill
     * displaced pins to state, load remapped regs + carried cache
     * slots), loop_entry (body start) is reachable only via this
     * block's own chained self-backedge. Inside the body, remapped
     * guest regs live in displaced pins' host regs (loop_map) and
     * displaced guest regs are state-resident (host_of returns -1,
     * so any access goes through their spilled state slot).
     * Every non-backedge exit/pending/budget path canonicalizes
     * (plain str/ldr, flag-free) before the existing stub body, so
     * state + canonical pins are coherent at every observable
     * exit. loop_canonical is set while emitting exit/pending
     * stubs: residency there is canonical again (canonicalize ran
     * at stub start), so host_of returns the canonical pin -- the
     * combine-fault stub's src/dst depends on this. */
    bool loop_active;
    bool loop_canonical;
    bool loop_rejected;
    int loop_nremap;
    int loop_remap_guest[14];
    int loop_displaced[14];
    int8_t loop_map[31];         /* guest -> host, -1 = not remapped */
    uint32_t loop_displaced_mask;
    int loop_entry_idx;          /* word idx of loop_entry, -1 none */
    int loop_saved;              /* profitability estimate / iter */
    uint32_t stat_loop_shuffle;  /* entry + canonicalize words */
    /* Build 19 loop-carried mem proofs: invariant-base ranges
     * guarded at normal entry and seeded into range/smc proof
     * slots (reserved against round-robin eviction) before body
     * emission. lo/hi are offsets from the base guest reg;
     * slo/shi the store sub-range (has_store). */
    struct {
        int base;                /* guest reg 0-30, 31 = SP */
        int64_t lo, hi;          /* all accesses [lo, hi) */
        int64_t slo, shi;        /* store accesses [slo, shi) */
        bool has_store;
        int saved;               /* est. host insns saved / iter */
    } loop_proof[DBT_LOOP_PROOF_MAX_BASES];
    int loop_nproof;
    int loop_proof_saved;
    uint32_t range_reserved_mask; /* seeded slots: no eviction */
    uint32_t smc_reserved_mask;
    uint32_t stat_loop_guard;    /* guard host insns emitted */
    int loop_guard_fail[8];      /* b.cond/tbnz words -> demote stub */
    int n_loop_guard_fail;
} emit;

static void ew(emit *e, uint32_t w) {
    assert(e->n < (int)e->cap);
    e->buf[e->n++] = w;
}
static uint32_t set_field(uint32_t w, int hi, int lo, int val) {
    uint32_t mask = ((1u << (hi - lo + 1)) - 1) << lo;
    return (w & ~mask) | ((uint32_t)val << lo);
}

/* ---- host instruction constructors (verified vs assembler probes) ---- */
static uint32_t enc_mov_reg(int rd, int rm) { /* orr rd, xzr, rm */
    return 0xAA0003E0u | (rm << 16) | rd;
}
static uint32_t enc_add_imm(int rd, int rn, int imm12, int sh) {
    return 0x91000000u | (sh << 22) | (imm12 << 10) | (rn << 5) | rd;
}
static uint32_t enc_sub_imm(int rd, int rn, int imm12, int sh) {
    return 0xD1000000u | (sh << 22) | (imm12 << 10) | (rn << 5) | rd;
}
static uint32_t enc_add_reg(int rd, int rn, int rm) {
    return 0x8B000000u | (rm << 16) | (rn << 5) | rd;
}
static uint32_t enc_sub_reg(int rd, int rn, int rm) {
    return 0xCB000000u | (rm << 16) | (rn << 5) | rd;
}
static uint32_t enc_cmp_reg(int rn, int rm) { /* subs xzr, rn, rm */
    return 0xEB00001Fu | (rm << 16) | (rn << 5);
}
static uint32_t enc_ldr_x(int rt, int rn, int off) {
    return 0xF9400000u | ((off / 8) << 10) | (rn << 5) | rt;
}
static uint32_t enc_str_x(int rt, int rn, int off) {
    return 0xF9000000u | ((off / 8) << 10) | (rn << 5) | rt;
}
static uint32_t enc_ldur_x(int rt, int rn, int off) { /* imm9 signed */
    return 0xF8400000u | ((off & 0x1FF) << 12) | (rn << 5) | rt;
}
static uint32_t enc_stur_x(int rt, int rn, int off) {
    return 0xF8000000u | ((off & 0x1FF) << 12) | (rn << 5) | rt;
}
static uint32_t enc_ldr_q(int rt, int rn, int off) {
    return 0x3DC00000u | ((off / 16) << 10) | (rn << 5) | rt;
}
static uint32_t enc_str_q(int rt, int rn, int off) {
    return 0x3D800000u | ((off / 16) << 10) | (rn << 5) | rt;
}
static uint32_t enc_ldp_x(int rt, int rt2, int rn, int off) {
    return 0xA9400000u | (((off / 8) & 0x7F) << 15) | (rt2 << 10) |
           (rn << 5) | rt;
}
static uint32_t enc_b(int64_t word_off) {
    return 0x14000000u | ((uint32_t)word_off & 0x3FFFFFFu);
}
static uint32_t enc_bcond(int cond, int64_t word_off) {
    return 0x54000000u | (((uint32_t)word_off & 0x7FFFFu) << 5) | cond;
}
static uint32_t enc_cbz(int rt, bool nz, bool sf, int64_t word_off) {
    return (sf ? 0xB4000000u : 0x34000000u) | (nz ? 0x01000000u : 0) |
           (((uint32_t)word_off & 0x7FFFFu) << 5) | rt;
}
static uint32_t enc_tbz(int rt, int bit, bool nz, int64_t word_off) {
    return (bit >= 32 ? 0xB6000000u : 0x36000000u) | (nz ? 0x01000000u : 0) |
           ((bit & 31) << 19) | (((uint32_t)word_off & 0x3FFFu) << 5) | rt;
}
static uint32_t enc_mrs_nzcv(int rt) { return 0xD53B4200u | rt; }
static uint32_t enc_msr_nzcv(int rt) { return 0xD51B4200u | rt; }

/* Materialise a 64-bit constant with movz/movk or movn/movk, whichever
 * needs fewer chunks. */
static void emit_mov_imm64(emit *e, int rd, uint64_t val) {
    int nz = 0, no = 0;
    for (int i = 0; i < 4; i++) {
        uint16_t c = (val >> (16 * i)) & 0xFFFF;
        if (c) nz++;
        if (c != 0xFFFF) no++;
    }
    if (nz == 0) { ew(e, 0xD2800000u | rd); return; } /* movz rd, #0 */
    bool use_movn = no < nz;
    bool first = true;
    for (int i = 0; i < 4; i++) {
        uint16_t c = (val >> (16 * i)) & 0xFFFF;
        if (use_movn ? (c == 0xFFFF) : (c == 0)) continue;
        if (first) {
            uint16_t imm = use_movn ? (uint16_t)~c : c;
            ew(e, (use_movn ? 0x92800000u : 0xD2800000u) | (i << 21) |
                  (imm << 5) | rd);
            first = false;
        } else {
            ew(e, 0xF2800000u | (i << 21) | (c << 5) | rd); /* movk */
        }
    }
}

/* rd = rn + imm (imm any int64; uses x15 as temp for large values).
 * rd/rn are host regs, neither is x15. */
static void emit_add_imm64(emit *e, int rd, int rn, int64_t imm) {
    if (imm == 0) {
        if (rd != rn) ew(e, enc_mov_reg(rd, rn));
        return;
    }
    uint64_t mag = imm > 0 ? (uint64_t)imm : (uint64_t)(-imm);
    if (mag < 4096) {
        ew(e, imm > 0 ? enc_add_imm(rd, rn, (int)mag, 0)
                      : enc_sub_imm(rd, rn, (int)mag, 0));
    } else if ((mag & 0xFFF) == 0 && mag < (4096ull << 12)) {
        ew(e, imm > 0 ? enc_add_imm(rd, rn, (int)(mag >> 12), 1)
                      : enc_sub_imm(rd, rn, (int)(mag >> 12), 1));
    } else {
        emit_mov_imm64(e, 15, (uint64_t)imm);
        ew(e, enc_add_reg(rd, rn, 15));
    }
}

/* ---- operand renaming ---- */
static int alloc_scratch(emit *e); /* below, needs cache state */

/* Pinned guest->host register map (Phase 2 regalloc). 16 of 31 guest
 * GP regs live in host registers across chained blocks; the rest
 * (x14-x28) go through dbt_state. Host x8 is reserved (budget counter
 * + CASP pair), x9-x12 operand scratches, x13 guest addr, x14 host
 * addr, x15 bounds/SMC temp, x16 stub temp, x17 saved NZCV, x18
 * platform (untouched), x19-x22 runtime. Trampoline fill/spill must
 * match this table exactly. */
static int pin_host_canonical(int g) {
    static const int8_t tbl[31] = {
        23, 24, 25, 26, 27, 28, /* guest x0-x5  -> host x23-x28 */
        0, 1, 2, 3, 4, 5, 6, 7, /* guest x6-x13 -> host x0-x7   */
        -1, -1, -1, -1, -1,     /* guest x14-x18: state         */
        -1, -1, -1, -1, -1,     /* guest x19-x23: state         */
        -1, -1, -1, -1, -1,     /* guest x24-x28: state         */
        29, 30,                 /* guest x29/x30 -> host x29/x30 */
    };
    return (g >= 0 && g < 31) ? tbl[g] : -1;
}
/* The one funnel for guest->host pin residency. Every emission
 * site that needs a pinned guest reg's host reg goes through
 * here (grep-audited: no pin_host_canonical callers outside this
 * function and the loop shuffle/canonicalize generators). In a
 * loop version body, a remapped guest reg resolves to its
 * displaced pin's host reg and a displaced guest reg resolves to
 * -1 (state-resident via its entry spill), so a missed site
 * cannot silently read a remapped value as a displaced guest.
 * In stub emission (loop_canonical) residency is canonical. */
static int host_of(const emit *e, int g) {
    if (e->loop_active && !e->loop_canonical && g >= 0 && g < 31) {
        if (e->loop_map[g] >= 0) return e->loop_map[g];
        if ((e->loop_displaced_mask >> g) & 1u) return -1;
    }
    return pin_host_canonical(g);
}

/* ---- intra-block register cache (build 8) ---- */
static int cache_slot_of(const emit *e, int g) {
    if (e->cache_off || e->sys) return -1;
    for (int i = 0; i < 2; i++)
        if (e->cache_guest[i] == g) return i;
    return -1;
}
static int cache_host(int slot) { return 11 + slot; }
static int cache_state_off(int g) { return g == 31 ? OFF_SP : OFF_X(g); }
static void cache_ensure(emit *e, int slot) {
    e->cache_inuse[slot] = true;
    if (!e->cache_valid[slot]) {
        e->stat_cache_loads++;
        ew(e, enc_ldr_x(cache_host(slot), 19,
                        cache_state_off(e->cache_guest[slot])));
        e->cache_valid[slot] = true;
        e->cache_dirty[slot] = false;
    }
}
/* Store dirty slots to state (slots stay valid). Emitted in body
 * before terminals and in pending stubs before exit bodies. */
static void cache_commit_dirty(emit *e) {
    if (e->cache_off || e->sys) return;
    /* Build 11: V2 commit pairing (adjacent slots -> one stp to
     * state) REVERTED. Build 10 fib_rec regressed +53.1% on
     * device (108.02->165.35ms, native stable) with host_emitted
     * 1150->1146; pairing was the only new hot-path insn form
     * (stp x11,x12,[x19,#152] at return/exit, ~2/call, each
     * immediately followed by state loads of the same slots in
     * the next block -- stp->ldr store-to-load forwarding on
     * A15). Other build-10 changes only removed insns (writeback
     * mov, deferral) or left slot assignment unchanged (voting).
     * Two plain str commits forward cleanly (build 9 shape). */
    for (int i = 0; i < 2; i++) {
        if (e->cache_guest[i] >= 0 && e->cache_valid[i] &&
            e->cache_dirty[i]) {
            e->stat_cache_commits++;
            ew(e, enc_str_x(cache_host(i), 19,
                            cache_state_off(e->cache_guest[i])));
            e->cache_dirty[i] = false;
        }
    }
}
/* Loop-version canonicalization: restore canonical residency
 * before any observable exit. Plain str/ldr only, flag-free (the
 * backedge branch may consume NZCV; side exits may too): store
 * each remapped guest reg from its host pin to state, then reload
 * each displaced guest reg from its state slot into the same host
 * pin (order is load-bearing: same host regs), then commit cache
 * slots in cache_mask. No stp-to-state pairing (build-10
 * store-to-load forwarding lesson; canonicalize is exactly
 * store-then-load of state slots). Without this the exit
 * trampoline would spill remapped values over displaced guests'
 * state slots and leave remapped state slots stale. */
static void loop_canon_remap(emit *e) {
    if (!e->loop_active) return;
    for (int i = 0; i < e->loop_nremap; i++) {
        ew(e, enc_str_x(pin_host_canonical(e->loop_displaced[i]), 19,
                        OFF_X(e->loop_remap_guest[i])));
        e->stat_loop_shuffle++;
    }
    for (int i = 0; i < e->loop_nremap; i++) {
        ew(e, enc_ldr_x(pin_host_canonical(e->loop_displaced[i]), 19,
                        OFF_X(e->loop_displaced[i])));
        e->stat_loop_shuffle++;
    }
}
static void emit_canonicalize(emit *e, int cache_mask) {
    loop_canon_remap(e);
    for (int slot = 0; slot < 2; slot++)
        if ((cache_mask >> slot) & 1) {
            ew(e, enc_str_x(cache_host(slot), 19,
                            cache_state_off(e->cache_guest[slot])));
            if (e->loop_active) e->stat_loop_shuffle++;
        }
}
/* Inline canonicalize at a terminal trap/fault stub inside the
 * body: remap canonicalize + dirty cache commit (exactly
 * cache_commit_dirty when no loop version, so flags-off and
 * non-loop emission are byte-identical). */
static void canonicalize_inline(emit *e) {
    loop_canon_remap(e);
    cache_commit_dirty(e);
}
/* Commit + invalidate (slot host reg is about to be clobbered by
 * hard-coded temp use: writeback x12, CASP x11, idiom body). */
static void cache_flush_slot(emit *e, int slot) {
    for (int i = 0; i < 4; i++)
        if (e->extract[i].valid &&
            e->extract[i].host == cache_host(slot))
            e->extract[i].valid = false;
    if (e->cache_off || e->sys || e->cache_guest[slot] < 0) return;
    if (e->cache_valid[slot] && e->cache_dirty[slot]) {
        e->stat_cache_commits++;
        ew(e, enc_str_x(cache_host(slot), 19,
                        cache_state_off(e->cache_guest[slot])));
    }
    e->cache_valid[slot] = false;
    e->cache_dirty[slot] = false;
}
static void cache_flush_all(emit *e) {
    cache_flush_slot(e, 0);
    cache_flush_slot(e, 1);
}
static int alloc_scratch(emit *e) {
    if (e->cache_off || e->sys ||
        (e->cache_guest[0] < 0 && e->cache_guest[1] < 0)) {
        assert(e->next_scratch >= 9 && e->next_scratch <= 12);
        int r = e->next_scratch++;
        if (r == 9 || r == 10) {
            e->scratch_alias[r - 9] = -1;
            e->pending_alias[r - 9] = -1;
        }
        return r;
    }
    if (e->next_scratch <= 10) {
        int r = e->next_scratch++;
        e->scratch_alias[r - 9] = -1;
        e->pending_alias[r - 9] = -1;
        return r;
    }
    /* Unassigned slot host regs are plain scratches. */
    for (int i = 0; i < 2; i++)
        if (e->cache_guest[i] < 0 && !e->cache_inuse[i]) {
            e->cache_inuse[i] = true;
            return cache_host(i);
        }
    /* Pressure: evict a slot not used as an operand of this insn
     * (prefer clean). The evicted guest reg reloads lazily later. */
    int victim = -1;
    for (int i = 0; i < 2; i++)
        if (e->cache_guest[i] >= 0 && !e->cache_inuse[i] &&
            !e->cache_dirty[i])
            victim = i;
    if (victim < 0)
        for (int i = 0; i < 2; i++)
            if (e->cache_guest[i] >= 0 && !e->cache_inuse[i])
                victim = i;
    assert(victim >= 0);
    cache_flush_slot(e, victim);
    e->cache_inuse[victim] = true; /* scratch until insn ends */
    return cache_host(victim);
}

/* Host reg holding guest reg `g` (0-30, or 31 = SP if sp_ok else XZR).
 * Loads from state into a scratch when needed. */
static int src_reg(emit *e, int g, bool sp_ok) {
    if (g == 31 && !sp_ok) return 31;
    if (g < 31 && host_of(e, g) >= 0) return host_of(e, g);
    int slot = cache_slot_of(e, g);
    if (slot >= 0) {
        cache_ensure(e, slot);
        return cache_host(slot);
    }
    if (!e->sys && !e->cache_off) {
        for (int i = 0; i < 2; i++)
            if (e->scratch_alias[i] == g) {
                /* Reserve the alias host reg for this insn: without
                 * this, a later operand/dest alloc_scratch in the
                 * same insn reuses x9/x10 and clobbers the forwarded
                 * operand before the host insn reads it (build 12
                 * memcpy/coremark checksum failures: quad/combine
                 * store data). next_scratch only moves forward. */
                if (e->next_scratch <= 9 + i) e->next_scratch = 10 + i;
                return 9 + i;
            }
        for (int i = 0; i < 4; i++)
            if (e->extract[i].valid && e->extract[i].alias_guest == g) {
                int h = e->extract[i].host;
                if (h == 11 || h == 12) e->cache_inuse[h - 11] = true;
                return h;
            }
    }
    int s = alloc_scratch(e);
    e->stat_spill_loads++;
    ew(e, enc_ldr_x(s, 19, cache_state_off(g)));
    /* Build 16 win 4: src-load alias forwarding. The scratch just
     * loaded holds guest g's exact state value, so record it in
     * scratch_alias immediately (not pending): a duplicate operand
     * later in this same insn (EXTR rn==rm ROR, eor/add rn==rm,
     * DP3 ra==rn, pair/exclusive rt==rt2) hits the alias path
     * above and reuses s instead of reloading the same state slot
     * into the next scratch, and later insns forward until the
     * guest reg is written. Reservation (build 12 hazard):
     * alloc_scratch already advanced next_scratch past s, so no
     * later operand/dest allocation in this insn can reuse s and
     * clobber the forwarded value; the alias-hit path above also
     * reserves. Invalidation is the existing table discipline:
     * alloc_scratch reuse of x9/x10 clears the entry,
     * note_write(g)/note_write_all clear it when g is written
     * (apply_writes after this insn, so rd==g kills the stale
     * pre-write value and a commit pending_alias for the new
     * value installs after it), CASP clears both entries, idiom
     * scalar/leaf reset via note_write_all. Hard-coded x9/x10
     * writes exist only in CASP/idiom bodies, both cache_off.
     * State is coherent throughout (a src load writes nothing),
     * so fault/SMC/exit stubs need no changes. Gated like the
     * alias lookup: EL0, !cache_off (sys/stub/idiom/leaf paths
     * neither consult nor install). SP (g=31, sp_ok) forwards
     * like any state slot; sp_ok=false still returns XZR above. */
    if (!e->sys && !e->cache_off && (s == 9 || s == 10))
        e->scratch_alias[s - 9] = g;
    return s;
}

typedef struct dst {
    int host;
    int guest;      /* 0-30, 31 = SP (commit) or XZR (no commit) */
    bool commit;
    int cache_slot; /* >=0: dest is cache slot, commit = mark dirty */
} dst_t;

static int dst_reg(emit *e, int g, bool sp_ok, dst_t *out) {
    out->guest = g;
    out->cache_slot = -1;
    if (g == 31 && !sp_ok) { out->host = 31; out->commit = false; return 31; }
    if (g < 31 && host_of(e, g) >= 0) {
        out->host = host_of(e, g); out->commit = false; return out->host;
    }
    int slot = cache_slot_of(e, g);
    if (slot >= 0) {
        e->cache_inuse[slot] = true;
        out->host = cache_host(slot);
        out->commit = true;
        out->cache_slot = slot;
        return out->host;
    }
    out->host = alloc_scratch(e);
    out->commit = true;
    return out->host;
}
/* Force a scratch dest (writeback-conflict loads). */
static int dst_reg_scratch(emit *e, int g, dst_t *out) {
    out->guest = g;
    out->cache_slot = -1;
    out->host = alloc_scratch(e);
    out->commit = (g != 31);
    return out->host;
}
static void commit_dst(emit *e, const dst_t *d) {
    if (!d->commit) return;
    if (d->cache_slot >= 0) {
        e->cache_valid[d->cache_slot] = true;
        e->cache_dirty[d->cache_slot] = true;
        return;
    }
    int slot = d->guest >= 14 ? cache_slot_of(e, d->guest) : -1;
    if (slot >= 0) {
        /* Scratch dest for a cached guest reg (writeback conflict):
         * fold into the slot instead of storing to state. */
        if (d->host != cache_host(slot))
            ew(e, enc_mov_reg(cache_host(slot), d->host));
        e->cache_valid[slot] = true;
        e->cache_dirty[slot] = true;
        return;
    }
    e->stat_spill_stores++;
    if (d->guest == 31) ew(e, enc_str_x(d->host, 19, OFF_SP));
    else if (host_of(e, d->guest) >= 0) ew(e, enc_mov_reg(host_of(e, d->guest), d->host));
    else ew(e, enc_str_x(d->host, 19, OFF_X(d->guest)));
    if (!e->sys && !e->cache_off &&
        (d->host == 9 || d->host == 10) &&
        host_of(e, d->guest) < 0 && cache_slot_of(e, d->guest) < 0)
        e->pending_alias[d->host - 9] = d->guest;
}
/* Preload dest's old value (BFM insert semantics). */
static void preload_dst(emit *e, const dst_t *d) {
    if (d->cache_slot >= 0) { cache_ensure(e, d->cache_slot); return; }
    if (d->guest == 31) return; /* discard */
    if (host_of(e, d->guest) >= 0) {
        if (d->host != host_of(e, d->guest))
            ew(e, enc_mov_reg(d->host, host_of(e, d->guest)));
        return;
    }
    int slot = cache_slot_of(e, d->guest);
    if (slot >= 0) {
        cache_ensure(e, slot);
        if (d->host != cache_host(slot))
            ew(e, enc_mov_reg(d->host, cache_host(slot)));
        return;
    }
    /* Build 16 win 4: old dest value already live in a scratch
     * alias (src-load or commit forwarding) -> mov instead of a
     * state reload (count-neutral, drops the load latency /
     * store-to-load chain; BFM rd==rn, movk, CAS rs==rt). The
     * dest alloc already cleared the alias entry for d->host
     * itself if it is x9/x10, so a hit here is the other scratch
     * and cannot be clobbered before the host insn reads it. */
    if (!e->sys && !e->cache_off)
        for (int i = 0; i < 2; i++)
            if (e->scratch_alias[i] == d->guest && d->host != 9 + i) {
                ew(e, enc_mov_reg(d->host, 9 + i));
                return;
            }
    ew(e, enc_ldr_x(d->host, 19, OFF_X(d->guest)));
}

/* Build 15: guest v0-v7 pinned in host v0-v7. load_v/store_v keep
 * their contract for scratch-path callers (structure LD/ST, TBL,
 * crypto): a pinned guest reg moves register-to-register instead
 * of through state (no store-load forwarding chain, state slot is
 * stale while translated code runs and re-synced by the exit
 * trampoline spill). Hot paths (FP1/2/3, SIMD rename, FP LD/ST)
 * rename fields directly to the pinned host reg via v_src/v_dst
 * and emit no move at all. */
static int vpin_host(int g) { return g < 8 ? g : -1; }
static uint32_t enc_mov_q(int rd, int rn) { /* orr vd.16b,vn.16b,vn.16b */
    return 0x4EA01C00u | ((uint32_t)rn << 16) | ((uint32_t)rn << 5) |
           (uint32_t)rd;
}
static void load_v(emit *e, int guest_v, int host_v) {
    if (vpin_host(guest_v) >= 0) {
        if (host_v != guest_v) ew(e, enc_mov_q(host_v, guest_v));
        return;
    }
    e->stat_spill_loads++;
    ew(e, enc_ldr_q(host_v, 19, OFF_V(guest_v)));
}
static void store_v(emit *e, int guest_v, int host_v) {
    if (vpin_host(guest_v) >= 0) {
        if (host_v != guest_v) ew(e, enc_mov_q(guest_v, host_v));
        return;
    }
    e->stat_spill_stores++;
    ew(e, enc_str_q(host_v, 19, OFF_V(guest_v)));
}
/* Direct-rename helpers: source host reg (loading state only when
 * unpinned), dest host reg, and commit (state store only when
 * unpinned; pinned dest is already home). */
static int v_src(emit *e, int guest_v, int scratch) {
    if (vpin_host(guest_v) >= 0) return guest_v;
    load_v(e, guest_v, scratch);
    return scratch;
}
static int v_dst(int guest_v, int scratch) {
    return vpin_host(guest_v) >= 0 ? guest_v : scratch;
}
static void v_commit(emit *e, int guest_v, int host_v) {
    if (vpin_host(guest_v) < 0) store_v(e, guest_v, host_v);
}

/* ---- NZCV save/restore ---- */
static void nzcv_ensure_host(emit *e) {
    if (!e->host_valid) {
        assert(e->x17_valid);
        ew(e, enc_msr_nzcv(17));
        e->host_valid = true;
    }
}
static void nzcv_save_if_needed(emit *e) {
    if (e->host_valid && !e->x17_valid) {
        ew(e, enc_mrs_nzcv(17));
        e->x17_valid = true;
    }
}

static void emit_const_to_guest(emit *e, int rd, uint64_t val);
static void emit_return_addr(emit *e, uint64_t val) {
    if (e->n_bl_lits < 8) {
        e->bl_lit_idx[e->n_bl_lits] = e->n;
        e->bl_lit_val[e->n_bl_lits] = val;
        e->n_bl_lits++;
        ew(e, 0x5800001Eu); /* ldr x30, literal (patched at block end) */
    } else {
        emit_mov_imm64(e, 30, val);
    }
}

/* Inline indirect-cache check (build 7 slimmed): plain exact tag
 * (guest pc, empty entries preset to a miss trampoline so target 0
 * also misses precisely), no orr, hash from source reg directly.
 * Miss branches recorded in e->ind_miss for stub patching. Temps
 * x14/x15/x16 (+x12 sys); src survives (never x12/x14-x16: pinned
 * x0-x7/x23-x30, scratch x9, snapshot x13). Flag-free. */
static void emit_icache_check(emit *e, int src) {
    /* eor x15,src,src,lsr #14 ; ubfm x15,x15,#2,#13 EL0 /
     * #2,#18 sys (iter6 131072-entry sys icache: 17-bit index;
     * ubfx width = imms-immr+1). Shift type LSR = 01 at bits
     * 23:22; build 8 fix: was LSL, which made the inline index
     * disagree with dbt_icache_index for guest code at offset
     * >= 64 KiB / kernel VAs. Flag-free either way. */
    ew(e, 0xCA400000u | (src << 16) | (14u << 10) | (src << 5) | 15u);
    ew(e, e->sys ? 0xD34249EFu : 0xD34235EFu);
    if (e->sys) {
        /* iter7b 4-way: set = 128B (4x32B ways), x15 = set base
         * (preserved across way checks). Way-0 hit path is the
         * old sequence; any tag/class failure falls to the next
         * way (same pc under another ASID may live there), only
         * last-way failure exits to the dispatcher.
         * Temps x11/x12/x14/x15/x16; src survives. Flag-free:
         * cbz/tbz/eor/ubfm/sub-imm-to-reg? sub imm sets no flags
         * (SUB, not SUBS). */
        ew(e, enc_ldur_x(16, 19, DBT_RT_ICACHE));
        ew(e, 0x8B000000u | (15u << 16) | (7u << 10) |
               (16u << 5) | 15u); /* add x15,x16,x15,lsl #7 (128B set) */
        int to_way1[3], n_to_way1 = 0, to_br[8], n_to_br = 0;
        for (int way = 0; way < DBT_SYS_ICACHE_WAYS; way++) {
            int off = way * 32;
            ew(e, enc_ldp_x(16, 14, 15, off)); /* tag, host_code */
            ew(e, 0xCA000000u | (src << 16) | (16 << 5) | 16);
            if (way + 1 < DBT_SYS_ICACHE_WAYS) to_way1[n_to_way1++] = e->n;
            else e->ind_miss[e->n_ind_miss++] = e->n;
            ew(e, enc_cbz(16, true, true, 0)); /* cbnz next/miss */
            ew(e, enc_ldr_x(12, 15, off + 16)); /* block class */
            ew(e, 0xCA000000u | (22 << 16) | (12 << 5) | 11);
            to_br[n_to_br++] = e->n;
            ew(e, enc_cbz(11, false, true, 0)); /* exact class hit */
            if (way + 1 < DBT_SYS_ICACHE_WAYS) to_way1[n_to_way1++] = e->n;
            else e->ind_miss[e->n_ind_miss++] = e->n;
            ew(e, enc_tbz(11, 0, false, 0)); /* EL differs */
            ew(e, 0xD3400000u | (1 << 16) | (63 << 10) |
                   (12 << 5) | 12); /* lsr x12,class,#1 */
            ew(e, enc_sub_imm(12, 12, 16, 1)); /* -= 0x10000 global */
            if (way + 1 < DBT_SYS_ICACHE_WAYS) to_way1[n_to_way1++] = e->n;
            else e->ind_miss[e->n_ind_miss++] = e->n;
            ew(e, enc_cbz(12, true, true, 0)); /* not global */
            to_br[n_to_br++] = e->n;
            ew(e, enc_b(0)); /* global hit -> br */
            if (way + 1 < DBT_SYS_ICACHE_WAYS) {
                for (int i = 0; i < n_to_way1; i++) {
                    int idx = to_way1[i];
                    uint32_t w = e->buf[idx];
                    /* cbz/cbnz/tbz all carry word offset at <<5;
                     * tbz field is 14 bits, cbz 19 bits. */
                    if ((w & 0x7F000000u) == 0x36000000u)
                        e->buf[idx] = (w & ~0x0007FFE0u) |
                            (((uint32_t)(e->n - idx) & 0x3FFFu) << 5);
                    else
                        e->buf[idx] = (w & ~0x00FFFFE0u) |
                            (((uint32_t)(e->n - idx) & 0x7FFFFu) << 5);
                }
                n_to_way1 = 0;
            }
        }
        int hit_idx = e->n;
        ew(e, 0xD61F01C0u); /* br x14 */
        for (int i = 0; i < n_to_br; i++) {
            int idx = to_br[i];
            uint32_t w = e->buf[idx];
            if ((w & 0xFC000000u) == 0x14000000u) /* b */
                e->buf[idx] = enc_b(hit_idx - idx);
            else /* cbz */
                e->buf[idx] = enc_cbz(11, false, true, hit_idx - idx);
        }
    } else {
        ew(e, enc_ldur_x(16, 19, DBT_RT_ICACHE));
        ew(e, 0x8B000000u | (15u << 16) | (4u << 10) |
               (16u << 5) | 15u); /* add x15,x16,x15,lsl #4 */
        ew(e, enc_ldp_x(16, 14, 15, 0)); /* tag, host_code */
        ew(e, 0xCA000000u | (src << 16) | (16 << 5) | 16);
        e->ind_icache_cbnz = e->n;
        e->ind_miss[e->n_ind_miss++] = e->n;
        ew(e, enc_cbz(16, true, true, 0)); /* cbnz miss */
        ew(e, 0xD61F01C0u); /* br x14 */
    }
}

/* ---- const/range analysis invalidation ---- */
static void note_write(emit *e, int g) {
    if (g >= 0 && g < 31) {
        e->const_valid[g] = false;
        e->known_zero[g] = 0;
    }
    for (int i = 0; i < 4; i++) {
        if (e->range_slots[i].valid &&
            (e->range_slots[i].base == g || e->range_slots[i].index == g))
            e->range_slots[i].valid = false;
        if (e->smc_slots[i].valid &&
            (e->smc_slots[i].base == g || e->smc_slots[i].index == g))
            e->smc_slots[i].valid = false;
        if (e->extract[i].valid) {
            if (e->extract[i].src == g || e->extract[i].owner == g)
                e->extract[i].valid = false;
            else if (e->extract[i].alias_guest == g)
                e->extract[i].alias_guest = -1;
        }
    }
    for (int i = 0; i < 2; i++)
        if (e->scratch_alias[i] == g) e->scratch_alias[i] = -1;
    if (e->addr.valid && (e->addr.base == g || e->addr.index == g))
        e->addr.valid = false;
}
static void note_write_all(emit *e) {
    memset(e->const_valid, 0, sizeof e->const_valid);
    memset(e->known_zero, 0, sizeof e->known_zero);
    memset(e->range_slots, 0, sizeof e->range_slots);
    memset(e->smc_slots, 0, sizeof e->smc_slots);
    memset(e->extract, 0, sizeof e->extract);
    e->scratch_alias[0] = e->scratch_alias[1] = -1;
    e->addr.valid = false;
}
/* Install live values produced by the insn just emitted (after
 * apply_writes, so its own note_write(rd) cannot kill them). */
static void install_pending_live(emit *e) {
    for (int i = 0; i < 2; i++) {
        if (e->pending_alias[i] >= 0)
            e->scratch_alias[i] = e->pending_alias[i];
        e->pending_alias[i] = -1;
    }
    if (e->pending_extract.valid) {
        int i = e->extract_next;
        e->extract_next = (i + 1) & 3;
        e->extract[i].valid = true;
        e->extract[i].kind = e->pending_extract.kind;
        e->extract[i].src = e->pending_extract.src;
        e->extract[i].key = e->pending_extract.key;
        e->extract[i].host = e->pending_extract.host;
        e->extract[i].owner = e->pending_extract.owner;
        e->extract[i].alias_guest = -1;
        e->pending_extract.valid = false;
    }
    if (e->pend_alias_guest >= 0) {
        if (e->extract[e->pend_alias_entry].valid)
            e->extract[e->pend_alias_entry].alias_guest =
                e->pend_alias_guest;
        e->pend_alias_guest = -1;
    }
}
static bool proof_proves(const struct proof_slot *slots, int base,
                         int index, int option, int shift,
                         int64_t off, uint32_t access) {
    for (int i = 0; i < 4; i++) {
        const struct proof_slot *p = &slots[i];
        if (p->valid && p->base == base && p->index == index &&
            p->option == option && p->shift == shift &&
            off >= p->lo && off + (int64_t)access <= p->hi)
            return true;
    }
    return false;
}
/* Record proven [off, hi). Merge only on overlap/touch: a finite
 * [0,64) and an inf proof at +128 must NOT merge across the
 * unproven gap [64,128). lo is never extended below a proven
 * interval start except by a touching interval. */
static void proof_record(struct proof_slot *slots, int *next, int base,
                         int index, int option, int shift,
                         int64_t off, int64_t hi,
                         uint32_t reserved_mask) {
    for (int i = 0; i < 4; i++) {
        struct proof_slot *p = &slots[i];
        if (p->valid && p->base == base && p->index == index &&
            p->option == option && p->shift == shift &&
            off <= p->hi && hi >= p->lo) {
            if (off < p->lo) p->lo = off;
            if (hi > p->hi) p->hi = hi;
            return;
        }
    }
    /* Round-robin eviction skips reserved (loop-proof seeded)
     * slots: a seeded proof must survive to its access site in
     * body emission order, however many other checks record
     * before it. At most DBT_LOOP_PROOF_MAX_BASES (< 4) slots are
     * ever reserved, so a free slot always exists. */
    int slot = *next;
    for (int k = 0; k < 4 && ((reserved_mask >> slot) & 1u); k++)
        slot = (slot + 1) & 3;
    struct proof_slot *p = &slots[slot];
    *next = (slot + 1) & 3;
    p->valid = true; p->base = base; p->index = index;
    p->option = option; p->shift = shift;
    p->lo = off; p->hi = hi;
}
static bool range_proves(const emit *e, int base, int index, int option,
                         int shift, int64_t off, uint32_t access) {
    return proof_proves(e->range_slots, base, index, option, shift,
                        off, access);
}
static bool smc_proves(const emit *e, int base, int index, int option,
                       int shift, int64_t off, uint32_t access) {
    return proof_proves(e->smc_slots, base, index, option, shift,
                        off, access);
}
static void range_record(emit *e, int base, int index, int option,
                         int shift, int64_t off, uint32_t width) {
    proof_record(e->range_slots, &e->range_next, base, index, option,
                 shift, off, off + (int64_t)width,
                 e->range_reserved_mask);
}
/* SMC proof (win 3): hi=+inf only when the emitted check was
 * one-sided (pass <=> addr >= span_end: pow2 form, or non-pow2
 * with mem_off_valid captured before mem_epilogue_smc), never in
 * sys or wrap-mask mode (masked addr can wrap into the span while
 * the unmasked addr passes). The two-sided form (pass <=> addr <
 * smc_lo OR addr >= span_end, non-pow2 bounds-proven store) keeps
 * the finite width: a higher offset can enter the span from
 * below. lo stays off; never extend down. */
static void smc_record(emit *e, int base, int index, int option,
                       int shift, int64_t off, uint32_t finite_width,
                       bool one_sided) {
    int64_t hi = off + (int64_t)finite_width;
    if (DBT_PROOF_SMC_INF && one_sided && !e->sys &&
        !e->ctx->cfg.wrap_mask_memory)
        hi = INT64_MAX;
    proof_record(e->smc_slots, &e->smc_next, base, index, option,
                 shift, off, hi, e->smc_reserved_mask);
}

/* ---- pending fault/SMC stubs ---- */
static void add_pending(emit *e, int type, int branch_idx, uint64_t pc,
                        uint32_t size, uint64_t next_pc) {
    assert(e->n_pending < (int)(sizeof e->pending / sizeof e->pending[0]));
    pending_stub *p = &e->pending[e->n_pending++];
    p->type = type; p->branch_idx = branch_idx; p->pc = pc;
    p->branch_kind = 0; p->nzcv_restore = true;
    p->sp_x13 = e->pending_sp_x13 && type == 1;
    p->size = size; p->next_pc = next_pc;
    p->cache_dirty_mask = 0;
    if (!e->cache_off && !e->sys)
        for (int i = 0; i < 2; i++)
            if (e->cache_guest[i] >= 0 && e->cache_valid[i] &&
                e->cache_dirty[i])
                p->cache_dirty_mask |= 1 << i;
    if (type == 2) {
        p->pc2 = e->combine_pc2;
        p->rt1 = e->combine_rt1;
        p->delta1 = e->combine_delta1;
        p->is_store_c = e->combine_is_store;
        p->size_c = e->combine_size;
    }
}

/* Emit an exit-to-dispatcher sequence ending in br to the exit
 * trampoline. Caller has set up literals after the sequence; this
 * helper emits the fixed body and returns the index of the first
 * literal word so the caller can place literal values.
 * Body: ldr x16,[pc,#lit0]; str x16,[x19,#exit_pc];
 *       movz w16,#kind;    str w16,[x19,#trap_kind];
 *       ldr x16,[pc,#lit1]; br x16;  lit0: exit_pc; lit1: exit addr
 * If trap_insn >= 0 also stores it (movz/movk w16) before kind store
 * sequence is extended accordingly. */
static void emit_exit_body(emit *e, uint64_t exit_pc, int kind,
                           int64_t trap_insn, bool nzcv_restore) {
    if (nzcv_restore) ew(e, enc_msr_nzcv(17));
    int start = e->n;
    /* Reserve: ldr, str, [movz, movk?, str insn], movz, str, ldr, br,
     * then 2 literal words (8-byte aligned pair). */
    int n_insn_words = 6 + (trap_insn >= 0 ? (trap_insn > 0xFFFF ? 3 : 2) : 0);
    int lit_idx = start + n_insn_words;
    if (lit_idx & 1) lit_idx++; /* align literals to 8 bytes */
    ew(e, 0x58000010u | (((lit_idx - e->n) & 0x7FFFF) << 5)); /* ldr x16,lit0 */
    ew(e, enc_str_x(16, 19, OFF_EXIT_PC));
    if (trap_insn >= 0) {
        ew(e, 0x52800000u | (((uint32_t)trap_insn & 0xFFFF) << 5) | 16);
        if (trap_insn > 0xFFFF)
            ew(e, 0x72A00000u | ((((uint32_t)trap_insn >> 16) & 0xFFFF) << 5) | 16);
        ew(e, 0xB9000000u | ((OFF_TRAP_INSN / 4) << 10) | (19 << 5) | 16);
    }
    ew(e, 0x52800000u | ((kind & 0xFFFF) << 5) | 16); /* movz w16,#kind */
    ew(e, 0xB9000000u | ((OFF_TRAP_KIND / 4) << 10) | (19 << 5) | 16);
    ew(e, 0x58000010u | ((((lit_idx + 2) - e->n) & 0x7FFFF) << 5)); /* ldr x16,lit1 */
    ew(e, 0xD61F0200u); /* br x16 */
    while (e->n < lit_idx) ew(e, NOP_WORD);
    ew(e, (uint32_t)exit_pc);
    ew(e, (uint32_t)(exit_pc >> 32));
    uint64_t exit_addr = (uint64_t)(uintptr_t)&dbt_exit_trampoline;
    ew(e, (uint32_t)exit_addr);
    ew(e, (uint32_t)(exit_addr >> 32));
}

/* Trap stub emitted inline (terminal): precise pc + raw insn. */
static void emit_trap_stub(emit *e, int kind, uint64_t pc, uint32_t insn,
                           bool has_fault_addr, uint64_t fault_addr) {
    canonicalize_inline(e); /* precise state at trap exit */
    if (has_fault_addr) {
        emit_mov_imm64(e, 16, fault_addr);
        ew(e, enc_str_x(16, 19, OFF_FAULT));
    }
    emit_exit_body(e, pc, kind, (int64_t)insn, !e->host_valid);
}

/* Register a direct exit; returns exit index. Branch word emitted by
 * caller (or fallthrough). */
static int add_exit(emit *e, uint64_t target, uint64_t insn_pc,
                    bool fallthrough) {
    assert(e->n_exits < DBT_MAX_EXITS);
    exit_info *x = &e->exits[e->n_exits];
    x->target = target;
    x->backedge = target <= insn_pc;
    x->nzcv_restore = !e->host_valid;
    x->fallthrough = fallthrough;
    x->branch_idx = -1;
    x->branch_kind = 0;
    x->patch_word_idx = -1;
    x->direct_word_idx = -1;
    x->no_chain = false;
    x->cache_dirty_mask = 0;
    x->cache_budget_mask = 0;
    x->loop_backedge = e->loop_active && target == e->block_pc;
    x->loop_reload_mask = 0;
    if (!e->cache_off && !e->sys)
        for (int i = 0; i < 2; i++)
            if (e->cache_guest[i] >= 0 && e->cache_valid[i] &&
                e->cache_dirty[i])
                x->cache_dirty_mask |= 1 << i;
    return e->n_exits++;
}

/* IRQ-unmask exit (final push): DAIF now unmasks I and/or F, so a
 * pending IRQ/FIQ must be polled before the next guest insn.
 * Branch to a direct exit targeting pc+4; the dispatcher polls at
 * loop top. no_chain is load-bearing: chaining this exit straight
 * to the pc+4 block would skip the poll and reintroduce the
 * Phase 5 idle-loop IRQ starvation. Flag-free throughout. */
static void emit_unmask_exit(emit *e, uint64_t pc) {
    int xi = add_exit(e, pc + 4, pc, false);
    e->exits[xi].no_chain = true;
    e->exits[xi].branch_idx = e->n;
    e->exits[xi].branch_kind = 0;
    ew(e, enc_b(0));
}
/* Conditional form for MSR DAIF: daif_reg holds the new DAIF
 * (I=2, F=1). Continue inline iff both stay masked. */
static void emit_unmask_exit_if_unmasked(emit *e, uint64_t pc,
                                         int daif_reg) {
    ew(e, 0x92400400u | (daif_reg << 5) | 16); /* and x16,reg,#3 */
    ew(e, 0xD2400400u | (16 << 5) | 16);       /* eor x16,x16,#3 */
    int cbz_idx = e->n;
    ew(e, enc_cbz(16, false, true, 0));        /* both masked: skip */
    emit_unmask_exit(e, pc);
    e->buf[cbz_idx] = enc_cbz(16, false, true, e->n - cbz_idx);
}
/* SPSel write with new value (0/1) in x15: sync active SP to the
 * old bank, load SP from the new bank. Flag-free; x13/x14/x16
 * scratch. No-op when unchanged. */
static void emit_spsel_write(emit *e) {
    ew(e, enc_ldr_x(16, 19, OFF_SYS_SPSEL));   /* old */
    ew(e, 0xCA000000u | (15 << 16) | (16 << 5) | 13); /* eor x13 */
    int cbz_idx = e->n;
    ew(e, enc_cbz(13, false, true, 0));        /* unchanged: done */
    ew(e, enc_ldr_x(14, 19, OFF_SP));
    int tbz_old = e->n;
    ew(e, enc_tbz(16, 0, false, 0));           /* old=0 -> sp_el0 */
    ew(e, enc_str_x(14, 19, OFF_SYS_SP_EL1));
    int b_load = e->n;
    ew(e, enc_b(0));
    e->buf[tbz_old] = enc_tbz(16, 0, false, e->n - tbz_old);
    ew(e, enc_str_x(14, 19, OFF_SYS_SP_EL0));
    e->buf[b_load] = enc_b(e->n - b_load);
    int tbz_new = e->n;
    ew(e, enc_tbz(15, 0, false, 0));           /* new=0 -> sp_el0 */
    ew(e, enc_ldr_x(14, 19, OFF_SYS_SP_EL1));
    int b_store = e->n;
    ew(e, enc_b(0));
    e->buf[tbz_new] = enc_tbz(15, 0, false, e->n - tbz_new);
    ew(e, enc_ldr_x(14, 19, OFF_SYS_SP_EL0));
    e->buf[b_store] = enc_b(e->n - b_store);
    ew(e, enc_str_x(14, 19, OFF_SP));
    ew(e, enc_str_x(15, 19, OFF_SYS_SPSEL));
    e->buf[cbz_idx] = enc_cbz(13, false, true, e->n - cbz_idx);
}

/* ---- system-mode memory sequences (Phase 4) ----
 * Guest VA in x13, host address out in x14. Inline software TLB
 * (SYS_DESIGN.md section 2): direct-mapped host-pointer entries,
 * tag = VA page, class = (ASID<<1)|EL in x22, TLB base in x21.
 * Any miss / crossing / alignment / permission failure branches to a
 * pending slow stub (DBT_KIND_SYS_MEM): the dispatcher walks and
 * fills the TLB, or interpreter-steps the one instruction (device,
 * crossing, fault). ~17 host insns on the hit path (VA>>12 tag,
 * PF_GLOBAL entries match any ASID at the same EL; iter5:
 * 32768-entry TLB); the honest system-mode tax, still far under a
 * softmmu helper call. */
static void add_pending_sys(emit *e, int branch_idx, const dbt_decoded *d,
                            uint32_t access_size, bool force_interp) {
    uint32_t enc = access_size | (d->is_store ? 0x100u : 0) |
                   (force_interp ? 0x200u : 0);
    add_pending(e, 3, branch_idx, d->pc, enc, d->pc + 4);
}
static bool mem_prologue_sys(emit *e, const dbt_decoded *d,
                             uint32_t access_size, bool *nzcv_clobbered) {
    *nzcv_clobbered = true;
    nzcv_save_if_needed(e);
    e->host_valid = false;
    if (e->align_a || e->force_slow) {
        /* SCTLR.A=1: every access slow-paths (interpreter checks
         * element alignment precisely). LDTR/STTR likewise. */
        int bi = e->n;
        ew(e, enc_bcond(14, 0)); /* b.al slow */
        add_pending_sys(e, bi, d, access_size, true);
        ew(e, enc_mov_reg(14, 13)); /* unreachable host addr */
        e->force_slow = false;
        return true;
    }
    if (e->mem_align > 1) {
        /* Exclusives/LSE/CAS: natural alignment always required;
         * an unaligned host exclusive would fault the host. */
        unsigned lg = 31 - __builtin_clz(e->mem_align);
        ew(e, 0xF2400000u | ((lg - 1) << 10) | (13 << 5) | 31);
        int bi = e->n;
        ew(e, enc_bcond(1, 0)); /* b.ne slow */
        add_pending_sys(e, bi, d, access_size, true);
        e->mem_align = 0;
    }
    if (!e->mmu_on) {
        /* PA = VA: RAM range check against runtime slots, else slow
         * (device bus access / external abort via interpreter). */
        ew(e, enc_ldur_x(15, 19, DBT_RT_RAM_BASE));
        ew(e, enc_sub_reg(15, 13, 15));
        ew(e, enc_ldur_x(16, 19, DBT_RT_RAM_SIZE));
        ew(e, enc_sub_imm(16, 16, (int)access_size, 0));
        ew(e, enc_cmp_reg(15, 16));
        int bi = e->n;
        ew(e, enc_bcond(8, 0)); /* b.hi slow */
        add_pending_sys(e, bi, d, access_size, false);
        ew(e, enc_add_reg(14, 15, 20));
        return true;
    }
    /* Page-crossing check: (va & 0xfff) > 4096-access -> slow. */
    ew(e, 0x92400000u | (11 << 10) | (13 << 5) | 15); /* and x15,x13,#0xfff */
    ew(e, 0xF100001Fu | ((4096 - access_size) << 10) | (15 << 5));
    int bi = e->n;
    ew(e, enc_bcond(8, 0));
    add_pending_sys(e, bi, d, access_size, false);
    /* TLB index + entry pointer in x15; page number in x16 (tag). */
    ew(e, 0xD34CFD80u | (13 << 5) | 16);               /* lsr x16,x13,#12 */
    /* and x15,x16,#32767 (bitmask imm N=1,immr=0,imms=14) */
    ew(e, 0x92400000u | (14 << 10) | (16 << 5) | 15);
    ew(e, 0xD37BE800u | (15 << 5) | 15);               /* lsl x15,#5 */
    ew(e, enc_add_reg(15, 15, 21));
    /* Tag: VA page number. */
    ew(e, enc_ldr_x(14, 15, 0));
    ew(e, enc_cmp_reg(14, 16));
    bi = e->n;
    ew(e, enc_bcond(1, 0)); /* b.ne slow */
    add_pending_sys(e, bi, d, access_size, false);
    /* Host page + flags in x14 (needed for the global test). */
    ew(e, enc_ldr_x(14, 15, 8));
    /* Class: exact (ASID<<1)|EL match is the fast path (ldr/eor/cbz,
     * same count as the old ldr/cmp/b.ne). A PF_GLOBAL entry (nG=0,
     * e.g. kernel TTBR1 pages) also matches any ASID at the same EL:
     * context switches no longer refill kernel TLB entries. */
    ew(e, enc_ldr_x(16, 15, 16));
    ew(e, 0xCA000000u | (22 << 16) | (16 << 5) | 16);  /* eor x16,x16,x22 */
    int ok_idx = e->n;
    ew(e, enc_cbz(16, false, true, 0));                /* cbz x16,ok */
    ew(e, 0xF240001Fu | (16 << 5));                    /* tst x16,#1 (EL) */
    bi = e->n;
    ew(e, enc_bcond(1, 0)); /* b.ne slow: EL differs */
    add_pending_sys(e, bi, d, access_size, false);
    ew(e, 0xF27C001Fu | (14 << 5));                    /* tst x14,#0x10 GLOBAL */
    bi = e->n;
    ew(e, enc_bcond(0, 0)); /* b.eq slow: ASID differs, not global */
    add_pending_sys(e, bi, d, access_size, false);
    e->buf[ok_idx] = enc_cbz(16, false, true, e->n - ok_idx);
    /* Permission flag test. */
    if (d->is_store) {
        ew(e, 0xF240001Fu | (14 << 5));                /* tst x14,#1 W */
        bi = e->n;
        ew(e, enc_bcond(0, 0)); /* b.eq slow */
        add_pending_sys(e, bi, d, access_size, false);
    } else if (e->el == 0) {
        ew(e, 0xF27F001Fu | (14 << 5));                /* tst x14,#2 USER */
        bi = e->n;
        ew(e, enc_bcond(0, 0));
        add_pending_sys(e, bi, d, access_size, false);
    }
    ew(e, 0x927BE800u | (14 << 5) | 14);               /* bic x14,#0x1f */
    ew(e, 0x92400000u | (11 << 10) | (13 << 5) | 16);  /* and x16,x13,#0xfff */
    ew(e, 0xAA000000u | (16 << 16) | (14 << 5) | 14);  /* orr x14,x14,x16 */
    return true;
}

/* ---- memory access sequences ----
 * Guest address in x13 on entry. Bounds check + host address in x14.
 * EL0 register contract: x20 = host-guest delta, x21 = bounds limit
 * (guest_size-64 conservative when interp slow path linked, else
 * guest_size), x22 = guest_base.
 *
 * Conservative check (interp linked, access <= 64): one compare
 * offset <= guest_size-64 proves a 64B window in-bounds; failure
 * exits DBT_KIND_MEM_SLOW and the dispatcher interpreter-steps the
 * one insn precisely (valid last-64B access or true fault, exact
 * dest/writeback/NZCV/fault_addr). Exclusives/LSE/CAS/CASP are
 * excluded (exclusive-monitor coherence between slow/fast paths).
 * Power-of-two guest_size: flag-free form
 *   sub x15,x13,x22; add x16,x15,#63; orr x16,x16,x15;
 *   and x16,x16,#~(size-1); cbnz x16,slow; add x14,x13,x20
 * (orr folds the offset sign bit in: a small negative offset would
 * otherwise wrap offset+63 back into range and pass).
 * so host NZCV stays == guest NZCV across the access (no mrs/msr,
 * back-edge exits become direct-chain eligible). SMC check is
 * likewise flag-free (sub + tbnz sign bit) for pow2 windows.
 * Returns false if the access can never succeed (size > guest
 * window): a precise fault stub has been emitted inline and the
 * block must end. nzcv_clobbered reports flag clobber. */
static bool mem_conservative_ok(const emit *e, const dbt_decoded *d,
                                uint32_t access_size) {
    if (!dbt_interp_step) return false;
    if (e->ctx->cfg.guest_size <= 64 || access_size > 64) return false;
    switch (d->kind) {
    case K_EXCLUSIVE: case K_LSE: case K_CAS: case K_CASP:
        return false;
    default:
        return true;
    }
}
static bool mem_pow2(const emit *e) {
    uint64_t sz = e->ctx->cfg.guest_size;
    return sz >= 64 && (sz & (sz - 1)) == 0;
}

/* ---- Build 16 win 3: proof-window lookahead ----
 * Pure predicate: does this insn write guest reg g? Mirrors
 * apply_writes exactly (including its note_write(31) shapes for
 * rd=31 and the default note_write_all kinds, which report true
 * for every g). Keep in sync with apply_writes. */
static bool insn_writes_reg(const dbt_decoded *d, int g) {
    uint32_t insn = d->insn;
    int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
    switch (d->kind) {
    case K_HINT: case K_BARRIER: case K_CCMP: case K_FP_CMP:
    case K_BCOND: case K_CBZ: case K_TBZ:
    case K_FP1: case K_FP2: case K_FP3: case K_FP_IMM: case K_FP_CSEL:
    case K_SIMD_MODIMM: case K_SIMD_3SAME: case K_SIMD_2MISC:
    case K_SIMD_SHIFTIMM: case K_SIMD_ACROSS: case K_SIMD_EXT:
    case K_SIMD_PERMUTE: case K_SIMD_3DIFF: case K_SIMD_BYELEM:
    case K_SIMD_CRYPTO: case K_SIMD_EXTRA:
    case K_DC_ZVA:
        return false; /* no GP write */
    case K_LDAPUR:
        return !d->is_store && rd == g;
    case K_ADR: case K_MOVE_WIDE: case K_BITFIELD: case K_EXTR:
    case K_DP_LOGICAL_SHIFT: case K_DP_ADDSUB_SHIFT: case K_ADC_SBC:
    case K_CSEL: case K_DP1: case K_DP2: case K_DP3:
    case K_ADD_SUB_IMM: case K_DP_ADDSUB_EXT: case K_LOGICAL_IMM:
    case K_LSE:
        return rd == g;
    case K_LDST_SINGLE: {
        int form = F(insn, 25, 24);
        bool wb = form != 1 && !BIT(insn, 21) &&
                  (F(insn, 11, 10) == 1 || F(insn, 11, 10) == 3);
        return (!d->is_store && !BIT(insn, 26) && rd == g) ||
               (wb && rn == g);
    }
    case K_LDST_PAIR: {
        int mode = F(insn, 24, 23);
        return (BIT(insn, 22) && !BIT(insn, 26) &&
                (rd == g || F(insn, 14, 10) == g)) ||
               ((mode == 1 || mode == 3) && rn == g);
    }
    case K_LDST_LITERAL:
        return !BIT(insn, 26) && rd == g;
    case K_EXCLUSIVE:
        if (BIT(insn, 22))
            return rd == g || (BIT(insn, 21) && F(insn, 14, 10) == g);
        return F(insn, 20, 16) == g; /* status Rs */
    case K_CAS:
        return F(insn, 20, 16) == g;
    case K_CASP:
        return F(insn, 20, 16) == g || F(insn, 20, 16) + 1 == g;
    case K_SIMD_LDST_MULTI: case K_SIMD_LDST_SINGLE:
        return BIT(insn, 23) && rn == g; /* post-index wb */
    case K_FP_CONVERT: {
        int opc = F(insn, 18, 16);
        return (opc <= 1 || opc == 4 || opc == 5 || opc == 6) &&
               rd == g;
    }
    case K_SIMD_COPY: {
        int imm4 = F(insn, 14, 11);
        return !BIT(insn, 29) && (imm4 == 5 || imm4 == 7) && rd == g;
    }
    case K_MRS_MSR: {
        if (BIT(insn, 21) && rd == g) return true; /* mrs */
        uint32_t sys = insn & 0xFFFFFFE0u;
        return g == 31 &&
               (sys == 0xD5184100u || sys == 0xD51C4100u ||
                sys == 0xD5184200u ||
                (insn & 0xFFFFFE1Fu) == 0xD500401Fu);
    }
    case K_B_BL:
        return BIT(insn, 31) && g == 30;
    case K_BR_BLR_RET:
        return (insn & 0xFFFFFC1Fu) == 0xD63F0000u && g == 30;
    default:
        return true; /* note_write_all kinds: stop */
    }
}
/* Future imm-offset single/pair on base rn: access end offset. */
static bool future_imm_access(const dbt_decoded *d, int rn,
                              int64_t *end) {
    uint32_t insn = d->insn;
    if (F(insn, 9, 5) != rn) return false;
    if (d->kind == K_LDST_SINGLE) {
        int size = F(insn, 31, 30), v = BIT(insn, 26);
        int opc = F(insn, 23, 22), form = F(insn, 25, 24);
        if (!v && opc == 2 && size == 3) return false; /* prfm */
        int scale = v ? (opc >= 2 ? 4 : size) : size;
        int64_t off;
        if (form == 1) off = (int64_t)F(insn, 21, 10) << scale;
        else if (!BIT(insn, 21)) {
            int imm9 = (int)((int32_t)(insn << 11) >> 23);
            off = F(insn, 11, 10) == 1 ? 0 : imm9; /* post: addr=rn */
        } else return false; /* reg-offset */
        *end = off + (int64_t)(1u << scale);
        return true;
    }
    if (d->kind == K_LDST_PAIR) {
        int opc = F(insn, 31, 30), v = BIT(insn, 26);
        int mode = F(insn, 24, 23);
        int scale = v ? (opc == 0 ? 2 : opc == 1 ? 3 : 4)
                      : (opc == 2 ? 3 : 2);
        int imm7 = (int)((int32_t)(insn << 10) >> 25);
        int64_t off = mode == 1 ? 0 : (int64_t)imm7 << scale;
        *end = off + (int64_t)(2u << scale);
        return true;
    }
    return false;
}
/* Scan future insns from `start`: needed = max(end - cur_off)
 * over imm-offset single/pair accesses on rn, until rn is written
 * (a same-base access is collected first, then the scan stops:
 * load dest / writeback change the base after the access), a
 * terminal insn, or a note_write_all kind. */
static int64_t lookahead_needed(const emit *e, int rn, int64_t cur_off,
                                int start) {
    int64_t needed = 0;
    if (!e->dec) return 0;
    for (int j = start; j < e->dec_n; j++) {
        const dbt_decoded *d = &e->dec[j];
        int64_t end;
        if (future_imm_access(d, rn, &end)) {
            if (end - cur_off > needed) needed = end - cur_off;
            if (insn_writes_reg(d, rn) || d->terminal) break;
            continue;
        }
        if (d->terminal || insn_writes_reg(d, rn)) break;
    }
    return needed;
}
/* Window hint for a conservative check at cur_off: widen the
 * default window to cover lookahead accesses, cap 512. Gates:
 * needed > default, rn not frame/stack (29/31 keep exact-ish
 * windows so frames at the guest top never slow-replay),
 * conservative slow path available, guest > 1KiB (window must
 * leave a usable limit), and the current insn(s) must not write
 * rn (apply_writes would kill the recorded proof at once).
 * Record width stays e->mem_window (what the prologue actually
 * proved), never this hint. */
static uint32_t proof_window_hint(emit *e, const dbt_decoded *d,
                                  int rn, int64_t cur_off,
                                  uint32_t access, uint32_t deflt,
                                  int start, bool cur_writes_rn) {
    if (!DBT_PROOF_LOOKAHEAD || cur_writes_rn || rn == 29 ||
        rn == 31 || e->ctx->cfg.guest_size <= 1024 ||
        !mem_conservative_ok(e, d, access))
        return deflt;
    int64_t needed = lookahead_needed(e, rn, cur_off, start);
    if (needed <= (int64_t)deflt) return deflt;
    return needed > 512 ? 512 : (uint32_t)needed;
}
static bool mem_prologue(emit *e, const dbt_decoded *d, uint32_t access_size,
                         bool *nzcv_clobbered) {
    if (e->sys) return mem_prologue_sys(e, d, access_size, nzcv_clobbered);
    dbt_ctx *ctx = e->ctx;
    e->mem_window = access_size;
    e->mem_off_valid = false;
    bool wrap = ctx->cfg.wrap_mask_memory &&
                ctx->cfg.guest_size != 0 &&
                (ctx->cfg.guest_size & (ctx->cfg.guest_size - 1)) == 0;
    if (wrap) {
        *nzcv_clobbered = false; /* SMC epilogue is flag-free (pow2) */
        uint64_t mask = ctx->cfg.guest_size - 1;
        if (mask != ~0ull) {
            int k = 63 - __builtin_clzll(mask);
            int bits = k + 1;
            int esize = 2;
            while (esize <= bits) esize <<= 1;
            uint32_t n, imms;
            if (esize == 64) { n = 1; imms = bits - 1; }
            else {
                n = 0;
                imms = (bits - 1) | (~(esize - 1) & 0x3F);
            }
            ew(e, 0x92000000u | (n << 22) | (imms << 10) | (13 << 5) | 14);
        } else {
            ew(e, enc_mov_reg(14, 13));
        }
        if (ctx->cfg.guest_base != 0) ew(e, enc_add_reg(14, 14, 22));
        ew(e, enc_add_reg(14, 14, 20)); /* + delta = host RAM + masked */
        return true;
    }
    if (access_size > ctx->cfg.guest_size) {
        canonicalize_inline(e);
        ew(e, enc_str_x(13, 19, OFF_FAULT));
        emit_exit_body(e, d->pc, DBT_TRAP_MEM_FAULT, (int64_t)d->insn,
                       !e->host_valid);
        return false;
    }
    e->stat_mem_checks++;
    uint32_t window = e->mem_window_hint ? e->mem_window_hint
                      : access_size < 16 ? access_size : 64;
    e->mem_window_hint = 0;
    bool conservative = mem_conservative_ok(e, d, access_size);
    /* Build 7 (crc32 regression): the flag-free pow2 check
     * (add/orr/and/cbnz) is 2 host insns longer per access than
     * cmp/b.hi and lengthens the address->load dependency chain;
     * on crc32 (2 reg-offset loads/iter, NZCV live across both)
     * it cost +37% on device despite better static ratio.
     * cmp form + lazy mrs/msr (once per mem run) is shorter and
     * the mrs/msr sit off the load critical path. */
    bool flagfree = false;
    /* x15 = offset = addr - guest_base (kept for SMC reuse). */
    if (ctx->cfg.guest_base != 0) ew(e, enc_sub_reg(15, 13, 22));
    else ew(e, enc_mov_reg(15, 13));
    e->mem_off_valid = true;
    int branch_idx;
    if (flagfree) {
        *nzcv_clobbered = false;
        int k = __builtin_ctzll(ctx->cfg.guest_size); /* size = 2^k */
        ew(e, enc_add_imm(16, 15, (int)window - 1, 0));
        ew(e, 0xAA000000u | (15 << 16) | (16 << 5) | 16); /* orr sign */
        /* and x16,x16,#~(size-1): logical imm, ones in bits [63:k] */
        ew(e, 0x92000000u | (1u << 22) |
              ((uint32_t)((64 - k) & 63) << 16) |
              ((uint32_t)(63 - k) << 10) | (16 << 5) | 16);
        branch_idx = e->n;
        ew(e, enc_cbz(16, true, true, 0)); /* cbnz x16, slow */
        if (e->combine_pending) e->combine_pending = false;
        add_pending(e, 4, branch_idx, d->pc, access_size, d->pc + 4);
        e->pending[e->n_pending - 1].is_store_c = d->is_store;
        e->pending[e->n_pending - 1].branch_kind = 1;
        e->pending[e->n_pending - 1].nzcv_restore = !e->host_valid;
        e->mem_window = window;
    } else if (conservative) {
        *nzcv_clobbered = true;
        nzcv_save_if_needed(e);
        if (window < 64) {
            ew(e, enc_add_imm(16, 21, 64 - (int)window, 0));
            ew(e, enc_cmp_reg(15, 16)); /* offset vs size-window */
        } else if (window > 64) {
            /* quad combine window 128: limit = size-window =
             * x21 - (window-64); add-imm cannot encode negative. */
            ew(e, enc_sub_imm(16, 21, (int)window - 64, 0));
            ew(e, enc_cmp_reg(15, 16));
        } else {
            ew(e, enc_cmp_reg(15, 21)); /* offset vs size-64 */
        }
        branch_idx = e->n;
        ew(e, enc_bcond(8, 0)); /* b.hi slow */
        if (e->combine_pending) e->combine_pending = false;
        add_pending(e, 4, branch_idx, d->pc, access_size, d->pc + 4);
        e->pending[e->n_pending - 1].is_store_c = d->is_store;
        e->mem_window = window;
        e->host_valid = false;
    } else {
        *nzcv_clobbered = true;
        nzcv_save_if_needed(e);
        /* Exact limit = size-access. x21 is size-64 when the interp
         * slow path is linked (conservative mode) else size. */
        if (access_size > 64)
            emit_mov_imm64(e, 16, ctx->cfg.guest_size - access_size);
        else if (dbt_interp_step && ctx->cfg.guest_size > 64)
            ew(e, enc_add_imm(16, 21, 64 - (int)access_size, 0));
        else
            ew(e, enc_sub_imm(16, 21, (int)access_size, 0));
        ew(e, enc_cmp_reg(15, 16));
        branch_idx = e->n;
        ew(e, enc_bcond(8, 0)); /* b.hi fault */
        if (e->combine_pending) {
            add_pending(e, 2, branch_idx, d->pc, access_size / 2,
                        d->pc + 4);
            e->combine_pending = false;
        } else {
            add_pending(e, 0, branch_idx, d->pc, access_size, d->pc + 4);
        }
        e->host_valid = false;
    }
    if (!e->mem_reg_offset)
        ew(e, enc_add_reg(14, 13, 20)); /* host = guest + delta */
    return true;
}

/* Bounds-proven prologue: access proven inside the window (const
 * address or range proof), so host = guest + delta in one insn and
 * no NZCV clobber. */
static void mem_prologue_proven(emit *e) {
    e->mem_window_hint = 0;
    e->stat_mem_proven++;
    e->mem_off_valid = false;
    e->mem_window = 0;
    if (!e->mem_reg_offset) ew(e, enc_add_reg(14, 13, 20));
}

/* After access + writeback + dest commit: SMC span check for stores.
 * EL0 pow2: flag-free sub/tbnz against span-end offset, reusing the
 * bounds offset in x15 when the prologue left it there. Stores below
 * smc_lo false-positive into the SMC exit; dispatcher checks
 * page_refs and resumes without invalidating. NZCV restore is lazy
 * (x17) only when a compare actually clobbered flags. */
static void mem_epilogue_smc(emit *e, const dbt_decoded *d,
                             uint32_t access_size, bool nzcv_clobbered,
                             bool nzcv_live_after, int smc_status_reg,
                             bool smc_skip);
static void mem_epilogue(emit *e, const dbt_decoded *d, uint32_t access_size,
                         bool nzcv_clobbered, bool nzcv_live_after,
                         int smc_status_reg) {
    mem_epilogue_smc(e, d, access_size, nzcv_clobbered, nzcv_live_after,
                     smc_status_reg, false);
}
static void mem_epilogue_smc(emit *e, const dbt_decoded *d,
                             uint32_t access_size, bool nzcv_clobbered,
                             bool nzcv_live_after, int smc_status_reg,
                             bool smc_skip) {
    if (d->is_store && !smc_skip && e->sys) {
        int done_branch = -1;
        if (smc_status_reg >= 0) {
            int cbz_idx = e->n;
            ew(e, enc_cbz(smc_status_reg, false, false, 0));
            done_branch = e->n;
            ew(e, enc_b(0));
            e->buf[cbz_idx] = enc_cbz(smc_status_reg, false, false,
                                      e->n - cbz_idx);
        }
        uint64_t next_pc = e->smc_next_override
                               ? e->smc_next_override : d->pc + 4;
        e->smc_next_override = 0;
        if (e->ctx->page_code) {
            /* Per-page code bitmap, flag-free (5 host insns).
             * x20 = RAM host base (trampoline/dispatcher), x14 =
             * host store addr. The prologue guarantees x14 is in
             * RAM: MMU-on TLB fill only maps RAM pages and
             * slow-paths page-crossing accesses, MMU-off
             * range-checks offset+access <= ram_size. So the page
             * index is < n_pages; a crossing MMU-off store also
             * checks page+1 (the [n_pages] sentinel byte is 1, so
             * a store reaching RAM end still exits). The span
             * check this replaces covered all RAM once kernel+user
             * code was translated: ~every store exited. */
            ew(e, enc_sub_reg(15, 14, 20));            /* PA offset */
            ew(e, 0xD34CFD80u | (15 << 5) | 15);       /* lsr x15,#12 */
            ew(e, enc_ldur_x(16, 19, DBT_RT_SMC_BITMAP));
            /* ldrb w16,[x16,x15] (assembler-verified) */
            ew(e, 0x38606800u | (15 << 16) | (16 << 5) | 16);
            int branch_idx = e->n;
            ew(e, enc_cbz(16, true, true, 0)); /* cbnz x16,smc */
            add_pending(e, 1, branch_idx, d->pc, access_size,
                        next_pc);
            e->pending[e->n_pending - 1].branch_kind = 1;
            e->pending[e->n_pending - 1].nzcv_restore =
                !e->host_valid; /* flag-free: flags untouched */
            if (!e->mmu_on && access_size > 1) {
                /* MMU-off only: access may cross into page+1
                 * (MMU-on prologue slow-paths crossing). x16 was
                 * clobbered by the ldrb, reload the bitmap base. */
                ew(e, enc_add_imm(15, 15, 1, 0));
                ew(e, enc_ldur_x(16, 19, DBT_RT_SMC_BITMAP));
                ew(e, 0x38606800u | (15 << 16) | (16 << 5) | 16);
                branch_idx = e->n;
                ew(e, enc_cbz(16, true, true, 0));
                add_pending(e, 1, branch_idx, d->pc, access_size,
                            next_pc);
                e->pending[e->n_pending - 1].branch_kind = 1;
                e->pending[e->n_pending - 1].nzcv_restore =
                    !e->host_valid;
            }
        } else {
            /* No bitmap (huge guest / alloc failure): span check. */
            nzcv_save_if_needed(e);
            ew(e, enc_sub_reg(15, 14, 20));            /* PA offset */
            ew(e, enc_ldur_x(16, 19, DBT_RT_SMC_LO));
            ew(e, enc_sub_reg(15, 15, 16));
            ew(e, enc_ldur_x(16, 19, DBT_RT_SMC_SPAN));
            ew(e, enc_cmp_reg(15, 16));
            int branch_idx = e->n;
            ew(e, enc_bcond(3, 0)); /* b.lo smc_stub */
            add_pending(e, 1, branch_idx, d->pc, access_size,
                        next_pc);
            e->host_valid = false;
        }
        if (done_branch >= 0)
            e->buf[done_branch] = enc_b(e->n - done_branch);
    } else if (d->is_store && !smc_skip) {
        e->stat_smc_checks++;
        int done_branch = -1;
        if (smc_status_reg >= 0) {
            int cbz_idx = e->n;
            ew(e, enc_cbz(smc_status_reg, false, false, 0));
            done_branch = e->n;
            ew(e, enc_b(0));
            e->buf[cbz_idx] = enc_cbz(smc_status_reg, false, false,
                                      e->n - cbz_idx);
        }
        bool restore = !e->host_valid; /* flags in x17, not host */
        int branch_idx;
        if (mem_pow2(e)) {
            /* Flag-free (build 14): addr < span_end (absolute VA in
             * the SMC_END slot) <=> addr-span_end < 0. x13 holds the
             * guest store address at every epilogue call site.
             * Proven stores save the old offset recompute: 4->3. */
            ew(e, enc_ldur_x(16, 19, DBT_RT_SMC_END));
            ew(e, enc_sub_reg(16, 13, 16));
            branch_idx = e->n;
            ew(e, enc_tbz(16, 63, true, 0)); /* tbnz x16,#63,smc */
            add_pending(e, 1, branch_idx, d->pc, access_size,
                        e->smc_next_override ? e->smc_next_override
                                             : d->pc + 4);
            e->pending[e->n_pending - 1].branch_kind = 2;
            e->pending[e->n_pending - 1].nzcv_restore = restore;
        } else {
            nzcv_save_if_needed(e);
            if (e->mem_off_valid) {
                ew(e, enc_ldur_x(16, 19, DBT_RT_SMC_END));
                ew(e, enc_cmp_reg(13, 16)); /* addr vs absolute end */
            } else {
                ew(e, enc_ldp_x(15, 16, 19, DBT_RT_SMC_LO));
                ew(e, enc_sub_reg(15, 13, 15));
                ew(e, enc_cmp_reg(15, 16));
            }
            branch_idx = e->n;
            ew(e, enc_bcond(3, 0)); /* b.lo smc_stub */
            add_pending(e, 1, branch_idx, d->pc, access_size,
                        e->smc_next_override ? e->smc_next_override
                                             : d->pc + 4);
            e->host_valid = false;
        }
        e->smc_next_override = 0;
        if (done_branch >= 0)
            e->buf[done_branch] = enc_b(e->n - done_branch);
    }
    (void)nzcv_live_after;
    if (nzcv_clobbered) e->host_valid = false; /* x17 holds guest NZCV */
}

/* Load guest base register into x13. */
static void load_base_x13(emit *e, int rn) {
    int slot = rn >= 14 ? cache_slot_of(e, rn) : -1;
    if (slot >= 0) {
        cache_ensure(e, slot);
        ew(e, enc_mov_reg(13, cache_host(slot)));
        e->cache_inuse[slot] = false; /* addr copied; slot evictable */
        return;
    }
    if (rn == 31) {
        ew(e, enc_ldr_x(13, 19, OFF_SP));
        if (e->sys && e->sa) {
            /* SP alignment fault (EC 0x26) via slow path. */
            nzcv_save_if_needed(e);
            ew(e, 0xF2400000u | (3 << 10) | (13 << 5) | 31);
            int bi = e->n;
            ew(e, enc_bcond(1, 0));
            dbt_decoded tmp = {0};
            tmp.pc = e->cur_pc; tmp.insn = e->cur_insn;
            tmp.is_store = true;
            add_pending_sys(e, bi, &tmp, 8, true);
            e->host_valid = false;
        }
        return;
    }
    else if (host_of(e, rn) >= 0) ew(e, enc_mov_reg(13, host_of(e, rn)));
    else ew(e, enc_ldr_x(13, 19, OFF_X(rn)));
}
/* x13 = guest base + offset in one insn when base is pinned
 * (add x13, pin, #off) instead of mov + add. */
static void load_base_offset_x13(emit *e, int rn, int64_t offset) {
    int slot = rn >= 14 ? cache_slot_of(e, rn) : -1;
    if (slot >= 0) {
        cache_ensure(e, slot);
        emit_add_imm64(e, 13, cache_host(slot), offset);
        e->cache_inuse[slot] = false; /* addr copied; slot evictable */
    } else if (rn < 31 && host_of(e, rn) >= 0) {
        emit_add_imm64(e, 13, host_of(e, rn), offset);
    } else {
        load_base_x13(e, rn);
        if (offset) emit_add_imm64(e, 13, 13, offset);
    }
}
/* Commit writeback value in host `temp` to guest base register.
 * Build 8: single/pair/frame writeback is computed into x16 AFTER
 * the access (x13 still holds the guest access address), never
 * into x12 before it -- x12 is intra-block cache slot 1 and may
 * hold a data operand of this very instruction. SIMD post-index
 * keeps the x12 convention (flushes slot 1 first). */
static void commit_writeback_from(emit *e, int rn, int temp) {
    int slot = rn >= 14 ? cache_slot_of(e, rn) : -1;
    if (slot >= 0) {
        if (cache_host(slot) != temp)
            ew(e, enc_mov_reg(cache_host(slot), temp));
        e->cache_valid[slot] = true;
        e->cache_dirty[slot] = true;
        return;
    }
    if (rn == 31) ew(e, enc_str_x(temp, 19, OFF_SP));
    else if (host_of(e, rn) >= 0) ew(e, enc_mov_reg(host_of(e, rn), temp));
    else ew(e, enc_str_x(temp, 19, OFF_X(rn)));
}
static void commit_writeback(emit *e, int rn) {
    commit_writeback_from(e, rn, 12);
}
/* Build 10: wb value = x13 + diff, computed directly into the
 * cache slot / state dest instead of via x16 temp + mov
 * (frame prologue paid mov x16,x13; mov x11,x16 per call). */
static void commit_writeback_add(emit *e, int rn, int64_t diff) {
    int slot = rn >= 14 ? cache_slot_of(e, rn) : -1;
    if (slot >= 0) {
        emit_add_imm64(e, cache_host(slot), 13, diff);
        e->cache_valid[slot] = true;
        e->cache_dirty[slot] = true;
        return;
    }
    if (diff == 0) { commit_writeback_from(e, rn, 13); return; }
    emit_add_imm64(e, 16, 13, diff);
    commit_writeback_from(e, rn, 16);
}

/* Single-register load/store. Returns false if block must end (fault
 * stub emitted inline). */
static bool emit_ldst_single(emit *e, const dbt_decoded *d,
                             bool nzcv_live_after) {
    uint32_t insn = d->insn;
    int size = F(insn, 31, 30), v = BIT(insn, 26), opc = F(insn, 23, 22);
    int form = F(insn, 25, 24), rn = F(insn, 9, 5), rt = F(insn, 4, 0);
    bool prfm = !v && opc == 2 && size == 3;
    if (prfm) { ew(e, NOP_WORD); return true; }
    int scale = v ? (opc >= 2 ? 4 : size) : size;
    uint32_t access = 1u << scale;
    bool is_store = d->is_store;
    bool writeback = false;
    int64_t offset = 0;
    int64_t wb_diff = 0; /* wb value = access addr (x13) + wb_diff */
    bool reg_offset = false;
    if (form == 1) {
        offset = (int64_t)F(insn, 21, 10) << scale;
    } else if (!BIT(insn, 21)) {
        int imm9 = (int)((int32_t)(insn << 11) >> 23); /* sext imm9 */
        int mode = F(insn, 11, 10);
        offset = imm9;
        writeback = (mode == 1 || mode == 3);
        if (mode == 1) { offset = 0; wb_diff = imm9; }
    } else {
        reg_offset = true;
    }
    /* Addr CSE: x13 already holds this guest address. */
    int addr_index = reg_offset ? F(insn, 20, 16) : -1;
    int addr_option = reg_offset ? F(insn, 15, 13) : 0;
    int addr_shift = reg_offset && BIT(insn, 12) ? scale : 0;
    bool addr_hit = !e->sys && !e->cache_off && e->addr.valid &&
        e->addr.base == rn && e->addr.index == addr_index &&
        e->addr.option == addr_option && e->addr.shift == addr_shift &&
        e->addr.offset == (reg_offset ? 0 : offset);
    if (addr_hit) {
        /* skip formation; check/epilogue/fault addr unchanged */
    } else if (form == 1 || !reg_offset) {
        load_base_offset_x13(e, rn, offset);
    } else if (reg_offset) {
        /* One ADD-extended-register (010 uxtw, 110 sxtw, 111 sxtx;
         * LDST 011 lsl/uxtx maps to shifted-register ADD lsl).
         * Was mov/mov/add (3). Encodings assembler-verified. */
        int rm = F(insn, 20, 16), option = F(insn, 15, 13);
        int shift = BIT(insn, 12) ? scale : 0;
        int idx = src_reg(e, rm, false);
        int base;
        if (host_of(e, rn) >= 0) base = host_of(e, rn);
        else { load_base_x13(e, rn); base = 13; }
        if (option == 3)
            ew(e, 0x8B000000u | (idx << 16) | (shift << 10) |
                  (base << 5) | 13); /* add x13,base,idx,lsl #shift */
        else
            ew(e, 0x8B200000u | (idx << 16) | (option << 13) |
                  (shift << 10) | (base << 5) | 13);
    }

    /* Data operand */
    dst_t dst = {0, 0, false, -1};
    int rt_host;
    if (v) {
        rt_host = v_dst(rt, 16);
        if (is_store) load_v(e, rt, rt_host);
    } else if (is_store) {
        rt_host = src_reg(e, rt, false);
    } else if (writeback && rt == rn && rt != 31) {
        rt_host = dst_reg_scratch(e, rt, &dst);
    } else {
        rt_host = dst_reg(e, rt, false, &dst);
    }

    /* Bounds/SMC proofs (Phase 2): const base address in-window, or
     * offset interval already proven for this base in this block. */
    bool proven = false, smc_skip = false;
    if (e->sys && form != 1 && !BIT(insn, 21) &&
        F(insn, 11, 10) == 2)
        e->force_slow = true; /* LDTR/STTR unprivileged view */
    if (!e->sys && !reg_offset) {
        if (rn < 31 && e->const_valid[rn]) {
            uint64_t addr = e->const_val[rn] + (uint64_t)offset;
            proven = dbt_guest_range_ok(e->ctx, addr, access);
        }
        if (!proven) proven = range_proves(e, rn, -1, 0, 0, offset, access);
        if (is_store) smc_skip = smc_proves(e, rn, -1, 0, 0, offset, access);
    } else if (!e->sys && reg_offset) {
        int rm = F(insn, 20, 16), option = F(insn, 15, 13);
        int shift = BIT(insn, 12) ? scale : 0;
        proven = range_proves(e, rn, rm, option, shift, 0, access);
        if (is_store) smc_skip = smc_proves(e, rn, rm, option, shift, 0, access);
        if (!proven && rn < 31 && e->const_valid[rn] &&
            (rm == 31 || e->const_valid[rm])) {
            uint64_t rmv = rm == 31 ? 0 : e->const_val[rm];
            uint64_t ext = option == 2 ? (uint32_t)rmv
                           : option == 6 ? (uint64_t)(int64_t)(int32_t)rmv
                                         : rmv;
            if (BIT(insn, 12)) ext <<= scale;
            proven = dbt_guest_range_ok(e->ctx,
                                        e->const_val[rn] + ext, access);
        }
        if (!proven && rn < 31 && e->const_valid[rn] && rm < 31) {
            /* V6 masked-index proof: index range from known-zero
             * bits; whole [base, base+max_off+access) must fit the
             * window. Signed extends need the sign bit known zero,
             * else the index can be negative (unbounded below). */
            uint64_t kz = e->known_zero[rm], max_idx;
            bool bounded = true;
            switch (option) {
            case 2: max_idx = ~kz & 0xFFFFFFFFull; break;      /* uxtw */
            case 6:                                            /* sxtw */
                bounded = (kz >> 31) & 1;
                max_idx = ~kz & 0x7FFFFFFFull; break;
            case 3: max_idx = ~kz; break;                      /* lsl */
            case 7:                                            /* sxtx */
                bounded = (kz >> 63) & 1;
                max_idx = ~kz & 0x7FFFFFFFFFFFFFFFull; break;
            default: bounded = false; max_idx = 0; break;
            }
            if (bounded &&
                max_idx <= (~0ull - access) >> shift)
                proven = dbt_guest_range_ok(
                    e->ctx, e->const_val[rn],
                    (max_idx << shift) + access);
        }
    } else if (!e->sys && rn < 31 && e->const_valid[rn]) {
        int rm = F(insn, 20, 16), option = F(insn, 15, 13);
        if (rm == 31 || e->const_valid[rm]) {
            uint64_t rmv = rm == 31 ? 0 : e->const_val[rm];
            uint64_t ext = option == 2 ? (uint32_t)rmv
                           : option == 6 ? (uint64_t)(int64_t)(int32_t)rmv
                                         : rmv;
            if (BIT(insn, 12)) ext <<= scale;
            proven = dbt_guest_range_ok(e->ctx,
                                        e->const_val[rn] + ext, access);
        }
    }
    bool clobbered;
    /* Build 8 R2: host register-offset [x13,x20] (guest addr +
     * delta) instead of add x14,x13,x20 + [x14]: -1 host insn per
     * single access, proven or not. EL0 non-wrap only (wrap masks
     * into x14; sys TLB path owns x14). */
    e->mem_reg_offset = !e->sys && !e->ctx->cfg.wrap_mask_memory;
    if (proven) {
        mem_prologue_proven(e);
        clobbered = is_store && !smc_skip && !mem_pow2(e);
    } else if ((e->mem_window_hint = proof_window_hint(
                    e, d, rn, offset, access,
                    (rn == 29 || rn == 31) ? access : 64,
                    e->cur_i + 1,
                    reg_offset || insn_writes_reg(d, rn))),
               !mem_prologue(e, d, access, &clobbered)) {
        e->mem_reg_offset = false;
        return false;
    }
    uint32_t host = e->mem_reg_offset
        ? (size << 30) | (7u << 27) | (v << 26) | (opc << 22) |
              (1u << 21) | (20u << 16) | (3u << 13) | (2u << 10) |
              (13 << 5) | rt_host
        : (size << 30) | (7u << 27) | (v << 26) | (1u << 24) |
              (opc << 22) | (14 << 5) | rt_host;
    e->mem_reg_offset = false;
    ew(e, host);
    if (writeback) {
        commit_writeback_add(e, rn, wb_diff);
    }
    if (v && !is_store) v_commit(e, rt, rt_host);
    if (!v && !is_store) commit_dst(e, &dst);
    /* Win 3: capture one-sidedness before the epilogue. */
    bool smc_one_sided = mem_pow2(e) || e->mem_off_valid;
    mem_epilogue_smc(e, d, access, clobbered, nzcv_live_after, -1,
                     smc_skip);
    if (!e->sys && !e->ctx->cfg.wrap_mask_memory) {
        /* Wrap-mask never proved in-bounds; recording would let a
         * later proven prologue compute an unmasked host address.
         * Conservative check proved mem_window bytes. */
        int rm = reg_offset ? F(insn, 20, 16) : -1;
        int option = reg_offset ? F(insn, 15, 13) : 0;
        int shift = reg_offset && BIT(insn, 12) ? scale : 0;
        int64_t off = reg_offset ? 0 : offset;
        if (!proven)
            range_record(e, rn, rm, option, shift, off,
                         e->mem_window ? e->mem_window : access);
        if (is_store && !smc_skip)
            smc_record(e, rn, rm, option, shift, off,
                       access <= 64 ? 64 : access, smc_one_sided);
    }
    if (!e->sys && !e->cache_off && !writeback) {
        e->addr.valid = true;
        e->addr.base = rn; e->addr.index = addr_index;
        e->addr.option = addr_option; e->addr.shift = addr_shift;
        e->addr.offset = reg_offset ? 0 : offset;
    } else if (writeback) {
        e->addr.valid = false; /* apply_writes kills via rn anyway */
    }
    return true;
}

static bool emit_ldst_pair(emit *e, const dbt_decoded *d,
                           bool nzcv_live_after) {
    uint32_t insn = d->insn;
    int opc = F(insn, 31, 30), v = BIT(insn, 26), mode = F(insn, 24, 23);
    int l = BIT(insn, 22), rt2 = F(insn, 14, 10), rn = F(insn, 9, 5);
    int rt = F(insn, 4, 0);
    int scale = v ? (opc == 0 ? 2 : opc == 1 ? 3 : 4)
                  : (opc == 2 ? 3 : 2);
    uint32_t access = 2u << scale;
    int imm7 = (int)((int32_t)(insn << 10) >> 25); /* sext imm7 */
    int64_t offset = (int64_t)imm7 << scale;
    bool writeback = (mode == 1 || mode == 3);
    int64_t pair_access_off = mode == 1 ? 0 : offset;
    bool addr_hit = !e->sys && !e->cache_off && e->addr.valid &&
        e->addr.base == rn && e->addr.index == -1 &&
        e->addr.offset == pair_access_off;
    if (!addr_hit) load_base_offset_x13(e, rn, pair_access_off);

    dst_t d1 = {0, 0, false, -1}, d2 = {0, 0, false, -1};
    int rt_host, rt2_host;
    if (v) {
        if (l && rt == rt2) { rt_host = 16; rt2_host = 17; }
        else { rt_host = v_dst(rt, 16); rt2_host = v_dst(rt2, 17); }
        if (!l) { load_v(e, rt, rt_host); load_v(e, rt2, rt2_host); }
    } else if (!l) {
        rt_host = src_reg(e, rt, false);
        rt2_host = rt2 == rt ? rt_host : src_reg(e, rt2, false);
    } else {
        bool conflict = writeback && rn != 31 && (rt == rn || rt2 == rn);
        rt_host = conflict ? dst_reg_scratch(e, rt, &d1)
                           : dst_reg(e, rt, false, &d1);
        rt2_host = conflict ? dst_reg_scratch(e, rt2, &d2)
                            : dst_reg(e, rt2, false, &d2);
    }
    int64_t access_off = mode == 1 ? 0 : offset;
    bool proven = false, smc_skip = false;
    if (!e->sys && rn < 31 && e->const_valid[rn])
        proven = dbt_guest_range_ok(
            e->ctx, e->const_val[rn] + (uint64_t)access_off, access);
    if (!e->sys && !proven) proven = range_proves(e, rn, -1, 0, 0, access_off, access);
    if (!e->sys && !l) smc_skip = smc_proves(e, rn, -1, 0, 0, access_off, access);
    bool clobbered;
    if (proven) {
        mem_prologue_proven(e);
        clobbered = !l && !smc_skip && !mem_pow2(e);
    } else if ((e->mem_window_hint = proof_window_hint(
                    e, d, rn, access_off, access,
                    (rn == 29 || rn == 31) ? access : 64,
                    e->cur_i + 1, insn_writes_reg(d, rn))),
               !mem_prologue(e, d, access, &clobbered)) {
        return false;
    }
    uint32_t host = (opc << 30) | (5u << 27) | (v << 26) | (2u << 23) |
                    (l << 22) | (rt2_host << 10) | (14 << 5) | rt_host;
    ew(e, host);
    if (writeback) {
        commit_writeback_add(e, rn, mode == 1 ? offset : 0);
    }
    if (v && l) { store_v(e, rt, rt_host); store_v(e, rt2, rt2_host); }
    if (!v && l) { commit_dst(e, &d1); commit_dst(e, &d2); }
    bool smc_one_sided = mem_pow2(e) || e->mem_off_valid;
    mem_epilogue_smc(e, d, access, clobbered, nzcv_live_after, -1,
                     smc_skip);
    if (!e->sys && !e->ctx->cfg.wrap_mask_memory && !proven)
        range_record(e, rn, -1, 0, 0, access_off,
                     e->mem_window ? e->mem_window : access);
    /* Wrap guard aligned with single (win 3): never record an SMC
     * proof for a masked store. */
    if (!l && !smc_skip && !e->sys && !e->ctx->cfg.wrap_mask_memory)
        smc_record(e, rn, -1, 0, 0, access_off,
                   access <= 64 ? 64 : access, smc_one_sided);
    if (!e->sys && !e->cache_off && !writeback) {
        e->addr.valid = true;
        e->addr.base = rn; e->addr.index = -1;
        e->addr.option = 0; e->addr.shift = 0;
        e->addr.offset = access_off;
    } else if (writeback) e->addr.valid = false;
    return true;
}

static bool emit_ldst_literal(emit *e, const dbt_decoded *d) {
    uint32_t insn = d->insn;
    int opc = F(insn, 31, 30), v = BIT(insn, 26), rt = F(insn, 4, 0);
    if (!v && opc == 3) { ew(e, NOP_WORD); return true; } /* prfm */
    uint32_t access = v ? (opc == 0 ? 4 : opc == 1 ? 8 : 16)
                        : (opc == 0 ? 4 : 8);
    if (e->sys) {
        emit_mov_imm64(e, 13, d->target);
        bool clobbered;
        if (!mem_prologue(e, d, access, &clobbered)) return false;
        dst_t dst = {0, 0, false, -1};
        int rt_host = v ? v_dst(rt, 16) : dst_reg(e, rt, false, &dst);
        int size, hopc;
        if (v) {
            if (opc == 2) { size = 0; hopc = 3; }
            else { size = opc == 0 ? 2 : 3; hopc = 1; }
        } else {
            size = opc == 1 ? 3 : 2;
            hopc = opc == 2 ? 2 : 1;
        }
        ew(e, (size << 30) | (7u << 27) | (v << 26) | (1u << 24) |
              (hopc << 22) | (14 << 5) | rt_host);
        if (v) v_commit(e, rt, rt_host);
        else commit_dst(e, &dst);
        return true;
    }
    if (!dbt_guest_range_ok(e->ctx, d->target, access)) {
        emit_trap_stub(e, DBT_TRAP_MEM_FAULT, d->pc, insn, true, d->target);
        return false;
    }
    int64_t off = (int64_t)(d->target - e->ctx->cfg.guest_base);
    emit_mov_imm64(e, 14, (uint64_t)(uintptr_t)e->ctx->cfg.guest_mem +
                          (uint64_t)off); /* host addr, proven in-window */
    dst_t dst = {0, 0, false, -1};
    int rt_host = v ? v_dst(rt, 16) : dst_reg(e, rt, false, &dst);
    int size, hopc;
    if (v) {
        if (opc == 2) { size = 0; hopc = 3; }       /* ldr q */
        else { size = opc == 0 ? 2 : 3; hopc = 1; } /* ldr s/d */
    } else {
        /* LDRSW is size=10/opc=10 in the unsigned-imm encoding;
         * size=11/opc=10 is PRFM (no dest write). LDR W is
         * size=10/opc=01, LDR X size=11/opc=01. */
        size = opc == 1 ? 3 : 2;
        hopc = opc == 2 ? 2 : 1;                    /* ldrsw / ldr w/x */
    }
    ew(e, (size << 30) | (7u << 27) | (v << 26) | (1u << 24) |
          (hopc << 22) | (14 << 5) | rt_host);
    if (v) v_commit(e, rt, rt_host);
    else commit_dst(e, &dst);
    return true;
}

static bool emit_exclusive(emit *e, const dbt_decoded *d,
                           bool nzcv_live_after) {
    uint32_t insn = d->insn;
    int size = F(insn, 31, 30), l = BIT(insn, 22), o1 = BIT(insn, 21);
    int rs = F(insn, 20, 16), rt2 = F(insn, 14, 10), rn = F(insn, 9, 5);
    int rt = F(insn, 4, 0);
    bool pair = o1 != 0;
    uint32_t access = pair ? (size == 2 ? 8u : 16u) : (1u << size);
    if (e->sys) e->mem_align = access;
    load_base_x13(e, rn);
    dst_t d1 = {0, 0, false, -1}, d2 = {0, 0, false, -1}, ds = {0, 0, false, -1};
    int rt_host, rt2_host = 31, rs_host = 31;
    if (l) {
        rt_host = dst_reg(e, rt, false, &d1);
        if (pair) rt2_host = dst_reg(e, rt2, false, &d2);
    } else {
        rt_host = src_reg(e, rt, false);
        if (pair) rt2_host = src_reg(e, rt2, false);
        if (rs != 31) rs_host = dst_reg(e, rs, false, &ds);
    }
    bool clobbered;
    if (!mem_prologue(e, d, access, &clobbered)) return false;
    uint32_t host = set_field(insn, 9, 5, 14);
    host = set_field(host, 4, 0, rt_host);
    if (pair) host = set_field(host, 14, 10, rt2_host);
    if (!l && rs != 31) host = set_field(host, 20, 16, rs_host);
    ew(e, host);
    if (l) {
        commit_dst(e, &d1);
        if (pair) commit_dst(e, &d2);
    } else if (rs != 31) {
        commit_dst(e, &ds);
    }
    /* SMC check only when the store actually happened (status==0);
     * STLR has no status and always stores. */
    int smc_status = (!l && rs != 31) ? rs_host : -1;
    mem_epilogue(e, d, access, clobbered, nzcv_live_after, smc_status);
    return true;
}

static bool emit_lse_cas(emit *e, const dbt_decoded *d,
                         bool nzcv_live_after) {
    uint32_t insn = d->insn;
    int size = F(insn, 31, 30), rs = F(insn, 20, 16);
    int rn = F(insn, 9, 5), rt = F(insn, 4, 0);
    uint32_t access = 1u << size;
    bool is_cas = d->kind == K_CAS;
    bool is_ldapr = !d->is_store;
    if (e->sys && !is_ldapr) e->mem_align = access;
    load_base_x13(e, rn);
    dst_t dst = {0, 0, false, -1};
    int rs_host = 31, rt_host;
    if (is_cas) {
        /* Rs = expected (in) + old value (out); Rt = new value */
        int rt_src = src_reg(e, rt, false);
        if (rs == 31) rs_host = 31;
        else if (host_of(e, rs) >= 0) rs_host = host_of(e, rs);
        else {
            rs_host = dst_reg_scratch(e, rs, &dst);
            preload_dst(e, &dst); /* cache-aware old value */
        }
        rt_host = rt_src;
    } else if (is_ldapr) {
        rt_host = dst_reg(e, rt, false, &dst);
    } else {
        rs_host = src_reg(e, rs, false);
        rt_host = dst_reg(e, rt, false, &dst);
    }
    bool clobbered;
    if (!mem_prologue(e, d, access, &clobbered)) return false;
    uint32_t host = set_field(insn, 9, 5, 14);
    host = set_field(host, 4, 0, rt_host);
    if (!is_ldapr) host = set_field(host, 20, 16, rs_host);
    ew(e, host);
    commit_dst(e, &dst);
    mem_epilogue(e, d, access, clobbered, nzcv_live_after, -1);
    return true;
}

/* Snapshot a guest GP register into a fixed host register
 * (31 = XZR here: CASP pair second halves may be x31/wzr). */
static void load_guest_reg_to(emit *e, int guest, int host) {
    int slot = guest >= 14 && guest < 31 ? cache_slot_of(e, guest) : -1;
    if (guest == 31) ew(e, enc_mov_reg(host, 31));
    else if (host_of(e, guest) >= 0) ew(e, enc_mov_reg(host, host_of(e, guest)));
    else if (slot >= 0) {
        cache_ensure(e, slot);
        if (host != cache_host(slot))
            ew(e, enc_mov_reg(host, cache_host(slot)));
    } else ew(e, enc_ldr_x(host, 19, OFF_X(guest)));
}
static void commit_guest_reg_from(emit *e, int guest, int host) {
    if (guest == 31) return; /* discard (XZR pair half) */
    int slot = guest >= 14 ? cache_slot_of(e, guest) : -1;
    if (host_of(e, guest) >= 0) ew(e, enc_mov_reg(host_of(e, guest), host));
    else if (slot >= 0) {
        if (host != cache_host(slot))
            ew(e, enc_mov_reg(cache_host(slot), host));
        e->cache_valid[slot] = true;
        e->cache_dirty[slot] = true;
    } else ew(e, enc_str_x(host, 19, OFF_X(guest)));
}

/* CASP/CASPA/CASPL/CASPAL, W pair (8-byte access) or X pair (16).
 * The host encoding requires even Rs/Rt, but pinned guest x0-x5 live
 * in odd-starting host x23-x28, so both pairs are snapshotted into
 * the even scratch pairs x8/x9 (expected in, old value out) and
 * x10/x11 (new value) after the bounds check (x8 is the budget
 * counter, parked in its state slot around the snapshot so a
 * faulting CASP leaves it intact). Snapshotting also gives
 * interpreter-exact semantics when Rs/Rt/Rn overlap. The Rs pair is
 * committed only after the host CASP, so a faulting CASP writes
 * neither memory nor the Rs pair (precise pair semantics). SMC span
 * is checked after, as for CAS/LSE (conservative on a mismatched,
 * non-storing CASP). */
static bool emit_casp(emit *e, const dbt_decoded *d,
                      bool nzcv_live_after) {
    uint32_t insn = d->insn;
    int rs = F(insn, 20, 16), rn = F(insn, 9, 5), rt = F(insn, 4, 0);
    uint32_t access = BIT(insn, 30) ? 16u : 8u; /* sz: X pair / W pair */
    if (e->sys) e->mem_align = access;
    cache_flush_all(e); /* x10/x11 snapshot pair clobbers slot 0 */
    /* Snapshot pair hard-codes x9/x10: any scratch alias dies here
     * (apply_writes only notes Rs/Rs+1). */
    e->scratch_alias[0] = e->scratch_alias[1] = -1;
    e->pending_alias[0] = e->pending_alias[1] = -1;
    bool saved_off = e->cache_off;
    e->cache_off = true;
    load_base_x13(e, rn);
    bool clobbered;
    if (!mem_prologue(e, d, access, &clobbered)) {
        e->cache_off = saved_off;
        return false;
    }
    /* Bounds proven (fault path taken before x8 is touched, so the
     * budget counter in x8 survives a faulting CASP). Snapshot pairs
     * now; x8 holds the budget, so park it in its state slot first
     * and restore after the Rs commit, before the SMC check (whose
     * exit spills x8 as budget). */
    ew(e, enc_str_x(8, 19, OFF_BUDGET));
    load_guest_reg_to(e, rs, 8);
    load_guest_reg_to(e, rs + 1, 9);
    load_guest_reg_to(e, rt, 10);
    load_guest_reg_to(e, rt + 1, 11);
    uint32_t host = set_field(insn, 20, 16, 8);  /* Rs = x8/x9 */
    host = set_field(host, 9, 5, 14);            /* Rn = host addr */
    host = set_field(host, 4, 0, 10);            /* Rt = x10/x11 */
    ew(e, host);
    commit_guest_reg_from(e, rs, 8);
    commit_guest_reg_from(e, rs + 1, 9);
    ew(e, enc_ldr_x(8, 19, OFF_BUDGET));
    mem_epilogue(e, d, access, clobbered, nzcv_live_after, -1);
    e->cache_off = saved_off;
    return true;
}

static bool emit_simd_ldst(emit *e, const dbt_decoded *d,
                           bool nzcv_live_after) {
    uint32_t insn = d->insn;
    int q = BIT(insn, 30), l = BIT(insn, 22), rm = F(insn, 20, 16);
    int rn = F(insn, 9, 5), rt = F(insn, 4, 0);
    bool multi = d->kind == K_SIMD_LDST_MULTI;
    int nregs = 1;
    uint32_t access;      /* bytes bounds-checked / SMC-checked */
    uint32_t post_imm;    /* post-index immediate increment */
    bool lane_load = false;
    if (multi) {
        int opc = F(insn, 15, 12);
        /* LD1/ST1 1-4 regs = 7/10/6/2; LD2/ST2 = 8 (2 regs);
         * LD3/ST3 = 4 (3); LD4/ST4 = 0 (4). */
        nregs = opc == 7 ? 1 : opc == 10 || opc == 8 ? 2
                : opc == 6 || opc == 4 ? 3 : 4;
        access = post_imm = nregs * (q ? 16u : 8u);
    } else {
        int opc3 = F(insn, 15, 13), size = F(insn, 11, 10);
        nregs = (((opc3 & 1) << 1) | BIT(insn, 21)) + 1;
        if (opc3 >= 6) { /* replicate LD1R-LD4R */
            access = 1u << size; /* one element read */
            post_imm = nregs * access;
        } else { /* single lane LD1-LD4/ST1-ST4 */
            uint32_t esize = opc3 < 2 ? 1 : opc3 < 4 ? 2
                             : size == 0 ? 4 : 8;
            access = post_imm = nregs * esize;
            lane_load = l != 0;
        }
    }
    if (BIT(insn, 23)) cache_flush_slot(e, 1); /* x12 = wb temp */
    load_base_x13(e, rn);
    bool post = BIT(insn, 23);
    if (post) {
        if (rm == 31) emit_add_imm64(e, 12, 13, post_imm);
        else {
            int src = src_reg(e, rm, false);
            ew(e, enc_add_reg(12, 13, src));
        }
    }
    /* Stores read guest regs; lane loads preserve non-loaded lanes.
     * Multi/replicate loads overwrite whole regs (host zeroes the
     * upper half for Q=0), so no preload. Preloads go to host
     * scratches only: a bounds fault leaves guest state untouched. */
    if (!l || lane_load)
        for (int i = 0; i < nregs; i++) load_v(e, (rt + i) & 31, 16 + i);
    bool clobbered;
    if (!mem_prologue(e, d, access, &clobbered)) return false;
    uint32_t host = set_field(insn, 9, 5, 14);
    host = set_field(host, 20, 16, 0); /* no post-index on host */
    host = set_field(host, 23, 23, 0);
    host = set_field(host, 4, 0, 16);
    ew(e, host);
    if (post) commit_writeback(e, rn);
    if (l)
        for (int i = 0; i < nregs; i++) store_v(e, (rt + i) & 31, 16 + i);
    mem_epilogue(e, d, access, clobbered, nzcv_live_after, -1);
    return true;
}

/* Generic same-word DP emission: rename rd/rn/rm/ra fields.
 * sp_rd/sp_rn say whether guest 31 means SP for that operand. */
static int emit_dp_rename(emit *e, const dbt_decoded *d, bool has_rm,
                           bool has_ra, bool sp_rn, bool sp_rd,
                           bool preload_dest) {
    uint32_t insn = d->insn;
    int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
    int rm = F(insn, 20, 16), ra = F(insn, 14, 10);
    int rn_host = src_reg(e, rn, sp_rn);
    int rm_host = has_rm ? src_reg(e, rm, false) : 0;
    int ra_host = has_ra ? src_reg(e, ra, false) : 0;
    dst_t dst;
    int rd_host = dst_reg(e, rd, sp_rd, &dst);
    if (preload_dest) preload_dst(e, &dst);
    uint32_t host = set_field(insn, 9, 5, rn_host);
    if (has_rm) host = set_field(host, 20, 16, rm_host);
    if (has_ra) host = set_field(host, 14, 10, ra_host);
    host = set_field(host, 4, 0, rd_host);
    ew(e, host);
    commit_dst(e, &dst);
    return rd_host;
}

/* SIMD vector/scalar rename: pinned v0-v7 rename in place,
 * unpinned rn->v16, rm->v17, rd->v16 (or v18 with dest preload
 * for accumulating / preserve-half forms; pinned preload dest
 * already holds its old value). */
static void emit_simd_rename(emit *e, const dbt_decoded *d, bool has_rm,
                             bool preload_dest) {
    uint32_t insn = d->insn;
    int rd = F(insn, 4, 0), rn = F(insn, 9, 5), rm = F(insn, 20, 16);
    int rn_host = v_src(e, rn, 16);
    int rm_host = has_rm ? v_src(e, rm, 17) : 17;
    int rd_host;
    if (preload_dest && vpin_host(rd) < 0) {
        load_v(e, rd, 18); rd_host = 18;
    } else rd_host = v_dst(rd, 16);
    uint32_t host = set_field(insn, 9, 5, rn_host);
    if (has_rm) host = set_field(host, 20, 16, rm_host);
    host = set_field(host, 4, 0, rd_host);
    ew(e, host);
    v_commit(e, rd, rd_host);
}

static bool simd_preload_dest(const dbt_decoded *d) {
    uint32_t insn = d->insn;
    int u = BIT(insn, 29), q = BIT(insn, 30);
    switch (d->kind) {
    case K_SIMD_MODIMM: {
        int cmode = F(insn, 15, 12);
        /* Only ORR/BIC immediate (odd cmode < 1100) preserves dest
         * lanes. MOVI/MVNI, MSL forms (1100/1101) and FMOV vector
         * imm (1111) overwrite the whole destination. */
        return (cmode & 1) && cmode < 0xC;
    }
    case K_SIMD_3SAME: {
        int opc = F(insn, 15, 11);
        if (opc == 3 && u && F(insn, 23, 22) >= 1) return true; /* bsl/bit/bif */
        if (opc == 15) return true;  /* saba/uaba accumulate */
        if (opc == 18) return true;  /* mla/mls */
        if (opc == 25) return true;  /* fmla/fmls/fmlsl2 */
        if (opc == 29 && !u) return true; /* fmlsl */
        return false;
    }
    case K_SIMD_2MISC:
        if (F(insn, 16, 12) == 3) return true; /* suqadd/usqadd accumulate */
        if (F(insn, 16, 12) == 6) return true; /* sadalp/uadalp accumulate */
        return F(insn, 16, 12) == 22 && q; /* fcvtn2/fcvtxn2 preserve low */
    case K_SIMD_SHIFTIMM: {
        int opc = F(insn, 15, 11);
        if (!BIT(insn, 10))
            return q && (opc == 5 || opc == 9 || opc == 16 || opc == 17 ||
                         opc == 18 || opc == 19); /* narrowing-2 */
        if (opc >= 16 && opc <= 19) return q; /* narrowing-2 */
        return opc == 2 || opc == 6 || opc == 8 || (opc == 10 && u);
    }
    case K_SIMD_3DIFF: {
        int opc = F(insn, 15, 12);
        if (opc == 8 || opc == 10 || opc == 9 || opc == 11) return true;
        if (opc == 5) return true; /* abal accumulates */
        if ((opc == 4 || opc == 6) && q) return true; /* addhn2/subhn2 */
        return false;
    }
    case K_SIMD_BYELEM: {
        int opc = F(insn, 15, 12);
        int size = F(insn, 23, 22);
        /* mla/mls/fmla/fmls + widening mlal/mlsl/sqdmlal/sqdmlsl;
         * Phase 3: fcmla (opc1/3/5/7 U1 size1/2), fmlal/fmlsl/
         * fmlal2/fmlsl2 (size2 opc0/4 U0, opc8/12 U1), sdot/udot/
         * usdot/sudot/bfdot (opc14/15), sqrdmlah/sh (opc13/15 U1).
         * Not mul/fmul/fmulx/sqdmulh/sqrdmulh/mull/sqdmull. */
        if (opc == 14 || opc == 15) return true;
        if (opc == 13 && u) return true;
        if (size == 2 && q && ((opc == 0 && !u) || (opc == 4 && !u) ||
                               (opc == 8 && u) || (opc == 12 && u)))
            return true; /* fmlal family */
        if ((opc == 1 || opc == 3 || opc == 5 || opc == 7) && u &&
            (size == 1 || size == 2))
            return true; /* fcmla */
        return opc == 0 || opc == 4 || opc == 1 || opc == 5 ||
               opc == 2 || opc == 6 || opc == 3 || opc == 7;
    }
    case K_SIMD_EXTRA: {
        int opc = F(insn, 15, 11);
        int size = F(insn, 23, 22);
        if ((size & 1) && opc <= 7) return opc == 1; /* fmla/fmls */
        if (opc == 28 || opc == 30) return false;    /* fcadd */
        return true; /* dot/fcmla/rdm/bf/mmla/fmlal accumulate */
    }
    case K_SIMD_CRYPTO: {
        /* Dest is an input for AESE/AESD, SHA1SU1, SHA256SU0,
         * SHA512SU0, SHA1C/M/P/SU0, SHA256H/H2/SU1,
         * SHA512H/H2/SU1. Not for AESMC/AESIMC, SHA1H, RAX1,
         * XAR, EOR3, BCAX. */
        if ((insn >> 16) == 0x4E28) return F(insn, 15, 12) <= 5;
        if ((insn >> 16) == 0x5E28) return F(insn, 15, 12) >= 1;
        if ((insn & 0xFFE00000u) == 0x5E000000u) return true;
        if ((insn & 0xFFE00000u) == 0xCE600000u)
            return F(insn, 15, 10) <= 34; /* not RAX1 (35) */
        if ((insn & 0xFFFFFC00u) == 0xCEC08000u) return true;
        return false; /* EOR3/BCAX/XAR */
    }
    default: return false;
    }
}


/* Build 10 self-loop cache-commit deferral. Merged/terminal
 * backedge to block_pc with dirty cache slots: build 9 committed
 * inline before the branch (store per iteration; fib_iter still
 * +10.5% vs build 7, coremark +22.5% vs build 8 with tight reps).
 * If every dirty slot's guest reg is overwritten before any read
 * or trap-capable insn on block re-entry (self_defer_mask), the
 * taken path needs no commit: slot value is dead. Commit moves
 * to fallthrough (merged) / fallthrough stub (terminal) and to
 * the budget-exhaust exit in the stub. Direct chaining stays
 * eligible. Returns dirty mask deferred, 0 = not applicable. */
/* Loop-version branch commit discipline. Self-backedge (taken =
 * next iteration): no inline commit/canonicalize -- residency
 * carries through loop_entry; the exit stub canonicalizes only
 * on the budget-exhaust path (cache mask moves to
 * cache_budget_mask, like self-loop deferral). With
 * DBT_LOOP_CARRY off, cache slots still commit inline before the
 * backedge (build-16 shape) while remapped regs carry. Every
 * other branch exit (side, fallthrough, foreign backedge):
 * no inline commit either -- its stub canonicalizes with the
 * snapshot mask, and the merged fallthrough path keeps residency
 * (dirty flags stay set for later exit snapshots). */
static bool loop_self_branch(emit *e, const dbt_decoded *d) {
    return e->loop_active && d->target == e->block_pc;
}
static void loop_branch_commit(emit *e, const dbt_decoded *d) {
    if (loop_self_branch(e, d) && !DBT_LOOP_CARRY)
        cache_commit_dirty(e);
}
static void loop_exit_masks(emit *e, int xi) {
    if (e->exits[xi].loop_backedge) {
        e->exits[xi].cache_budget_mask =
            e->exits[xi].cache_dirty_mask;
        e->exits[xi].cache_dirty_mask = 0;
        /* Carried slot evicted/flushed before this backedge: its
         * host reg no longer holds the guest value, but state is
         * coherent (flush commits). The stub reloads it on the
         * taken path so loop_entry residency holds; without this
         * the next iteration would read the scratch clobber. */
        if (DBT_LOOP_CARRY)
            for (int slot = 0; slot < 2; slot++)
                if (e->cache_guest[slot] >= 0 &&
                    !e->cache_valid[slot])
                    e->exits[xi].loop_reload_mask |= 1 << slot;
    }
}
static int self_loop_defer(emit *e, const dbt_decoded *d) {
    if (e->cache_off || e->sys || d->target != e->block_pc) return 0;
    int dirty = 0;
    for (int i = 0; i < 2; i++)
        if (e->cache_guest[i] >= 0 && e->cache_valid[i] &&
            e->cache_dirty[i])
            dirty |= 1 << i;
    if (!dirty || (dirty & ~e->self_defer_mask)) return 0;
    return dirty;
}

/* Logical-imm bitmask decode (mirror of dbt_interp.c): returns
 * false for reserved encodings. sf=0 masks zero-extend. */
static bool decode_bitmask_emit(uint32_t insn, uint64_t *out) {
    int sf = BIT(insn, 31), n = BIT(insn, 22);
    int immr = F(insn, 21, 16), imms = F(insn, 15, 10);
    int len;
    if (n) len = 6;
    else if ((imms & 0x20) == 0) len = 5;
    else if ((imms & 0x10) == 0) len = 4;
    else if ((imms & 0x08) == 0) len = 3;
    else if ((imms & 0x04) == 0) len = 2;
    else if ((imms & 0x02) == 0) len = 1;
    else return false;
    if (len == 6 && !sf) return false;
    int levels = (1 << len) - 1;
    int s_ = imms & levels, r = immr & levels;
    if (s_ == levels) return false;
    int esize = 1 << len;
    uint64_t welem = (1ull << (s_ + 1)) - 1;
    welem = (welem >> r) | (welem << ((esize - r) & 63));
    if (esize < 64) {
        uint64_t m = welem;
        for (int i = esize; i < 64; i += esize) m |= welem << i;
        welem = m;
    }
    if (!sf) welem &= 0xFFFFFFFFull;
    *out = welem;
    return true;
}

/* Extract CSE (build 12): flag-free AND-imm / SBFM / UBFM whose
 * result already lives in a pinned/cache host reg. Hit deletes
 * the extract when rd is unpinned (str from live host instead)
 * or rd host == live host (emit nothing); pinned/cache rd with a
 * different host skips CSE (mov would replace and on the serial
 * chain). Miss records the result when rd host is stable. */
static void emit_extract(emit *e, const dbt_decoded *d, int kind,
                         uint64_t key, bool sp_rd) {
    uint32_t insn = d->insn;
    int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
    if (!e->sys && !e->cache_off) {
        for (int i = 0; i < 4; i++) {
            if (!e->extract[i].valid || e->extract[i].kind != kind ||
                e->extract[i].src != rn || e->extract[i].key != key)
                continue;
            int host = e->extract[i].host;
            int rd_host = rd < 31 ? host_of(e, rd) : -1;
            int slot = rd >= 14 && rd < 31 ? cache_slot_of(e, rd) : -1;
            if (slot >= 0) rd_host = cache_host(slot);
            if (rd_host >= 0 && rd_host != host) break; /* skip CSE */
            if (rd_host == host) return; /* value already there */
            /* rd unpinned (or SP/XZR): store live value to state */
            if (rd == 31) {
                if (sp_rd) ew(e, enc_str_x(host, 19, OFF_SP));
                /* else XZR discard: emit nothing */
            } else {
                ew(e, enc_str_x(host, 19, OFF_X(rd)));
                e->stat_spill_stores++;
            }
            e->pend_alias_entry = i;
            e->pend_alias_guest = rd;
            return;
        }
    }
    int rd_host = emit_dp_rename(e, d, false, false, false, sp_rd,
                                 false);
    if (!e->sys && !e->cache_off && rd < 31 &&
        (host_of(e, rd) >= 0 || cache_slot_of(e, rd) >= 0)) {
        e->pending_extract.valid = true;
        e->pending_extract.kind = kind;
        e->pending_extract.src = rn;
        e->pending_extract.key = key;
        e->pending_extract.host = rd_host;
        e->pending_extract.owner = rd;
    }
}

/* Emit one non-terminal or terminal instruction. Returns false if the
 * block must end here (inline fault/trap stub emitted). */
static bool emit_insn(emit *e, const dbt_decoded *d, bool nzcv_live_after) {
    uint32_t insn = d->insn;
    e->next_scratch = 9;
    e->cur_pc = d->pc;
    e->cur_insn = insn;
    e->mem_align = 0;
    e->force_slow = false;
    /* Addr CSE (x13) survives only kinds audited x13-preserving:
     * DP/FP/SIMD rename families, merged branches, literal load
     * (x14), and the ldst consumers themselves. Everything else
     * (exclusive/LSE/CAS/SIMD-ldst/DC-ZVA form addr in x13;
     * terminals/traps leave or snapshot) clears it. */
    switch (d->kind) {
    case K_ADR: case K_ADD_SUB_IMM: case K_LOGICAL_IMM:
    case K_MOVE_WIDE: case K_DP1: case K_BITFIELD: case K_EXTR:
    case K_DP_LOGICAL_SHIFT: case K_DP_ADDSUB_SHIFT:
    case K_DP_ADDSUB_EXT: case K_ADC_SBC: case K_CSEL:
    case K_DP2: case K_DP3: case K_CCMP: case K_HINT:
    case K_BARRIER: case K_MRS_MSR: case K_LDST_LITERAL:
    case K_BCOND: case K_CBZ: case K_TBZ:
    case K_LDST_SINGLE: case K_LDST_PAIR:
    case K_FP1: case K_FP2: case K_FP3: case K_FP_CMP:
    case K_FP_IMM: case K_FP_CSEL: case K_FP_CONVERT:
    case K_SIMD_MODIMM: case K_SIMD_3SAME: case K_SIMD_2MISC:
    case K_SIMD_SHIFTIMM: case K_SIMD_ACROSS: case K_SIMD_COPY:
    case K_SIMD_EXT: case K_SIMD_PERMUTE: case K_SIMD_3DIFF:
    case K_SIMD_BYELEM: case K_SIMD_CRYPTO: case K_SIMD_EXTRA:
        break;
    default:
        e->addr.valid = false;
        break;
    }
    if (d->nzcv_use) nzcv_ensure_host(e);
    if (e->sys && e->fp_trapped) {
        bool fp = false;
        switch (d->kind) {
        case K_FP1: case K_FP2: case K_FP3: case K_FP_CMP:
        case K_FP_IMM: case K_FP_CSEL: case K_FP_CONVERT:
        case K_SIMD_MODIMM: case K_SIMD_3SAME: case K_SIMD_2MISC:
        case K_SIMD_SHIFTIMM: case K_SIMD_ACROSS: case K_SIMD_COPY:
        case K_SIMD_EXT: case K_SIMD_PERMUTE: case K_SIMD_3DIFF:
        case K_SIMD_BYELEM: case K_SIMD_CRYPTO: case K_SIMD_EXTRA:
        case K_SIMD_LDST_MULTI: case K_SIMD_LDST_SINGLE:
            fp = true; break;
        case K_LDST_SINGLE: case K_LDST_PAIR: case K_LDST_LITERAL:
            fp = BIT(insn, 26) != 0; break;
        default: break;
        }
        if (fp) {
            emit_trap_stub(e, DBT_KIND_SYS_INSN, d->pc, insn, false, 0);
            return false;
        }
    }

    switch (d->kind) {
    case K_UNIMPL:
        /* System mode: dispatcher raises the architectural undef
         * (or handles a system encoding the decoder lumped here). */
        emit_trap_stub(e, e->sys ? DBT_KIND_SYS_INSN
                                 : DBT_TRAP_UNIMPLEMENTED,
                       d->pc, insn, false, 0);
        return false;
    case K_SYSTEM:
        emit_trap_stub(e, e->sys ? DBT_KIND_SYS_INSN : DBT_TRAP_SYSTEM,
                       d->pc, insn, false, 0);
        return false;
    case K_TRAP:
        emit_trap_stub(e, e->sys ? DBT_KIND_SYS_INSN : d->trap_kind,
                       d->pc, insn, false, 0);
        return false;
    case K_ADR: {
        int rd = F(insn, 4, 0);
        int64_t imm = sext((uint64_t)F(insn, 23, 5) << 2 | F(insn, 30, 29), 21);
        uint64_t val = BIT(insn, 31)
            ? ((d->pc & ~0xFFFull) + (uint64_t)(imm << 12))
            : (d->pc + (uint64_t)imm);
        emit_const_to_guest(e, rd, val);
        return true;
    }
    case K_ADD_SUB_IMM: {
        /* Const fold: add/sub imm on a known-constant rn (adrp+add
         * is folded earlier as a pair; this covers later uses) when
         * materializing the result is no more host insns than the
         * rename path. Flag-setting forms never fold (NZCV must be
         * produced by the real op). */
        int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
        if (!BIT(insn, 29) && rd < 31 && rn < 31 && e->const_valid[rn]) {
            uint64_t imm = (uint64_t)F(insn, 21, 10) << (BIT(insn, 22) ? 12 : 0);
            uint64_t val = BIT(insn, 30) ? e->const_val[rn] - imm
                                         : e->const_val[rn] + imm;
            if (!BIT(insn, 31)) val = (uint32_t)val;
            int nz = 0, no = 0;
            for (int i = 0; i < 4; i++) {
                uint16_t c = (val >> (16 * i)) & 0xFFFF;
                if (c) nz++;
                if (c != 0xFFFF) no++;
            }
            int chunks = nz == 0 ? 1 : (nz < no ? nz : no);
            if (chunks == 1 ||
                (host_of(e, rd) < 0 && host_of(e, rn) < 0 && chunks <= 2)) {
                dst_t dst;
                int h = dst_reg(e, rd, false, &dst);
                emit_mov_imm64(e, h, val);
                commit_dst(e, &dst);
                break;
            }
        }
        if (!BIT(insn, 29) && F(insn, 21, 10) == 0) {
            /* add/sub rd,rn,#0 -> mov rd,rn (move-elimination
             * latency on A15; count-neutral). W form zero-extends
             * identically via orr w. */
            int src = src_reg(e, rn, true);
            dst_t dst;
            int h = dst_reg(e, rd, true, &dst);
            if (h != src)
                ew(e, (BIT(insn, 31) ? 0xAA0003E0u : 0x2A0003E0u) |
                      (src << 16) | h);
            commit_dst(e, &dst);
            break;
        }
        emit_dp_rename(e, d, false, false, true, !BIT(insn, 29), false);
        break;
    }
    case K_LOGICAL_IMM: {
        uint64_t mask;
        if (F(insn, 30, 29) == 0 && decode_bitmask_emit(insn, &mask))
            emit_extract(e, d, 0, mask, true);
        else
            emit_dp_rename(e, d, false, false, false,
                           F(insn, 30, 29) != 3, false);
        break;
    }
    case K_MOVE_WIDE: {
        /* No Rn field: bits20:5 are hw:imm16. Rename Rd only.
         * MOVK inserts into the old dest value: preload it. */
        dst_t dst;
        int h = dst_reg(e, F(insn, 4, 0), false, &dst);
        if (F(insn, 30, 29) == 3) preload_dst(e, &dst);
        ew(e, set_field(insn, 4, 0, h));
        commit_dst(e, &dst);
        break;
    }
    case K_DP1:
        emit_dp_rename(e, d, false, false, false, false, false);
        break;
    case K_BITFIELD:
        if (F(insn, 30, 29) != 1) { /* SBFM/UBFM: flag-free extract */
            uint64_t key = ((uint64_t)BIT(insn, 31) << 40) |
                           ((uint64_t)F(insn, 30, 29) << 32) |
                           ((uint64_t)F(insn, 21, 16) << 8) |
                           (uint64_t)F(insn, 15, 10);
            emit_extract(e, d, 1, key, false);
        } else
            emit_dp_rename(e, d, false, false, false, false, true);
        break;
    case K_EXTR:
    case K_DP_LOGICAL_SHIFT:
    case K_DP_ADDSUB_SHIFT:
    case K_ADC_SBC:
    case K_CSEL:
    case K_DP2:
        emit_dp_rename(e, d, true, false, false, false, false);
        break;
    case K_DP_ADDSUB_EXT:
        emit_dp_rename(e, d, true, false, true, !BIT(insn, 29), false);
        break;
    case K_CCMP: {
        int rn = F(insn, 9, 5);
        int rn_host = src_reg(e, rn, false);
        uint32_t host = set_field(insn, 9, 5, rn_host);
        if (!BIT(insn, 11)) { /* register form */
            int rm_host = src_reg(e, F(insn, 20, 16), false);
            host = set_field(host, 20, 16, rm_host);
        }
        ew(e, host);
        break;
    }
    case K_DP3:
        emit_dp_rename(e, d, true, true, false, false, false);
        break;
    case K_HINT: {
        int imm = (F(insn, 11, 8) << 3) | F(insn, 7, 5);
        if (e->sys && imm == 3) { /* WFI: dispatcher/embedder */
            emit_trap_stub(e, DBT_KIND_SYS_INSN, d->pc, insn, false, 0);
            return false;
        }
        if (e->sys && imm == 2 && e->el == 0 &&
            !(e->ctx->state->sys.sctlr_el1 & (1ull << 18))) {
            emit_trap_stub(e, DBT_KIND_SYS_INSN, d->pc, insn, false, 0);
            return false; /* WFE trap (nTWE=0), baked; SCTLR flushes */
        }
        if (e->sys && (imm == 2 || imm == 4 || imm == 5) &&
            e->ctx->sys_cb.sev_broadcast) {
            /* Multicore WFE/SEV/SEVL: event register lives in the
             * shared dispatcher (dbt_sys.c). Single-vCPU keeps the
             * NOP fast path below (spurious wake). */
            emit_trap_stub(e, DBT_KIND_SYS_INSN, d->pc, insn, false, 0);
            return false;
        }
        ew(e, imm == 1 ? 0xD503203Fu            /* yield */
              : imm == 20 ? 0xD503229Fu          /* csdb: CSV2/3
                                                    barrier, must
                                                    reach host */
              : NOP_WORD);
        break;
    }
    case K_BARRIER:
        if (e->sys && e->ctx->sys_cb.tlb_broadcast &&
            dbt_sys_is_dsb(insn)) {
            /* DSB-deferred broadcast flush (lane B): guest TLBI/
             * IC/SMC invalidations queued peer broadcasts in the
             * dispatcher; this DSB is their architected
             * completion point. Inline pending-flag check
             * (flag-free ldur/cbnz, x16 stub temp; addr CSE in
             * x13 and NZCV/x17 untouched): zero = host DSB
             * pass-through and continue in-block, nonzero = exit
             * via pending stub to the dispatcher, which flushes
             * (peer apply rendezvous) and resumes at pc+4.
             * Gated on tlb_broadcast at translate time (callback
             * table is copied at dbt_create and immutable), so
             * single-vCPU codegen is byte-identical. */
            ew(e, enc_ldur_x(16, 19, DBT_RT_DEFER_PENDING));
            int bi = e->n;
            ew(e, enc_cbz(16, true, true, 0)); /* cbnz x16,flush */
            add_pending(e, 5, bi, d->pc, insn, d->pc + 4);
            e->pending[e->n_pending - 1].branch_kind = 1;
            e->pending[e->n_pending - 1].nzcv_restore = !e->host_valid;
        }
        ew(e, insn); /* host DSB/DMB/ISB/CLREX pass-through */
        break;
    case K_MRS_MSR: {
        uint32_t sys = insn & 0xFFFFFFE0u;
        int rt = F(insn, 4, 0);
        bool is_mrs = BIT(insn, 21);
        if (e->sys) {
            /* Inline the hot system regs; the rest exit to the
             * shared dispatcher (dbt_sys_handle_insn). */
            dst_t dst = {0, 0, false, -1};
            if ((insn & 0xFFFFF0FFu) == 0xD50340DFu ||
                (insn & 0xFFFFF0FFu) == 0xD50340FFu) {
                /* DAIFSet/DAIFClr: kernel local_irq_disable/enable
                 * rate. Inline state-slot update (no NZCV clobber);
                 * a pending IRQ is taken at the next dispatcher
                 * entry, bounded by the budget quantum. EL0 undefs
                 * via the dispatcher. */
                if (e->el == 0) goto sys_insn_exit;
                unsigned imm4 = (insn >> 8) & 0xF;
                ew(e, enc_ldr_x(15, 19, OFF_SYS_DAIF));
                ew(e, 0xD2800000u | (imm4 << 5) | 16); /* movz x16,#imm4 */
                ew(e, ((insn & 0x20u) ? 0x8A200000u   /* bic */
                                      : 0xAA000000u)  /* orr */
                      | (16 << 16) | (15 << 5) | 15);
                ew(e, enc_str_x(15, 19, OFF_SYS_DAIF));
                /* DAIFClr clearing I/F is an IRQ unmask point:
                 * inline the update, then exit (unchained) so the
                 * dispatcher polls pending IRQs there (idle loop
                 * aliasing would otherwise starve RX/timer). */
                if ((insn & 0x20u) && (imm4 & 3)) {
                    if (e->n_exits >= DBT_MAX_EXITS) goto sys_insn_exit;
                    emit_unmask_exit(e, d->pc);
                    return false;
                }
                break;
            }
            if ((insn & 0xFFFFFE1Fu) == 0xD500401Fu) { /* SPSel imm */
                if (e->el == 0) goto sys_insn_exit;
                ew(e, 0xD2800000u | (((insn >> 8) & 1) << 5) | 15);
                emit_spsel_write(e);
                break;
            }
            if (sys == 0xD53BE040u || sys == 0xD53BE020u) {
                /* CNTVCT/CNTPCT: sched_clock rate. Inline host
                 * counter + epoch offset when the embedder declared
                 * host_cntvct and frequencies verified equal
                 * (dbt_create); EL0 gating baked (CNTKCTL write
                 * flushes blocks). Otherwise dispatcher exit. */
                unsigned gate = sys == 0xD53BE040u ? 1 : 0;
                if (!e->ctx->cntvct_inline ||
                    (e->el == 0 &&
                     !(e->ctx->state->sys.cntkctl_el1 & (1ull << gate))))
                    goto sys_insn_exit;
                int h = dst_reg(e, rt, false, &dst);
                ew(e, 0xD53BE040u | 15);        /* mrs x15,cntvct_el0 */
                ew(e, enc_ldur_x(16, 19, DBT_RT_CNTVCT_OFF));
                ew(e, enc_add_reg(h, 15, 16));
                commit_dst(e, &dst);
                break;
            }
            if (sys == 0xD538D080u || sys == 0xD518D080u) {
                if (e->el == 0) goto sys_insn_exit;
                if (is_mrs) {
                    int h = dst_reg(e, rt, false, &dst);
                    ew(e, enc_ldr_x(h, 19, OFF_SYS_TPIDR_EL1));
                    commit_dst(e, &dst);
                } else {
                    int src = src_reg(e, rt, false);
                    ew(e, enc_str_x(src, 19, OFF_SYS_TPIDR_EL1));
                }
                break;
            }
            if (sys == 0xD5384240u) { /* CurrentEL */
                if (e->el == 0) goto sys_insn_exit;
                int h = dst_reg(e, rt, false, &dst);
                emit_mov_imm64(e, h, (uint64_t)e->el << 2);
                commit_dst(e, &dst);
                break;
            }
            if (sys == 0xD53B4220u) { /* MRS DAIF */
                if (e->el == 0) goto sys_insn_exit;
                int h = dst_reg(e, rt, false, &dst);
                ew(e, enc_ldr_x(h, 19, OFF_SYS_DAIF));
                ew(e, 0xD37AE400u | (h << 5) | h); /* lsl h,h,#6 */
                commit_dst(e, &dst);
                break;
            }
            if (sys == 0xD51B4220u) { /* MSR DAIF (irq_restore rate) */
                if (e->el == 0) goto sys_insn_exit;
                int src = src_reg(e, rt, false);
                ew(e, 0xD346FC00u | (src << 5) | 15); /* lsr x15,src,#6 */
                ew(e, 0x92400DE0u | (15 << 5) | 15);  /* and x15,#15 */
                ew(e, enc_str_x(15, 19, OFF_SYS_DAIF));
                /* Unmask point iff I/F now unmasked; masked
                 * restores (the common nested case) stay inline.
                 * Exit-table-full fallback re-executes this MSR in
                 * the dispatcher: same value, harmless. */
                if (e->n_exits >= DBT_MAX_EXITS - 2)
                    goto sys_insn_exit;
                emit_unmask_exit_if_unmasked(e, d->pc, 15);
                break;
            }
            if (sys == 0xD53BD040u || sys == 0xD51BD040u ||
                sys == 0xD53BD060u || sys == 0xD51BD060u) {
                /* TPIDR_EL0 / TPIDRRO_EL0; TPIDRRO write is EL1
                 * only (Linux entry writes it on stack switch). */
                if (sys == 0xD51BD060u && e->el == 0)
                    goto sys_insn_exit;
                int off = (sys & 0x20u) ? OFF_SYS_TPIDRRO
                                        : OFF_SYS_TPIDR_EL0;
                if (is_mrs) {
                    int h = dst_reg(e, rt, false, &dst);
                    ew(e, enc_ldr_x(h, 19, off));
                    commit_dst(e, &dst);
                } else {
                    int src = src_reg(e, rt, false);
                    ew(e, enc_str_x(src, 19, off));
                }
                break;
            }
            if (sys == 0xD5384100u || sys == 0xD5184100u ||
                sys == 0xD53C4100u || sys == 0xD51C4100u) {
                /* SP_EL0 at exception entry/exit rate. Legal only
                 * at EL1h (SPSel=1), where it is the inactive bank
                 * in its slot; at EL1t MRS/MSR SP_EL0 undefs, and
                 * SP_EL1 is EL2+ only (both qemu-system-verified,
                 * kernel o_sysreg). SPSel is run-time state
                 * (blocks are not keyed on it): test flag-free,
                 * branch over a sys-insn exit stub when illegal. */
                if (e->el == 0) goto sys_insn_exit;
                if (sys & (1u << 18)) goto sys_insn_exit; /* SP_EL1 */
                ew(e, enc_ldr_x(15, 19, OFF_SYS_SPSEL));
                int tbnz_idx = e->n;
                ew(e, enc_tbz(15, 0, true, 0)); /* SPSel=1: legal */
                emit_trap_stub(e, DBT_KIND_SYS_INSN, d->pc, insn,
                               false, 0);
                e->buf[tbnz_idx] =
                    enc_tbz(15, 0, true, e->n - tbnz_idx);
                if (is_mrs) {
                    int h = dst_reg(e, rt, false, &dst);
                    ew(e, enc_ldr_x(h, 19, OFF_SYS_SP_EL0));
                    commit_dst(e, &dst);
                } else {
                    int src = src_reg(e, rt, false);
                    ew(e, enc_str_x(src, 19, OFF_SYS_SP_EL0));
                }
                break;
            }
            if (sys == 0xD5384200u || sys == 0xD5184200u) { /* SPSel */
                if (e->el == 0) goto sys_insn_exit;
                if (is_mrs) {
                    int h = dst_reg(e, rt, false, &dst);
                    ew(e, enc_ldr_x(h, 19, OFF_SYS_SPSEL));
                    commit_dst(e, &dst);
                } else {
                    int src = src_reg(e, rt, false);
                    ew(e, 0x92400000u | (src << 5) | 15); /* and #1 */
                    emit_spsel_write(e);
                }
                break;
            }
            if (sys == 0xD53800A0u) { /* MPIDR_EL1 */
                if (e->el == 0) goto sys_insn_exit;
                int h = dst_reg(e, rt, false, &dst);
                uint64_t base = 0x80000000ull |
                    (e->ctx->sys_cb.psci_cpu_on ? 0 : (1ull << 30));
                emit_mov_imm64(e, 15, base);
                ew(e, enc_ldr_x(16, 19, OFF_SYS_CPU_ID));
                ew(e, 0x92401C00u | (16 << 5) | 16); /* and x16,#0xff */
                ew(e, 0xAA000000u | (15 << 16) | (16 << 5) | h);
                commit_dst(e, &dst);
                break;
            }
            if (!BIT(insn, 21) && ((insn >> 19) & 3) == 1 &&
                ((insn >> 12) & 0xF) == 7) {
                /* DC cache maintenance (decoder excluded IC/AT/
                 * ZVA): no-op in this model (coherent host caches,
                 * same as dbt_sys.c). EL0: only the UCI-gated user
                 * set (CVAC/CVAU/CVAP/CIVAC; CVAP via DPB=1,
                 * CVADP traps -- no DPB2); UCI baked, SCTLR writes
                 * flush blocks. Others exit to the dispatcher. */
                unsigned op1 = (insn >> 16) & 7;
                unsigned crm = (insn >> 8) & 0xF;
                unsigned op2 = (insn >> 5) & 7;
                if (e->el == 0 &&
                    !(op1 == 3 && op2 == 1 &&
                      (crm == 10 || crm == 11 || crm == 12 ||
                       crm == 14) &&
                      (e->ctx->state->sys.sctlr_el1 & (1ull << 26))))
                    goto sys_insn_exit;
                ew(e, NOP_WORD);
                break;
            }
            {
                /* ID registers: inline constants, same values as
                 * dbt_sys.c (shared DBT_ID_* defines). MRS only;
                 * decoder does not admit the MSR forms. */
                static const struct { uint32_t key; uint64_t val; }
                id_regs[] = {
                    {0xD5180000u, DBT_ID_MIDR}, {0xD51800C0u, 0},
                    {0xD5180400u, DBT_ID_PFR0}, {0xD5180420u, DBT_ID_PFR1},
                    {0xD5180440u, 0}, {0xD5180480u, 0}, {0xD51804A0u, 0},
                    {0xD5180500u, 0}, {0xD5180520u, 0}, {0xD5180540u, 0},
                    {0xD5180580u, 0}, {0xD51805A0u, 0},
                    {0xD5180600u, DBT_ID_ISAR0}, {0xD5180620u, DBT_ID_ISAR1},
                    {0xD5180640u, 0}, {0xD5180660u, 0},
                    {0xD5180700u, DBT_ID_MMFR0}, {0xD5180720u, DBT_ID_MMFR1},
                    {0xD5180740u, DBT_ID_MMFR2}, {0xD5180760u, 0},
                    {0xD5180780u, 0},
                    {0xD5180100u, 0x131}, {0xD5180120u, 0x11},
                    {0xD5180140u, 0}, {0xD5180160u, 0},
                    {0xD5180180u, 0x105}, {0xD51801A0u, 0x20000000},
                    {0xD51801C0u, 0x01260000}, {0xD51801E0u, 0x02102211},
                    {0xD51802C0u, 0}, {0xD5180200u, 0x02101110},
                    {0xD5180220u, 0x13112111}, {0xD5180240u, 0x21232041},
                    {0xD5180260u, 0x11112131}, {0xD5180280u, 0x00011131},
                    {0xD51802A0u, 0x11}, {0xD5180300u, 0x10110222},
                    {0xD5180320u, 0x13111}, {0xD5180340u, 0x43},
                    {0xD5190020u, 0x01240003},
                    {0xD5190000u, 0xE0000000ull | (511ull << 13) |
                                  (7ull << 3) | 2},
                    {0xD51900E0u, 0},
                };
                uint32_t key = insn & 0xFFDFFFE0u;
                bool handled = false;
                for (size_t i = 0;
                     i < sizeof id_regs / sizeof id_regs[0]; i++) {
                    if (id_regs[i].key != key) continue;
                    if (e->el == 0 || !is_mrs) goto sys_insn_exit;
                    int h = dst_reg(e, rt, false, &dst);
                    emit_mov_imm64(e, h, id_regs[i].val);
                    commit_dst(e, &dst);
                    handled = true;
                    break;
                }
                if (handled) break;
            }
            {
                /* Plain EL1 slot sysregs: state-slot load/store,
                 * exactly the dbt_sys.c handler semantics (write
                 * masks included). TTBR writes are plain stores
                 * there too -- invalidation is the guest's TLBI,
                 * as on hardware. Flush-side-effect regs are
                 * read-only here; their writes exit. */
                static const struct {
                    uint32_t key; int off; uint64_t mask; bool ro;
                } slot_regs[] = {
                    {0xD5184020u, OFF_SYS_FIELD(elr_el1), ~0ull, false},
                    {0xD5184000u, OFF_SYS_FIELD(spsr_el1),
                     0xF00003C5ull, false},
                    {0xD5185200u, OFF_SYS_FIELD(esr_el1), ~0ull, false},
                    {0xD5186000u, OFF_SYS_FIELD(far_el1), ~0ull, false},
                    {0xD518C000u, OFF_SYS_FIELD(vbar_el1),
                     ~0x7FFull, false},
                    {0xD5182000u, OFF_SYS_FIELD(ttbr0_el1), ~0ull, false},
                    {0xD5182020u, OFF_SYS_FIELD(ttbr1_el1), ~0ull, false},
                    {0xD518A300u, OFF_SYS_FIELD(amair_el1), ~0ull, false},
                    {0xD518D020u, OFF_SYS_FIELD(contextidr_el1),
                     ~0ull, false},
                    {0xD5187400u, OFF_SYS_FIELD(par_el1), ~0ull, false},
                    {0xD5185100u, OFF_SYS_FIELD(afsr0_el1), ~0ull, false},
                    {0xD5185120u, OFF_SYS_FIELD(afsr1_el1), ~0ull, false},
                    {0xD51A0000u, OFF_SYS_FIELD(csselr_el1), ~0ull, false},
                    {0xD5181000u, OFF_SYS_FIELD(sctlr_el1), ~0ull, true},
                    {0xD5182040u, OFF_SYS_FIELD(tcr_el1), ~0ull, true},
                    {0xD518A200u, OFF_SYS_FIELD(mair_el1), ~0ull, true},
                    {0xD5181040u, OFF_SYS_FIELD(cpacr_el1), ~0ull, true},
                    {0xD518E100u, OFF_SYS_FIELD(cntkctl_el1), ~0ull, true},
                };
                uint32_t key = insn & 0xFFDFFFE0u;
                bool handled = false;
                for (size_t i = 0;
                     i < sizeof slot_regs / sizeof slot_regs[0]; i++) {
                    if (slot_regs[i].key != key) continue;
                    if (e->el == 0) goto sys_insn_exit;
                    if (is_mrs) {
                        int h = dst_reg(e, rt, false, &dst);
                        ew(e, enc_ldr_x(h, 19, slot_regs[i].off));
                        commit_dst(e, &dst);
                    } else if (slot_regs[i].ro) {
                        goto sys_insn_exit;
                    } else {
                        int src = src_reg(e, rt, false);
                        if (slot_regs[i].mask != ~0ull) {
                            emit_mov_imm64(e, 15, slot_regs[i].mask);
                            ew(e, 0x8A000000u | (15 << 16) |
                                      (src << 5) | 15); /* and */
                            src = 15;
                        }
                        ew(e, enc_str_x(src, 19, slot_regs[i].off));
                    }
                    handled = true;
                    break;
                }
                if (handled) break;
            }
            if (sys == 0xD53B0020u || sys == 0xD53B00E0u ||
                sys == 0xD53BE000u) {
                uint64_t val = sys == 0xD53B0020u ? 0xB444C004ull
                               : sys == 0xD53B00E0u ? 4ull
                               : (e->ctx->sys_cb.cntfrq
                                      ? e->ctx->sys_cb.cntfrq(
                                            e->ctx->sys_cb.opaque)
                                      : 62500000ull);
                int h = dst_reg(e, rt, false, &dst);
                emit_mov_imm64(e, h, val);
                commit_dst(e, &dst);
                break;
            }
            if (sys == 0xD53B4200u || sys == 0xD51B4200u ||
                sys == 0xD53B4400u || sys == 0xD51B4400u ||
                sys == 0xD53B4420u || sys == 0xD51B4420u) {
                /* NZCV/FPCR/FPSR: host pass-through below. */
            } else {
            sys_insn_exit:
                emit_trap_stub(e, DBT_KIND_SYS_INSN, d->pc, insn,
                               false, 0);
                return false;
            }
        } else if (!(sys == 0xD53B4200u || sys == 0xD51B4200u ||
                     sys == 0xD53B4400u || sys == 0xD51B4400u ||
                     sys == 0xD53B4420u || sys == 0xD51B4420u ||
                     sys == 0xD53BD040u || sys == 0xD51BD040u ||
                     sys == 0xD53BD060u ||
                     sys == 0xD53B0020u || sys == 0xD53B00E0u ||
                     sys == 0xD53BE000u)) {
            /* EL0 flat mode: only NZCV/FPCR/FPSR/TPIDR_EL0/
             * TPIDRRO_EL0(read)/CTR/DCZID/CNTFRQ are implemented;
             * every EL1 sysreg traps precisely. */
            emit_trap_stub(e, DBT_TRAP_SYSTEM, d->pc, insn, false, 0);
            return false;
        }
        if (sys == 0xD53B0020u || sys == 0xD53B00E0u ||
            sys == 0xD53BE000u) {
            /* Emulated EL0 constants (Phase 3): CTR_EL0 as on A15
             * (64B I/D lines), DCZID_EL0 BS=4 (64B DC ZVA block,
             * DZP=0), CNTFRQ_EL0 24 MHz. Deterministic so the
             * interpreter oracle agrees bit-exactly. CNTVCT/RNDR
             * stay trapping (nondeterministic). */
            uint64_t val = sys == 0xD53B0020u ? 0x8444C004ull
                           : sys == 0xD53B00E0u ? 4ull : 24000000ull;
            dst_t dst;
            int h = dst_reg(e, rt, false, &dst);
            emit_mov_imm64(e, h, val);
            commit_dst(e, &dst);
        } else if (sys == 0xD53BD040u || sys == 0xD53BD060u) { /* mrs tpidr */
            dst_t dst;
            int h = dst_reg(e, rt, false, &dst);
            ew(e, enc_ldur_x(h, 19,
                             sys == 0xD53BD040u ? DBT_RT_TPIDR : DBT_RT_TPIDRRO));
            commit_dst(e, &dst);
        } else if (sys == 0xD51BD040u) { /* msr tpidr */
            int s = src_reg(e, rt, false);
            ew(e, enc_stur_x(s, 19, DBT_RT_TPIDR));
        } else if (is_mrs) {
            dst_t dst;
            int h = dst_reg(e, rt, false, &dst);
            ew(e, set_field(insn, 4, 0, h));
            commit_dst(e, &dst);
        } else {
            int s = src_reg(e, rt, false);
            ew(e, set_field(insn, 4, 0, s));
        }
        break;
    }
    case K_LDST_SINGLE: return emit_ldst_single(e, d, nzcv_live_after);
    case K_LDST_PAIR: return emit_ldst_pair(e, d, nzcv_live_after);
    case K_LDST_LITERAL: return emit_ldst_literal(e, d);
    case K_EXCLUSIVE: return emit_exclusive(e, d, nzcv_live_after);
    case K_LDAPUR: {
        /* Unscaled imm9, no writeback; re-emit the RCPC form
         * itself (host A15/qemu support it) at the checked host
         * address in x14. */
        int size = F(insn, 31, 30), rn = F(insn, 9, 5), rt = F(insn, 4, 0);
        int imm9 = (int)((int32_t)(insn << 11) >> 23);
        load_base_offset_x13(e, rn, imm9);
        dst_t dst = {0, 0, false, -1};
        int rt_host = d->is_store ? src_reg(e, rt, false)
                                  : dst_reg(e, rt, false, &dst);
        bool clobbered;
        if (!mem_prologue(e, d, 1u << size, &clobbered)) return false;
        uint32_t host = set_field(insn, 20, 12, 0); /* imm9 = 0 */
        host = set_field(host, 9, 5, 14);
        host = set_field(host, 4, 0, rt_host);
        ew(e, host);
        if (!d->is_store) commit_dst(e, &dst);
        mem_epilogue(e, d, 1u << size, clobbered, nzcv_live_after, -1);
        return true;
    }
    case K_DC_ZVA: {
        if (e->sys && e->el == 0 &&
            !(e->ctx->state->sys.sctlr_el1 & (1ull << 14))) {
            emit_trap_stub(e, DBT_KIND_SYS_INSN, d->pc, insn, false, 0);
            return false; /* DZE=0: EL0 DC ZVA traps */
        }
        /* Zero the 64B block containing the guest address
         * (DCZID BS=4). Whole block bounds-checked; SMC span
         * check like a store (it writes guest memory). */
        int rt = F(insn, 4, 0);
        load_base_x13(e, rt);
        ew(e, 0x927AE400u | (13 << 5) | 13); /* and x13, x13, #-64 */
        bool clobbered;
        if (!mem_prologue(e, d, 64, &clobbered)) return false;
        for (int i = 0; i < 4; i++)
            ew(e, 0xA9000000u | (((i * 16 / 8) & 0x7F) << 15) |
                      (31 << 10) | (14 << 5) | 31); /* stp xzr,xzr,[x14,#i*16] */
        mem_epilogue(e, d, 64, clobbered, nzcv_live_after, -1);
        return true;
    }
    case K_LSE:
    case K_CAS: return emit_lse_cas(e, d, nzcv_live_after);
    case K_CASP: return emit_casp(e, d, nzcv_live_after);
    case K_SIMD_LDST_MULTI:
    case K_SIMD_LDST_SINGLE: return emit_simd_ldst(e, d, nzcv_live_after);

    case K_B_BL: {
        /* BL is excluded from loop versions (eligibility); plain B
         * self/side exits canonicalize in their stubs. */
        if (e->loop_active) loop_branch_commit(e, d);
        else cache_commit_dirty(e);
        if (BIT(insn, 31)) /* BL: guest x30 (host x30) = pc+4 */
            emit_return_addr(e, d->pc + 4);
        nzcv_ensure_host(e); /* inline restore: exit direct-chains */
        int xi = add_exit(e, d->target, d->pc, false);
        loop_exit_masks(e, xi);
        e->exits[xi].branch_idx = e->n;
        e->exits[xi].branch_kind = 0;
        ew(e, enc_b(0));
        return false;
    }
    case K_BCOND: {
        int cond = F(insn, 3, 0);
        if (cond >= 14) { /* AL/NV: unconditional */
            if (e->loop_active) loop_branch_commit(e, d);
            else cache_commit_dirty(e);
            nzcv_ensure_host(e);
            int xi = add_exit(e, d->target, d->pc, false);
            loop_exit_masks(e, xi);
            e->exits[xi].branch_idx = e->n;
            ew(e, enc_b(0));
            return false;
        }
        /* Merged backedge: taken path is the hot loop iteration.
         * Commit cache inline (not in the taken stub) so the exit
         * stays direct-chain eligible; deferring to the stub set
         * cache_dirty_mask, which disables direct patching and
         * forced stub+budget hop per iteration (fib_iter +88%
         * in build 8). Fallthrough pays the same stores once. */
        int defer = e->loop_active ? 0 : self_loop_defer(e, d);
        if (e->loop_active) loop_branch_commit(e, d);
        else if (!defer && (!e->cur_merged || d->target <= d->pc))
            cache_commit_dirty(e);
        int xi = add_exit(e, d->target, d->pc, false);
        if (defer) {
            e->exits[xi].cache_dirty_mask = 0;
            e->exits[xi].cache_budget_mask = defer;
        }
        loop_exit_masks(e, xi);
        e->exits[xi].branch_idx = e->n;
        e->exits[xi].branch_kind = 1;
        ew(e, enc_bcond(cond, 0));
        if (e->cur_merged) {
            if (defer) cache_commit_dirty(e); /* fallthrough only */
            return true;
        }
        add_exit(e, d->pc + 4, d->pc, true);
        return false;
    }
    case K_CBZ: {
        int rt_host = src_reg(e, F(insn, 4, 0), false);
        int defer = e->loop_active ? 0 : self_loop_defer(e, d);
        if (e->loop_active) loop_branch_commit(e, d);
        else if (!defer && (!e->cur_merged || d->target <= d->pc))
            cache_commit_dirty(e); /* merged backedge: see K_BCOND */
        nzcv_ensure_host(e); /* cbz doesn't consume flags; restoring
                                here makes the exit direct-chainable
                                and covers the fallthrough too */
        int xi = add_exit(e, d->target, d->pc, false);
        if (defer) {
            e->exits[xi].cache_dirty_mask = 0;
            e->exits[xi].cache_budget_mask = defer;
        }
        loop_exit_masks(e, xi);
        e->exits[xi].branch_idx = e->n;
        e->exits[xi].branch_kind = 2;
        ew(e, enc_cbz(rt_host, BIT(insn, 24), BIT(insn, 31), 0));
        if (e->cur_merged) {
            if (defer) cache_commit_dirty(e);
            return true;
        }
        add_exit(e, d->pc + 4, d->pc, true);
        return false;
    }
    case K_TBZ: {
        int rt_host = src_reg(e, F(insn, 4, 0), false);
        int defer = e->loop_active ? 0 : self_loop_defer(e, d);
        if (e->loop_active) loop_branch_commit(e, d);
        else if (!defer && (!e->cur_merged || d->target <= d->pc))
            cache_commit_dirty(e); /* merged backedge: see K_BCOND */
        nzcv_ensure_host(e);
        int bit = (BIT(insn, 31) << 5) | F(insn, 23, 19);
        int xi = add_exit(e, d->target, d->pc, false);
        if (defer) {
            e->exits[xi].cache_dirty_mask = 0;
            e->exits[xi].cache_budget_mask = defer;
        }
        loop_exit_masks(e, xi);
        e->exits[xi].branch_idx = e->n;
        e->exits[xi].branch_kind = 3;
        ew(e, enc_tbz(rt_host, bit, BIT(insn, 24), 0));
        if (e->cur_merged) {
            if (defer) cache_commit_dirty(e);
            return true;
        }
        add_exit(e, d->pc + 4, d->pc, true);
        return false;
    }
    case K_BR_BLR_RET: {
        /* Build 7: inline budget + PIC/icache at the terminal (no
         * stub hop, no mov x13 snapshot except blr x30). All insns
         * flag-free after nzcv_ensure_host, so host NZCV == guest
         * NZCV on hit and miss paths. Budget counted exactly once
         * before any compare. PIC hit slot 0 (ret, infinite
         * budget): cbz + ldr/eor/cbnz/b = 5 host insns (was 12);
         * slot 1 hit = 8. Bimorphic (build 8): two-caller ret
         * sites (qsort_rec) hit instead of ping-ponging a
         * monomorphic PIC into demotion. */
        int rn = F(insn, 9, 5);
        bool is_blr = (insn & 0xFFFFFC1Fu) == 0xD63F0000u;
        bool is_br = (insn & 0xFFFFFC1Fu) == 0xD61F0000u;
        nzcv_ensure_host(e);
        int src = src_reg(e, rn, false);
        /* Indirect terminals are excluded from loop versions:
         * icache/PIC would jump to a foreign normal entry with
         * remapped residency still live. */
        assert(!e->loop_active);
        cache_commit_dirty(e);
        if (is_blr && rn == 30) {
            ew(e, enc_mov_reg(13, 30)); /* snapshot before x30 write */
            src = 13;
        }
        if (is_blr) emit_return_addr(e, d->pc + 4);
        e->has_indirect = true;
        e->indirect_pc = d->pc;
        e->indirect_src = src;
        /* EL1 PIC (2026-12-23): sys indirect branches (br/blr/ret)
         * also get the bimorphic PIC. Kernel indirect exits were
         * 52.7M in one Arch boot leg -- the 4096-entry sys icache
         * thrashes on the kernel working set, and every miss is a
         * dispatcher round-trip. A per-site PIC hit bypasses the
         * icache entirely. Class safety: the dispatcher arms a
         * slot ONLY for high-VA (TTBR1/global) targets, whose
         * block class is ASID-independent, so the exact-pc compare
         * is sufficient (EL is invariant across an indirect branch
         * and the owner block only runs at its own EL). Low-VA
         * targets are never armed -- the same VA under another
         * ASID is different code -- they fall through to the
         * class-checked icache check emitted after the slots.
         * SMC/TLBI freeing the target block unpatches the slot via
         * the incoming list, exactly as EL0. */
        e->indirect_pic = e->sys || !is_br;
        if (!e->sys && is_br) {
            /* Build 12 R4: EL0 br carries no in-code budget
             * sequence (-1 executed insn on the infinite path,
             * the vm dispatch br). Finite runs flush the icache
             * and suppress fills (set_budget_mode/dbt_icache_fill),
             * so every finite br misses to the dispatcher, which
             * counts budget precisely there. PIC ret/blr keep
             * in-code counting; sys keeps the sequence. */
            e->ind_budget_cbz = e->ind_budget_cbnz = -1;
            e->ind_budget_b = -1;
        } else {
            e->ind_budget_cbz = e->n;
            ew(e, enc_cbz(8, false, true, 0));
            ew(e, enc_sub_imm(8, 8, 1, 0));
            e->ind_budget_cbnz = e->n;
            ew(e, enc_cbz(8, true, true, 0));
            e->ind_budget_b = e->n;
            ew(e, enc_b(0)); /* budget exhausted stub */
        }
        if (e->indirect_pic) {
            for (int s = 0; s < 2; s++) {
                e->ind_pic_ldr[s] = e->n;
                ew(e, 0x58000010u); /* ldr x16,[pc,#tag_lit] */
                ew(e, 0xCA000000u | (src << 16) | (16 << 5) | 16);
                /* eor x16,x16,src (exact; tag 0 = uninstalled) */
                e->ind_pic_cbnz[s] = e->n;
                ew(e, enc_cbz(16, true, true, 0));
                /* slot 0 cbnz -> slot 1 check; slot 1 cbnz -> miss */
                e->ind_pic_patch[s] = e->n;
                ew(e, enc_b(0)); /* PATCH: b target, initially b miss */
            }
            if (e->sys) {
                /* PIC miss (incl. never-armed low-VA targets) falls
                 * through to the class-checked icache; only an
                 * icache miss exits to the dispatcher, which is
                 * where slots get armed. */
                e->ind_pic_fall = e->n;
                emit_icache_check(e, src);
            }
        } else {
            emit_icache_check(e, src);
        }
        return false;
    }

    case K_FP1: {
        int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
        int rn_h = v_src(e, rn, 16), rd_h = v_dst(rd, 16);
        uint32_t host = set_field(set_field(insn, 9, 5, rn_h), 4, 0, rd_h);
        ew(e, host);
        v_commit(e, rd, rd_h);
        break;
    }
    case K_FP2:
    case K_FP_CSEL: {
        int rd = F(insn, 4, 0), rn = F(insn, 9, 5), rm = F(insn, 20, 16);
        int rn_h = v_src(e, rn, 16), rm_h = v_src(e, rm, 17);
        int rd_h = v_dst(rd, 16);
        uint32_t host = set_field(insn, 9, 5, rn_h);
        host = set_field(host, 20, 16, rm_h);
        host = set_field(host, 4, 0, rd_h);
        ew(e, host);
        v_commit(e, rd, rd_h);
        break;
    }
    case K_FP3: {
        int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
        int rm = F(insn, 20, 16), ra = F(insn, 14, 10);
        int rn_h = v_src(e, rn, 16), rm_h = v_src(e, rm, 17);
        int ra_h = v_src(e, ra, 18), rd_h = v_dst(rd, 16);
        uint32_t host = set_field(insn, 9, 5, rn_h);
        host = set_field(host, 20, 16, rm_h);
        host = set_field(host, 14, 10, ra_h);
        host = set_field(host, 4, 0, rd_h);
        ew(e, host);
        v_commit(e, rd, rd_h);
        break;
    }
    case K_FP_CMP: {
        int rn = F(insn, 9, 5), rm = F(insn, 20, 16);
        int rn_h = v_src(e, rn, 16);
        uint32_t host = set_field(insn, 9, 5, rn_h);
        if (F(insn, 11, 10) == 1 || !(F(insn, 4, 0) & 8)) {
            /* FCCMP/FCCMPE always reg; FCMP reg form */
            int rm_h = v_src(e, rm, 17);
            host = set_field(host, 20, 16, rm_h);
        }
        ew(e, host);
        break;
    }
    case K_FP_IMM: {
        int rd = F(insn, 4, 0), rd_h = v_dst(rd, 16);
        ew(e, set_field(insn, 4, 0, rd_h));
        v_commit(e, rd, rd_h);
        break;
    }
    case K_FP_CONVERT: {
        int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
        int opc = F(insn, 18, 16), type = F(insn, 23, 22);
        if (opc <= 1 || opc == 4 || opc == 5 || opc == 6) { /* FP -> GP */
            int rn_h = v_src(e, rn, 16);
            dst_t dst;
            int h = dst_reg(e, rd, false, &dst);
            uint32_t host = set_field(insn, 9, 5, rn_h);
            host = set_field(host, 4, 0, h);
            ew(e, host);
            commit_dst(e, &dst);
        } else { /* GP -> FP */
            int s = src_reg(e, rn, false);
            int rd_h = v_dst(rd, 16);
            if (type == 2 && vpin_host(rd) < 0)
                load_v(e, rd, 16); /* top half: preserve low */
            uint32_t host = set_field(insn, 9, 5, s);
            host = set_field(host, 4, 0, rd_h);
            ew(e, host);
            v_commit(e, rd, rd_h);
        }
        break;
    }

    case K_SIMD_MODIMM: {
        int rd = F(insn, 4, 0), rd_h = v_dst(rd, 16);
        if (simd_preload_dest(d) && vpin_host(rd) < 0) load_v(e, rd, 16);
        ew(e, set_field(insn, 4, 0, rd_h));
        v_commit(e, rd, rd_h);
        break;
    }
    case K_SIMD_PERMUTE:
        if (!BIT(insn, 21) && F(insn, 11, 10) == 0) {
            /* TBL/TBX: table Rn..Rn+len -> v16.., index Rm -> v20,
             * dest v21 (preloaded for TBX). */
            int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
            int rm = F(insn, 20, 16), len = F(insn, 14, 13);
            for (int i = 0; i <= len; i++)
                load_v(e, (rn + i) & 31, 16 + i);
            load_v(e, rm, 20);
            if (BIT(insn, 12)) load_v(e, rd, 21); /* TBX */
            uint32_t host = set_field(insn, 9, 5, 16);
            host = set_field(host, 20, 16, 20);
            host = set_field(host, 4, 0, 21);
            ew(e, host);
            store_v(e, rd, 21);
            break;
        }
        emit_simd_rename(e, d, true, simd_preload_dest(d));
        break;
    case K_SIMD_3SAME:
    case K_SIMD_3DIFF:
    case K_SIMD_EXT:
    case K_SIMD_EXTRA:
        emit_simd_rename(e, d, true, simd_preload_dest(d));
        break;
    case K_SIMD_BYELEM: {
        int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
        int size = F(insn, 23, 22), opc = F(insn, 15, 12);
        /* 4-bit Rm forms (M is an index bit): H int (size1, except
         * FCMLA which is 5-bit), FP16 elem (size0 opc1/5/9),
         * FMLAL family (size2 opc0/4 U0, opc8/12 U1, Q=1),
         * BFMLALB/T by-element (size3 opc15 U0, BF16 index M/L/H).
         * Host Rm must be <= v15. Build 15: v0-v7 are pinned guest
         * regs, so an unpinned rm (8-15) borrows a pinned host reg
         * k not in {rd,rn} with guest vk saved to / restored from
         * its state slot around the insn; pinned rm renames in
         * place. 5-bit forms rename like SIMD (M/Rm4 = host reg). */
        bool rm4 = (size == 1 && !(opc == 15 && !BIT(insn, 29)) &&
                    !((opc == 1 || opc == 3 || opc == 5 || opc == 7) &&
                      BIT(insn, 29))) ||
                   (size == 3 && opc == 15 && !BIT(insn, 29)) ||
                   (size == 0 && opc != 15) ||
                   (size == 2 && BIT(insn, 30) &&
                    ((opc == 0 && !BIT(insn, 29)) ||
                     (opc == 4 && !BIT(insn, 29)) ||
                     (opc == 8 && BIT(insn, 29)) ||
                     (opc == 12 && BIT(insn, 29))));
        int rm = rm4 ? F(insn, 19, 16)
                     : ((BIT(insn, 20) << 4) | F(insn, 19, 16));
        int rn_h = v_src(e, rn, 16);
        int borrow = -1, rm_h;
        if (rm4 && vpin_host(rm) < 0) {
            borrow = 7;
            while (borrow == rd || borrow == rn) borrow--;
            ew(e, enc_str_q(borrow, 19, OFF_V(borrow))); /* sync vk */
            load_v(e, rm, borrow);
            rm_h = borrow;
        } else {
            rm_h = v_src(e, rm, 17);
        }
        int rd_host;
        if (simd_preload_dest(d) && vpin_host(rd) < 0) {
            load_v(e, rd, 18); rd_host = 18;
        } else rd_host = v_dst(rd, 16);
        uint32_t host = set_field(insn, 9, 5, rn_h);
        if (rm4) {
            host = set_field(host, 19, 16, rm_h); /* M preserved */
        } else {
            host = set_field(host, 20, 20, rm_h >> 4);
            host = set_field(host, 19, 16, rm_h & 15);
        }
        host = set_field(host, 4, 0, rd_host);
        ew(e, host);
        v_commit(e, rd, rd_host);
        if (borrow >= 0)
            ew(e, enc_ldr_q(borrow, 19, OFF_V(borrow))); /* restore vk */
        break;
    }
    case K_SIMD_2MISC:
    case K_SIMD_SHIFTIMM:
    case K_SIMD_ACROSS:
        emit_simd_rename(e, d, false, simd_preload_dest(d));
        break;
    case K_SIMD_CRYPTO: {
        /* Pinned regs rename in place; unpinned rn->v16, rm->v17,
         * ra->v18 (EOR3/BCAX), rd->v16 or v18 with dest preload
         * for accumulating forms. Host reads all sources before
         * writing dest, so rd aliasing the rn scratch is safe
         * when dest is not an input. */
        int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
        bool three = (insn & 0xFFE00000u) == 0x5E000000u ||
                     (insn & 0xFFE00000u) == 0xCE600000u ||
                     (insn & 0xFFE00000u) == 0xCE800000u;
        bool four = (insn & 0xFFE08000u) == 0xCE000000u ||
                    (insn & 0xFFE08000u) == 0xCE200000u;
        int rn_h = v_src(e, rn, 16);
        int rm_h = (three || four) ? v_src(e, F(insn, 20, 16), 17) : 17;
        int ra_h = 18, rd_host;
        if (four) {
            ra_h = v_src(e, F(insn, 14, 10), 18);
            rd_host = v_dst(rd, 16);
        } else if (simd_preload_dest(d) && vpin_host(rd) < 0) {
            load_v(e, rd, 18); rd_host = 18;
        } else rd_host = v_dst(rd, 16);
        uint32_t host = set_field(insn, 9, 5, rn_h);
        if (three || four) host = set_field(host, 20, 16, rm_h);
        if (four) host = set_field(host, 14, 10, ra_h);
        host = set_field(host, 4, 0, rd_host);
        ew(e, host);
        v_commit(e, rd, rd_host);
        break;
    }
    case K_SIMD_COPY: {
        int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
        int imm4 = F(insn, 14, 11);
        int rd_h = v_dst(rd, 16);
        if (!BIT(insn, 29) && imm4 == 0) { /* dup element */
            int rn_h = v_src(e, rn, 17);
            uint32_t host = set_field(insn, 9, 5, rn_h);
            ew(e, set_field(host, 4, 0, rd_h));
            v_commit(e, rd, rd_h);
        } else if (!BIT(insn, 29) && imm4 == 1) { /* dup GP */
            int s = src_reg(e, rn, false);
            uint32_t host = set_field(insn, 9, 5, s);
            ew(e, set_field(host, 4, 0, rd_h));
            v_commit(e, rd, rd_h);
        } else if (!BIT(insn, 29) && imm4 == 3) { /* ins GP */
            if (vpin_host(rd) < 0) load_v(e, rd, 16);
            int s = src_reg(e, rn, false);
            uint32_t host = set_field(insn, 9, 5, s);
            ew(e, set_field(host, 4, 0, rd_h));
            v_commit(e, rd, rd_h);
        } else if (!BIT(insn, 29) && (imm4 == 5 || imm4 == 7)) { /* smov/umov */
            int rn_h = v_src(e, rn, 16);
            dst_t dst;
            int h = dst_reg(e, rd, false, &dst);
            uint32_t host = set_field(insn, 9, 5, rn_h);
            ew(e, set_field(host, 4, 0, h));
            commit_dst(e, &dst);
        } else { /* ins element */
            if (vpin_host(rd) < 0) load_v(e, rd, 16);
            int rn_h = v_src(e, rn, 17);
            uint32_t host = set_field(insn, 9, 5, rn_h);
            ew(e, set_field(host, 4, 0, rd_h));
            v_commit(e, rd, rd_h);
        }
        break;
    }
    default:
        emit_trap_stub(e, DBT_TRAP_UNIMPLEMENTED, d->pc, insn, false, 0);
        return false;
    }

    if (d->nzcv_def) {
        e->host_valid = true;
        e->x17_valid = false;
    }
    return true;
}

/* Emit one direct-exit stub. Layout:
 *   [msr nzcv,x17]            (if flags saved in x17)
 *   backedge only: budget check sequence + budget-exhausted exit body
 *   patch word: nop (patched to b target when chained)
 *   owner store: fault_addr = this block's guest pc (only executed
 *     when unchained; the chained b jumps over it). The dispatcher
 *     needs the owner: chained execution exits through stubs of
 *     blocks other than the dispatch-entry block, and patching the
 *     entry block's exit silently never chained those exits (the
 *     sieve 1.7M-dispatcher-entries bug).
 *   exit body (kind=DIRECT, trap_insn=exit index)
 * Budget check (no flag clobber, counter in host x8): cbz inf->patch;
 *   sub x8,#1; cbnz ->patch; fall into budget exit body.
 * x8 holds remaining+1 (0 = infinite); trampoline fills/spills it
 * from/to state.budget, set by dbt_run. */
static void emit_exit_stub(emit *e, int xi) {
    exit_info *x = &e->exits[xi];
    int stub_start = e->n;
    /* Merged-branch exit: cache slots dirty at the branch commit
     * here (taken path only; fallthrough paid nothing). Loop
     * version non-backedge exits canonicalize here instead
     * (remapped stores + displaced reloads + cache mask), before
     * the patch word / exit body: chained arrival at the target
     * is canonical residency into its normal entry. The loop
     * self-backedge stub does NOT canonicalize on the chain path
     * (patch word -> loop_entry, residency live); only its
     * budget-exhaust path below does. */
    if (e->loop_active && x->loop_backedge)
        for (int slot = 0; slot < 2; slot++)
            if ((x->loop_reload_mask >> slot) & 1) {
                ew(e, enc_ldr_x(cache_host(slot), 19,
                                cache_state_off(e->cache_guest[slot])));
                e->stat_loop_shuffle++;
            }
    if (e->loop_active && !x->loop_backedge)
        emit_canonicalize(e, x->cache_dirty_mask);
    else
        for (int slot = 0; slot < 2; slot++)
            if ((x->cache_dirty_mask >> slot) & 1)
                ew(e, enc_str_x(cache_host(slot), 19,
                                cache_state_off(e->cache_guest[slot])));
    if (x->nzcv_restore) ew(e, enc_msr_nzcv(17));
    if (x->backedge) {
        /* Budget counter lives in host x8 (trampoline fill/spill);
         * 0 = infinite. Flag-free, 3 insns on the taken path. */
        int cbz_idx = e->n;
        ew(e, enc_cbz(8, false, true, 0));
        ew(e, enc_sub_imm(8, 8, 1, 0));
        int cbnz_idx = e->n;
        ew(e, enc_cbz(8, true, true, 0));
        if (e->loop_active && x->loop_backedge)
            emit_canonicalize(e, x->cache_budget_mask);
        else
            for (int slot = 0; slot < 2; slot++)
                if ((x->cache_budget_mask >> slot) & 1)
                    ew(e, enc_str_x(cache_host(slot), 19,
                                    cache_state_off(e->cache_guest[slot])));
        emit_exit_body(e, x->target, DBT_TRAP_BUDGET, -1, false);
        x->patch_word_idx = e->n;
        ew(e, NOP_WORD);
        e->buf[cbz_idx] = enc_cbz(8, false, true,
                                  x->patch_word_idx - cbz_idx);
        e->buf[cbnz_idx] = enc_cbz(8, true, true,
                                   x->patch_word_idx - cbnz_idx);
    } else {
        x->patch_word_idx = e->n;
        ew(e, NOP_WORD);
    }
    /* Loop self-backedge, unchained path: the patch word above is
     * a nop until the dispatcher chains this exit, so execution
     * falls through here to the dispatcher exit. Canonicalize
     * first (same mask as budget exhaust): the dispatcher
     * re-enters through the normal entry shuffle, which spills
     * displaced pins and reloads remapped/cache regs from state
     * -- without this, a self exit taken for the first time (or
     * after SMC unchain) leaks live residency into stale state
     * and the shuffle reloads the stale values, losing the last
     * iteration's writes. The chained patch word branches
     * straight to loop_entry and skips this. */
    if (e->loop_active && x->loop_backedge)
        emit_canonicalize(e, x->cache_budget_mask);
    emit_mov_imm64(e, 16, e->block_pc);
    ew(e, enc_str_x(16, 19, OFF_FAULT));
    emit_exit_body(e, x->target, DBT_KIND_DIRECT, xi, false);
    /* Direct-chain eligibility: forward exit (no budget check to
     * skip), host NZCV valid (no msr restore to skip), body branch
     * present. The dispatcher may then patch the body branch itself
     * straight to the target block; the stub remains for the
     * unchained path and SMC unchain restores the branch to it. */
    /* Loop version: only the self-backedge may direct-patch
     * (straight to loop_entry, residency live). Every other exit
     * must run its stub canonicalize first, so direct patching
     * it would leak remapped residency into a foreign block. */
    if (!x->nzcv_restore && !x->no_chain && x->branch_idx >= 0 &&
        !x->cache_dirty_mask && !x->loop_reload_mask &&
        (!e->loop_active || x->loop_backedge))
        x->direct_word_idx = x->branch_idx; /* backedge: runtime only
            patches direct in infinite-budget mode (budget stub skip) */
    /* Patch body branch to stub start. */
    if (x->branch_idx >= 0) {
        int64_t off = stub_start - x->branch_idx;
        uint32_t w = e->buf[x->branch_idx];
        switch (x->branch_kind) {
        case 0: e->buf[x->branch_idx] = enc_b(off); break;
        case 1: e->buf[x->branch_idx] = enc_bcond(w & 0xF, off); break;
        case 2: e->buf[x->branch_idx] =
                    set_field(w, 23, 5, (int)(off & 0x7FFFF)); break;
        case 3: e->buf[x->branch_idx] =
                    set_field(w, 18, 5, (int)(off & 0x3FFF)); break;
        }
    }
}

/* ---- intra-block const propagation / peepholes (Phase 2) ---- */
static void emit_const_to_guest(emit *e, int rd, uint64_t val) {
    dst_t dst;
    int h = dst_reg(e, rd, false, &dst);
    /* EL0: x22 = guest_base, so constants near it (adr/adrp+add
     * targets in the guest window) materialize in one add/sub
     * instead of a movz/movk pair. */
    bool done = false;
    if (!e->sys) {
        int64_t off = (int64_t)(val - e->ctx->cfg.guest_base);
        int64_t mag = off >= 0 ? off : -off;
        if (mag < 4096) {
            ew(e, off >= 0 ? enc_add_imm(h, 22, (int)mag, 0)
                           : enc_sub_imm(h, 22, (int)mag, 0));
            done = true;
        } else if ((mag & 0xFFF) == 0 && (mag >> 12) < 4096) {
            ew(e, off >= 0 ? enc_add_imm(h, 22, (int)(mag >> 12), 1)
                           : enc_sub_imm(h, 22, (int)(mag >> 12), 1));
            done = true;
        }
    }
    if (!done) emit_mov_imm64(e, h, val);
    commit_dst(e, &dst);
}
static uint64_t adr_value(const dbt_decoded *d) {
    uint32_t insn = d->insn;
    int64_t imm = sext((uint64_t)F(insn, 23, 5) << 2 | F(insn, 30, 29), 21);
    return BIT(insn, 31) ? ((d->pc & ~0xFFFull) + (uint64_t)(imm << 12))
                         : (d->pc + (uint64_t)imm);
}
/* If this instruction's GP result is a known constant, report it.
 * Reads e->const_* state from before the instruction. */
static bool pending_const(emit *e, const dbt_decoded *d, int *reg,
                          uint64_t *val) {
    uint32_t insn = d->insn;
    int rd = F(insn, 4, 0);
    switch (d->kind) {
    case K_ADR:
        if (rd == 31) return false;
        *reg = rd; *val = adr_value(d); return true;
    case K_MOVE_WIDE: {
        if (rd == 31) return false;
        int opc = F(insn, 30, 29), hw = F(insn, 22, 21);
        uint64_t imm = (uint64_t)F(insn, 20, 5) << (16 * hw);
        if (opc == 2) *val = imm;                       /* movz */
        else if (opc == 0) *val = ~imm;                 /* movn */
        else if (opc == 3 && e->const_valid[rd])        /* movk */
            *val = (e->const_val[rd] & ~(0xFFFFull << (16 * hw))) | imm;
        else return false;
        if (!BIT(insn, 31)) *val = (uint32_t)*val;
        *reg = rd; return true;
    }
    case K_ADD_SUB_IMM: {
        int rn = F(insn, 9, 5);
        if (BIT(insn, 29) || rd == 31 || rn == 31 ||
            !e->const_valid[rn])
            return false;
        uint64_t imm = (uint64_t)F(insn, 21, 10) << (BIT(insn, 22) ? 12 : 0);
        *val = BIT(insn, 30) ? e->const_val[rn] - imm
                             : e->const_val[rn] + imm;
        if (!BIT(insn, 31)) *val = (uint32_t)*val;
        *reg = rd; return true;
    }
    case K_DP_LOGICAL_SHIFT: {
        /* mov rd, rm  ==  orr rd, xzr, rm (no shift, N=0) */
        int rn = F(insn, 9, 5), rm = F(insn, 20, 16);
        if (F(insn, 30, 29) != 1 || BIT(insn, 21) || rn != 31 ||
            F(insn, 15, 10) != 0 || rd == 31 || rm == 31 ||
            !e->const_valid[rm])
            return false;
        *val = BIT(insn, 31) ? e->const_val[rm]
                             : (uint32_t)e->const_val[rm];
        *reg = rd; return true;
    }
    default:
        return false;
    }
}
/* Known-zero bits this instruction's GP result provably has
 * (build 14 V6). Reads pre-instruction known_zero state. Narrow
 * producers only; anything unanalyzed returns false and the
 * register's bits are cleared by apply_writes/note_write. */
static bool pending_known_zero(emit *e, const dbt_decoded *d, int *reg,
                               uint64_t *kz) {
    uint32_t insn = d->insn;
    int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
    switch (d->kind) {
    case K_LOGICAL_IMM: {
        uint64_t mask;
        if (F(insn, 30, 29) != 0 || rd == 31 ||
            !decode_bitmask_emit(insn, &mask))
            return false; /* AND only; rd=31 is SP */
        *kz = ~mask;
        if (rn < 31) *kz |= e->known_zero[rn];
        *reg = rd; return true;
    }
    case K_BITFIELD: {
        /* UBFX form only: UBFM with immr <= imms, width=imms-immr+1,
         * result < 2^width (W form also zero-extends). */
        int immr = F(insn, 21, 16), imms = F(insn, 15, 10);
        if (F(insn, 30, 29) != 2 || rd == 31 || immr > imms)
            return false;
        int width = imms - immr + 1;
        if (width >= 64) return false;
        *kz = ~((1ull << width) - 1);
        *reg = rd; return true;
    }
    case K_LDST_SINGLE: {
        /* Unsigned narrow load: ldrb/ldrh/ldr w zero-extend.
         * opc: 0 store, 1 load unsigned, 2/3 sign-extending. */
        int size = F(insn, 31, 30), opc = F(insn, 23, 22);
        int form = F(insn, 25, 24);
        bool wb = form != 1 && !BIT(insn, 21) &&
                  (F(insn, 11, 10) == 1 || F(insn, 11, 10) == 3);
        if (BIT(insn, 26) || opc != 1 || size >= 3 || rd == 31 ||
            (wb && rn == rd))
            return false;
        *kz = ~((1ull << (8u << size)) - 1);
        *reg = rd; return true;
    }
    case K_LDST_LITERAL:
        if (BIT(insn, 26) || F(insn, 31, 30) != 0 || rd == 31)
            return false; /* ldr w, literal only */
        *kz = ~0xFFFFFFFFull;
        *reg = rd; return true;
    default:
        return false;
    }
}
/* Invalidate const/range state for every GP register this
 * instruction may write. Conservative: unanalyzed kinds clear all.
 * Called after emission; a pending const (above) is applied after
 * this, so the just-computed constant survives. */
static void apply_writes(emit *e, const dbt_decoded *d) {
    uint32_t insn = d->insn;
    int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
    switch (d->kind) {
    case K_HINT: case K_BARRIER: case K_CCMP: case K_FP_CMP:
    case K_BCOND: case K_CBZ: case K_TBZ:
    case K_FP1: case K_FP2: case K_FP3: case K_FP_IMM: case K_FP_CSEL:
    case K_SIMD_MODIMM: case K_SIMD_3SAME: case K_SIMD_2MISC:
    case K_SIMD_SHIFTIMM: case K_SIMD_ACROSS: case K_SIMD_EXT:
    case K_SIMD_PERMUTE: case K_SIMD_3DIFF: case K_SIMD_BYELEM:
    case K_SIMD_CRYPTO: case K_SIMD_EXTRA:
        return; /* no GP write */
    case K_DC_ZVA:
        e->addr.valid = false; /* x13 formed the zeroing address */
        return;
    case K_LDAPUR:
        e->addr.valid = false; /* x13 formed this address */
        if (!d->is_store) note_write(e, rd);
        return;
    case K_ADR: case K_MOVE_WIDE: case K_BITFIELD: case K_EXTR:
    case K_DP_LOGICAL_SHIFT: case K_DP_ADDSUB_SHIFT: case K_ADC_SBC:
    case K_CSEL: case K_DP1: case K_DP2: case K_DP3:
        note_write(e, rd); return;
    case K_ADD_SUB_IMM: case K_DP_ADDSUB_EXT:
        note_write(e, rd == 31 && !BIT(insn, 29) ? 31 : rd); return;
    case K_LOGICAL_IMM:
        note_write(e, rd == 31 && F(insn, 30, 29) != 3 ? 31 : rd);
        return;
    case K_LDST_SINGLE: {
        int form = F(insn, 25, 24);
        bool wb = form != 1 && !BIT(insn, 21) &&
                  (F(insn, 11, 10) == 1 || F(insn, 11, 10) == 3);
        if (!d->is_store && !BIT(insn, 26)) note_write(e, rd);
        if (wb) note_write(e, rn);
        return;
    }
    case K_LDST_PAIR: {
        int mode = F(insn, 24, 23);
        if (BIT(insn, 22) && !BIT(insn, 26)) {
            note_write(e, rd);
            note_write(e, F(insn, 14, 10));
        }
        if (mode == 1 || mode == 3) note_write(e, rn);
        return;
    }
    case K_LDST_LITERAL:
        if (!BIT(insn, 26)) note_write(e, rd);
        return;
    case K_EXCLUSIVE:
        e->addr.valid = false; /* x13 formed this address */
        if (BIT(insn, 22)) {
            note_write(e, rd);
            if (BIT(insn, 21)) note_write(e, F(insn, 14, 10));
        } else {
            note_write(e, F(insn, 20, 16)); /* status Rs */
        }
        return;
    case K_LSE:
        e->addr.valid = false;
        note_write(e, rd); return;
    case K_CAS:
        e->addr.valid = false;
        note_write(e, F(insn, 20, 16)); return;
    case K_CASP:
        e->addr.valid = false;
        note_write(e, F(insn, 20, 16));
        note_write(e, F(insn, 20, 16) + 1);
        return;
    case K_SIMD_LDST_MULTI: case K_SIMD_LDST_SINGLE:
        e->addr.valid = false; /* x13 formed this address */
        if (BIT(insn, 23)) note_write(e, rn); /* post-index wb */
        return;
    case K_FP_CONVERT: {
        int opc = F(insn, 18, 16);
        if (opc <= 1 || opc == 4 || opc == 5 || opc == 6)
            note_write(e, rd);
        return;
    }
    case K_SIMD_COPY: {
        /* SMOV/UMOV (U=0, imm4=5/7) write a GP register. The old
         * field split (op=bits[15:14]) never matched, leaving stale
         * const state for rd -- same root cause as B6. */
        int imm4 = F(insn, 14, 11);
        if (!BIT(insn, 29) && (imm4 == 5 || imm4 == 7))
            note_write(e, rd);
        return;
    }
    case K_MRS_MSR: {
        if (BIT(insn, 21)) note_write(e, rd); /* mrs */
        uint32_t sys = insn & 0xFFFFFFE0u;
        if (sys == 0xD5184100u || sys == 0xD51C4100u || /* SP_ELx */
            sys == 0xD5184200u ||                        /* SPSel */
            (insn & 0xFFFFFE1Fu) == 0xD500401Fu)         /* SPSel imm */
            note_write(e, 31); /* active SP may change */
        return;
    }
    case K_B_BL:
        if (BIT(insn, 31)) note_write(e, 30);
        return;
    case K_BR_BLR_RET:
        if ((insn & 0xFFFFFC1Fu) == 0xD63F0000u) note_write(e, 30);
        return;
    default:
        note_write_all(e);
        return;
    }
}


/* Tier-2 quad combining (hot blocks only): 4 adjacent X singles or
 * 2 adjacent X pairs, same base, consecutive offsets -> one bounds
 * check (128B window proof) + 2x LDP/STP + one SMC check. Only
 * when the conservative slow path can replay the first insn
 * precisely on check failure, or the range is already proven.
 * Loads require distinct Rt; stores dedupe repeated Rt. */
static int emit_quad_ldst(emit *e, const dbt_decoded *dec, int i, int n) {
    if (e->sys || e->opt_level < 2 || e->ctx->cfg.wrap_mask_memory)
        return 0;
    if (i + 3 >= n && i + 1 >= n) return 0;
    const dbt_decoded *a = &dec[i];
    int rn = F(a->insn, 9, 5);
    bool is_store;
    int64_t min_off;
    int rts[4];
    int consumed;
    if (i + 3 < n && a->kind == K_LDST_SINGLE) {
        int opc = F(a->insn, 23, 22);
        if (F(a->insn, 31, 30) != 3 || BIT(a->insn, 26) || opc > 1)
            return 0;
        is_store = opc == 0;
        int64_t offs[4];
        for (int k = 0; k < 4; k++) {
            const dbt_decoded *d = &dec[i + k];
            if (d->kind != K_LDST_SINGLE || F(d->insn, 31, 30) != 3 ||
                BIT(d->insn, 26) || F(d->insn, 23, 22) != opc ||
                F(d->insn, 9, 5) != rn)
                return 0;
            int form = F(d->insn, 25, 24);
            if (form == 1)
                offs[k] = (int64_t)F(d->insn, 21, 10) << 3;
            else if (!BIT(d->insn, 21) && F(d->insn, 11, 10) == 0)
                offs[k] = (int)((int32_t)(d->insn << 11) >> 23);
            else
                return 0;
        }
        min_off = offs[0];
        for (int k = 1; k < 4; k++)
            if (offs[k] < min_off) min_off = offs[k];
        bool seen[4] = {0, 0, 0, 0};
        for (int k = 0; k < 4; k++) {
            int64_t rel = offs[k] - min_off;
            if (rel < 0 || rel > 24 || (rel & 7) || seen[rel / 8])
                return 0;
            seen[rel / 8] = true;
            rts[rel / 8] = F(dec[i + k].insn, 4, 0);
        }
        consumed = 4;
    } else if (i + 1 < n && a->kind == K_LDST_PAIR) {
        if (F(a->insn, 31, 30) != 2 || BIT(a->insn, 26) ||
            F(a->insn, 24, 23) != 2)
            return 0;
        is_store = !BIT(a->insn, 22);
        int64_t offs[2];
        int pair_rts[2][2];
        for (int k = 0; k < 2; k++) {
            const dbt_decoded *d = &dec[i + k];
            if (d->kind != K_LDST_PAIR || F(d->insn, 31, 30) != 2 ||
                BIT(d->insn, 26) || F(d->insn, 24, 23) != 2 ||
                BIT(d->insn, 22) == is_store || F(d->insn, 9, 5) != rn)
                return 0;
            int imm7 = (int)((int32_t)(d->insn << 10) >> 25);
            offs[k] = (int64_t)imm7 << 3;
            pair_rts[k][0] = F(d->insn, 4, 0);
            pair_rts[k][1] = F(d->insn, 14, 10);
        }
        if (offs[1] - offs[0] != 16 && offs[0] - offs[1] != 16)
            return 0;
        int lo = offs[0] < offs[1] ? 0 : 1;
        min_off = offs[lo];
        rts[0] = pair_rts[lo][0]; rts[1] = pair_rts[lo][1];
        rts[2] = pair_rts[1 - lo][0]; rts[3] = pair_rts[1 - lo][1];
        consumed = 2;
    } else {
        return 0;
    }
    if (!is_store)
        for (int x = 0; x < 4; x++)
            for (int y = x + 1; y < 4; y++)
                if (rts[x] == rts[y]) return 0;
    bool proven = false, smc_skip = false;
    if (rn < 31 && e->const_valid[rn])
        proven = dbt_guest_range_ok(
            e->ctx, e->const_val[rn] + (uint64_t)min_off, 32);
    if (!proven) proven = range_proves(e, rn, -1, 0, 0, min_off, 32);
    if (is_store) smc_skip = smc_proves(e, rn, -1, 0, 0, min_off, 32);
    if (!proven && !mem_conservative_ok(e, a, 32)) return 0;
    load_base_offset_x13(e, rn, min_off);
    dst_t dsts[4] = {{0,0,false,-1},{0,0,false,-1},{0,0,false,-1},{0,0,false,-1}};
    int hosts[4];
    for (int k = 0; k < 4; k++) {
        if (is_store) {
            hosts[k] = -1;
            for (int y = 0; y < k; y++)
                if (rts[y] == rts[k]) hosts[k] = hosts[y];
            if (hosts[k] < 0) hosts[k] = src_reg(e, rts[k], false);
        } else {
            hosts[k] = dst_reg(e, rts[k], false, &dsts[k]);
        }
    }
    bool clobbered;
    if (proven) {
        mem_prologue_proven(e);
        clobbered = is_store && !smc_skip && !mem_pow2(e);
    } else {
        bool cur_writes = false;
        for (int k = 0; k < consumed; k++)
            cur_writes |= insn_writes_reg(&dec[i + k], rn);
        e->mem_window_hint = proof_window_hint(
            e, a, rn, min_off, 32,
            (rn == 29 || rn == 31) ? 32 : 128,
            e->cur_i + consumed, cur_writes);
        if (!mem_prologue(e, a, 32, &clobbered)) return consumed;
    }
    for (int pair = 0; pair < 2; pair++)
        ew(e, (2u << 30) | (5u << 27) | (2u << 23) |
              ((is_store ? 0u : 1u) << 22) |
              ((uint32_t)(pair * 2) << 15) /* imm7: 0, then 16/8 */ |
              (hosts[pair * 2 + 1] << 10) | (14 << 5) |
              hosts[pair * 2]);
    if (!is_store)
        for (int k = 0; k < 4; k++) commit_dst(e, &dsts[k]);
    e->smc_next_override = dec[i + consumed - 1].pc + 4;
    bool smc_one_sided = mem_pow2(e) || e->mem_off_valid;
    mem_epilogue_smc(e, a, 32, clobbered, true, -1, smc_skip);
    e->smc_next_override = 0;
    if (!proven)
        range_record(e, rn, -1, 0, 0, min_off,
                     e->mem_window ? e->mem_window : 32);
    if (is_store && !smc_skip)
        smc_record(e, rn, -1, 0, 0, min_off, 128, smc_one_sided);
    for (int k = 0; k < consumed; k++) apply_writes(e, &dec[i + k]);
    return consumed;
}

/* Load/store combining: two adjacent plain LDR/STR (W or X, imm
 * offset, no writeback) to the same base at consecutive offsets
 * become one host LDP/STP with a single combined bounds check
 * (both addresses checked before either access) and a single SMC
 * check for stores. Fault precision is preserved by the type-2
 * pending stub: if the combined check fails, the stub performs the
 * first access alone (with its own bounds + SMC checks) and then
 * faults at the second instruction, exactly as uncombined code.
 * Disabled in wrap-mask mode (a masked pair could cross the window
 * end in host memory). Returns 2 if combined. */
static int emit_combine_ldst(emit *e, const dbt_decoded *dec, int i, int n) {
    if (e->sys) return 0; /* TLB prologue per access in system mode */
    if (i + 1 >= n || e->ctx->cfg.wrap_mask_memory) return 0;
    if (e->ctx->cfg.guest_size < 16) return 0; /* see fault note below */
    const dbt_decoded *a = &dec[i], *b = &dec[i + 1];
    if (a->kind != K_LDST_SINGLE || b->kind != K_LDST_SINGLE) return 0;
    int size = F(a->insn, 31, 30), opc = F(a->insn, 23, 22);
    if (BIT(a->insn, 26) || BIT(b->insn, 26)) return 0;      /* GP only */
    if (size < 2 || F(b->insn, 31, 30) != size) return 0;    /* W/X, same */
    if (opc > 1 || F(b->insn, 23, 22) != opc) return 0;      /* plain ld/st */
    int rn = F(a->insn, 9, 5);
    if (F(b->insn, 9, 5) != rn) return 0;
    int rt1 = F(a->insn, 4, 0), rt2 = F(b->insn, 4, 0);
    bool is_store = opc == 0;
    if (!is_store && rt1 == rt2) return 0; /* LDP Rt==Rt2 unpredictable */
    int64_t off[2];
    const dbt_decoded *ds[2] = {a, b};
    for (int k = 0; k < 2; k++) {
        uint32_t insn = ds[k]->insn;
        int form = F(insn, 25, 24);
        if (form == 1) {
            off[k] = (int64_t)F(insn, 21, 10) << size;
        } else if (!BIT(insn, 21) && F(insn, 11, 10) == 0) {
            off[k] = (int)((int32_t)(insn << 11) >> 23); /* LDUR/STUR */
        } else {
            return 0; /* writeback / reg-offset / unprivileged */
        }
    }
    uint32_t access = 1u << size;
    int64_t delta = off[1] - off[0];
    if (delta != (int64_t)access && delta != -(int64_t)access) return 0;
    int64_t min_off = off[0] < off[1] ? off[0] : off[1];
    int rt_lo = off[0] < off[1] ? rt1 : rt2;
    int rt_hi = off[0] < off[1] ? rt2 : rt1;

    load_base_offset_x13(e, rn, min_off);
    dst_t dlo = {0, 0, false, -1}, dhi = {0, 0, false, -1};
    int host_lo, host_hi;
    if (is_store) {
        host_lo = src_reg(e, rt_lo, false);
        host_hi = rt_hi == rt_lo ? host_lo : src_reg(e, rt_hi, false);
    } else {
        host_lo = dst_reg(e, rt_lo, false, &dlo);
        host_hi = dst_reg(e, rt_hi, false, &dhi);
    }
    bool proven = false, smc_skip = false;
    if (rn < 31 && e->const_valid[rn])
        proven = dbt_guest_range_ok(
            e->ctx, e->const_val[rn] + (uint64_t)min_off, 2 * access);
    if (!proven) proven = range_proves(e, rn, -1, 0, 0, min_off, 2 * access);
    if (is_store) smc_skip = smc_proves(e, rn, -1, 0, 0, min_off, 2 * access);
    bool clobbered;
    if (proven) {
        mem_prologue_proven(e);
        clobbered = is_store && !smc_skip && !mem_pow2(e);
    } else {
        e->mem_window_hint = proof_window_hint(
            e, a, rn, min_off, 2 * access,
            (rn == 29 || rn == 31) ? 2 * access : 64,
            e->cur_i + 2,
            insn_writes_reg(a, rn) || insn_writes_reg(b, rn));
        e->combine_pending = true;
        e->combine_pc2 = b->pc;
        e->combine_rt1 = rt1;
        e->combine_delta1 = off[0] == min_off ? 0 : (int)access;
        e->combine_is_store = is_store;
        e->combine_size = size;
        if (!mem_prologue(e, a, 2 * access, &clobbered)) {
            /* Combined access larger than window: mem_prologue
             * emitted an inline fault at pc1. That is imprecise if
             * the first access alone would fit -- but access*2 >
             * guest_size with access <= 8 means a tiny window where
             * the first access may still succeed. Fall through is
             * impossible (stub emitted); this path is only taken
             * when 2*access > guest_size, i.e. guest_size < 16,
             * where combining should not have been attempted.
             * Guarded below by the caller-visible check. */
            return 2;
        }
    }
    int pair_opc = size == 3 ? 2 : 0;
    ew(e, (pair_opc << 30) | (5u << 27) | (2u << 23) |
          ((is_store ? 0 : 1) << 22) | (host_hi << 10) | (14 << 5) |
          host_lo);
    if (!is_store) {
        commit_dst(e, &dlo);
        commit_dst(e, &dhi);
    }
    e->smc_next_override = b->pc + 4;
    bool smc_one_sided = mem_pow2(e) || e->mem_off_valid;
    mem_epilogue_smc(e, a, 2 * access, clobbered, true, -1, smc_skip);
    e->smc_next_override = 0;
    if (!proven)
        range_record(e, rn, -1, 0, 0, min_off,
                     e->mem_window ? e->mem_window : 2 * access);
    if (is_store && !smc_skip)
        smc_record(e, rn, -1, 0, 0, min_off, 64, smc_one_sided);
    apply_writes(e, a);
    apply_writes(e, b);
    return 2;
}


/* Frame-pair combining (build 8, all tiers): two adjacent X pairs,
 * same base, same direction, exactly one writeback (pre-index on the
 * first or post-index on the second), covering one consecutive 32B
 * range -- the compiler prologue/epilogue shape
 *   stp x29,x30,[sp,#-32]! ; stp x19,x20,[sp,#16]
 *   ldp x19,x20,[sp,#16]   ; ldp x29,x30,[sp],#32
 * One bounds check (32B window: passes with SP at the very top of
 * the guest window, where a 64B window would slow-replay every
 * frame), two host pairs, one SMC check, one writeback commit.
 * Fault precision: conservative check failure slow-replays the
 * first pair alone via the interpreter (mem-slow), exactly as
 * uncombined; no store/writeback happens before the check. */
static int emit_frame_pair(emit *e, const dbt_decoded *dec, int i, int n) {
    if (e->sys || i + 1 >= n || e->ctx->cfg.wrap_mask_memory) return 0;
    const dbt_decoded *a = &dec[i], *b = &dec[i + 1];
    if (a->kind != K_LDST_PAIR || b->kind != K_LDST_PAIR) return 0;
    if (F(a->insn, 31, 30) != 2 || F(b->insn, 31, 30) != 2) return 0;
    if (BIT(a->insn, 26) || BIT(b->insn, 26)) return 0; /* GP only */
    bool is_store = !BIT(a->insn, 22);
    if (BIT(b->insn, 22) == is_store) return 0; /* same direction */
    int rn = F(a->insn, 9, 5);
    if (F(b->insn, 9, 5) != rn) return 0;
    int mode_a = F(a->insn, 24, 23), mode_b = F(b->insn, 24, 23);
    int64_t off_a = (int64_t)((int32_t)(a->insn << 10) >> 25) << 3;
    int64_t off_b = (int64_t)((int32_t)(b->insn << 10) >> 25) << 3;
    int64_t addr_a, addr_b, wb_delta;
    if (mode_a == 3 && mode_b == 2) {        /* pre-wb, then plain */
        addr_a = off_a; addr_b = off_a + off_b; wb_delta = off_a;
    } else if (mode_a == 2 && mode_b == 1) { /* plain, then post-wb */
        addr_a = off_a; addr_b = 0; wb_delta = off_b;
    } else {
        return 0;
    }
    if (addr_b - addr_a != 16 && addr_a - addr_b != 16) return 0;
    int64_t min_off = addr_a < addr_b ? addr_a : addr_b;
    int rts[4];
    const dbt_decoded *lo = addr_a < addr_b ? a : b;
    const dbt_decoded *hi = addr_a < addr_b ? b : a;
    rts[0] = F(lo->insn, 4, 0); rts[1] = F(lo->insn, 14, 10);
    rts[2] = F(hi->insn, 4, 0); rts[3] = F(hi->insn, 14, 10);
    if (!is_store)
        for (int x = 0; x < 4; x++)
            for (int y = x + 1; y < 4; y++)
                if (rts[x] == rts[y]) return 0;
    bool proven = false, smc_skip = false;
    if (rn < 31 && e->const_valid[rn])
        proven = dbt_guest_range_ok(
            e->ctx, e->const_val[rn] + (uint64_t)min_off, 32);
    if (!proven) proven = range_proves(e, rn, -1, 0, 0, min_off, 32);
    if (is_store) smc_skip = smc_proves(e, rn, -1, 0, 0, min_off, 32);
    if (!proven && !mem_conservative_ok(e, a, 32)) return 0;
    load_base_offset_x13(e, rn, min_off);
    dst_t dsts[4] = {{0,0,false,-1},{0,0,false,-1},
                     {0,0,false,-1},{0,0,false,-1}};
    int hosts[4];
    for (int k = 0; k < 4; k++) {
        if (is_store) {
            hosts[k] = -1;
            for (int y = 0; y < k; y++)
                if (rts[y] == rts[k]) hosts[k] = hosts[y];
            if (hosts[k] < 0) hosts[k] = src_reg(e, rts[k], false);
        } else {
            hosts[k] = dst_reg(e, rts[k], false, &dsts[k]);
        }
    }
    bool clobbered;
    if (proven) {
        mem_prologue_proven(e);
        clobbered = is_store && !smc_skip && !mem_pow2(e);
    } else {
        /* Frame always writes back rn (and usually rn=31), so the
         * lookahead gate returns the default window here. */
        e->mem_window_hint = proof_window_hint(
            e, a, rn, min_off, 32,
            (rn == 29 || rn == 31) ? 32 : 64,
            e->cur_i + 2,
            insn_writes_reg(a, rn) || insn_writes_reg(b, rn));
        if (!mem_prologue(e, a, 32, &clobbered)) return 2;
    }
    for (int pair = 0; pair < 2; pair++)
        ew(e, (2u << 30) | (5u << 27) | (2u << 23) |
              ((is_store ? 0u : 1u) << 22) |
              ((uint32_t)(pair * 2) << 15) |
              (hosts[pair * 2 + 1] << 10) | (14 << 5) |
              hosts[pair * 2]);
    if (!e->leaf_no_wb)
        commit_writeback_add(e, rn, wb_delta - min_off);
    if (!is_store)
        for (int k = 0; k < 4; k++) commit_dst(e, &dsts[k]);
    e->smc_next_override = b->pc + 4;
    bool smc_one_sided = mem_pow2(e) || e->mem_off_valid;
    mem_epilogue_smc(e, a, 32, clobbered, true, -1, smc_skip);
    e->smc_next_override = 0;
    if (!proven)
        range_record(e, rn, -1, 0, 0, min_off,
                     e->mem_window ? e->mem_window : 32);
    if (is_store && !smc_skip)
        smc_record(e, rn, -1, 0, 0, min_off, 64, smc_one_sided);
    apply_writes(e, a);
    apply_writes(e, b);
    return 2;
}

/* Peepholes over consecutive instructions. Returns guest insns
 * consumed (>0) with emission done, or 0 for normal emission.
 * Intermediate values in a folded sequence are unobservable: the
 * folded instructions cannot fault, trap, or exit. */
static int emit_peephole(emit *e, const dbt_decoded *dec, int i, int n) {
    const dbt_decoded *d = &dec[i];
    int frame = emit_frame_pair(e, dec, i, n);
    if (frame) return frame;
    int quad = emit_quad_ldst(e, dec, i, n);
    if (quad) return quad;
    int combined = emit_combine_ldst(e, dec, i, n);
    if (combined) return combined;
    /* adrp/adr rd, X ; add rd, rd, #imm  ->  materialize once */
    if (d->kind == K_ADR && i + 1 < n) {
        const dbt_decoded *a = &dec[i + 1];
        int rd = F(d->insn, 4, 0);
        if (rd < 31 && a->kind == K_ADD_SUB_IMM && BIT(a->insn, 31) &&
            !BIT(a->insn, 30) && !BIT(a->insn, 29) &&
            F(a->insn, 4, 0) == rd && F(a->insn, 9, 5) == rd) {
            uint64_t imm = (uint64_t)F(a->insn, 21, 10) <<
                           (BIT(a->insn, 22) ? 12 : 0);
            uint64_t val = adr_value(d) + imm;
            emit_const_to_guest(e, rd, val);
            note_write(e, rd);
            e->const_valid[rd] = true;
            e->const_val[rd] = val;
            return 2;
        }
    }
    /* movewide run to same rd: movz/movn [movk...] or movk... */
    if (d->kind == K_MOVE_WIDE) {
        int rd = F(d->insn, 4, 0);
        int j = i;
        while (j < n && dec[j].kind == K_MOVE_WIDE &&
               F(dec[j].insn, 4, 0) == rd &&
               BIT(dec[j].insn, 31) == BIT(d->insn, 31))
            j++;
        int run = j - i;
        int first_opc = F(d->insn, 30, 29);
        bool known = first_opc != 3 || (rd < 31 && e->const_valid[rd]);
        if (rd < 31 && (run >= 2 || (run == 1 && first_opc == 3 && known))) {
            if (known) {
                uint64_t val = first_opc == 3 ? e->const_val[rd] : 0;
                for (int k = i; k < j; k++) {
                    int opc = F(dec[k].insn, 30, 29);
                    int hw = F(dec[k].insn, 22, 21);
                    uint64_t imm = (uint64_t)F(dec[k].insn, 20, 5) << (16 * hw);
                    if (opc == 2) val = imm;
                    else if (opc == 0) val = ~imm;
                    else val = (val & ~(0xFFFFull << (16 * hw))) | imm;
                }
                if (!BIT(d->insn, 31)) val = (uint32_t)val;
                emit_const_to_guest(e, rd, val);
                note_write(e, rd);
                e->const_valid[rd] = true;
                e->const_val[rd] = val;
            } else {
                /* movk run on unknown base: one preload + inserts +
                 * one commit instead of per-movk state traffic. */
                dst_t dst;
                int h = dst_reg(e, rd, false, &dst);
                preload_dst(e, &dst);
                for (int k = i; k < j; k++)
                    ew(e, set_field(dec[k].insn, 4, 0, h));
                commit_dst(e, &dst);
                note_write(e, rd);
            }
            return run;
        }
    }
    return 0;
}

/* ---- NEON loop idioms (build 7, tier-2 EL0 only) ----
 * Template-matched loop bodies (docs/neon-idioms.md). Guards run
 * before any guest-visible effect; any guard failure branches to
 * the scalar copy of the original body with guest state identical
 * to loop entry (NZCV restored from x17), so fault PC/address,
 * SMC, budget and NZCV semantics are exactly scalar's. Fast loop
 * consumes a chunk multiple leaving 1..chunk elements for the
 * scalar tail (same copy), so live-out regs/NZCV are re-derived
 * by real guest insns. Infinite budget only (x8==0). */
static void idiom_fail_branch(emit *e, uint32_t word) {
    assert(e->n_idiom_fail < 40);
    e->idiom_fail[e->n_idiom_fail++] = e->n;
    ew(e, word);
}
static void idiom_bcond_fail(emit *e, int cond) {
    idiom_fail_branch(e, enc_bcond(cond, 0));
}
/* guest reg -> host dst (64-bit) */
static void idiom_load_guest(emit *e, int g, int dst) {
    if (g == 31) { ew(e, 0xD2800000u | dst); return; }
    int h = host_of(e, g);
    if (h >= 0) { if (h != dst) ew(e, enc_mov_reg(dst, h)); }
    else ew(e, enc_ldr_x(dst, 19, OFF_X(g)));
}
/* host src -> guest reg (64-bit) */
static void idiom_store_guest(emit *e, int g, int src) {
    if (g == 31) return;
    int h = host_of(e, g);
    if (h >= 0) { if (h != src) ew(e, enc_mov_reg(h, src)); }
    else ew(e, enc_str_x(src, 19, OFF_X(g)));
}
/* Range proof: base guest addr in x13, total in x15 (preserved).
 * Fail if [base, base+total) not inside guest window. Clobbers
 * x14, x16, flags. */
static void idiom_guard_range(emit *e) {
    ew(e, enc_sub_reg(14, 13, 22));          /* off = base - guest_base */
    emit_mov_imm64(e, 16, e->ctx->cfg.guest_size);
    ew(e, enc_cmp_reg(14, 16));
    idiom_bcond_fail(e, 8);                  /* b.hi off > size */
    ew(e, enc_sub_reg(16, 16, 14));          /* size - off */
    ew(e, enc_cmp_reg(15, 16));
    idiom_bcond_fail(e, 8);                  /* b.hi total > size-off */
}
/* SMC disjoint: dst base x13, total x15 (preserved). Exact interval
 * test vs [smc_lo, smc_lo+span). Clobbers x12, x14, x16, flags. */
static void idiom_guard_smc(emit *e) {
    ew(e, enc_ldp_x(12, 16, 19, DBT_RT_SMC_LO)); /* lo, span */
    int ok1 = e->n; ew(e, enc_cbz(16, false, true, 0));
    ew(e, enc_add_reg(16, 12, 16));          /* span end */
    ew(e, enc_cmp_reg(13, 16));
    int ok2 = e->n; ew(e, enc_bcond(2, 0));  /* b.hs dst >= end */
    ew(e, enc_add_reg(14, 13, 15));          /* dst end */
    ew(e, enc_cmp_reg(14, 12));
    int ok3 = e->n; ew(e, enc_bcond(9, 0));  /* b.ls dst_end <= lo */
    idiom_fail_branch(e, enc_b(0));
    int ok = e->n;
    e->buf[ok1] = enc_cbz(16, false, true, ok - ok1);
    e->buf[ok2] = enc_bcond(2, ok - ok2);
    e->buf[ok3] = enc_bcond(9, ok - ok3);
}
/* Emit scalar copy of body dec[0..n-2] + terminal b.cond backedge
 * (pre-patched to scalar start, budget stub in exit stub) +
 * fallthrough exit. Returns scalar start word idx. */
static int idiom_emit_scalar(emit *e, dbt_decoded *dec, int n,
                             bool *live_after) {
    int scalar_start = e->n;
    e->idiom_scalar_start = scalar_start;
    memset(e->const_valid, 0, sizeof e->const_valid);
    memset(e->range_slots, 0, sizeof e->range_slots);
    memset(e->smc_slots, 0, sizeof e->smc_slots);
    note_write_all(e); /* live tables: vector body clobbered x9-x13 */
    e->pending_alias[0] = e->pending_alias[1] = -1;
    e->pend_alias_guest = -1;
    e->host_valid = true;   /* fail stub / fixup restored NZCV */
    e->x17_valid = true;
    for (int i = 0; i < n - 1; i++) {
        e->next_scratch = 9;
        e->cache_inuse[0] = e->cache_inuse[1] = false;
        int consumed = emit_peephole(e, dec, i, n - 1);
        if (consumed > 0) {
            e->addr.valid = false;
            install_pending_live(e);
            i += consumed - 1; continue;
        }
        emit_insn(e, &dec[i], live_after[i]);
        apply_writes(e, &dec[i]);
        install_pending_live(e);
    }
    nzcv_ensure_host(e);
    int cond = dec[n - 1].insn & 0xF;
    int xi = add_exit(e, e->block_pc, dec[n - 1].pc, false);
    e->exits[xi].branch_idx = e->n;
    e->exits[xi].branch_kind = 1;
    e->exits[xi].no_chain = true; /* patch word -> scalar copy */
    ew(e, enc_bcond(cond, 0));
    e->idiom_back_exit = xi;
    e->idiom_fall_b = e->n;
    ew(e, enc_b(0)); /* to fallthrough exit stub (patched in tail);
                        guard-fail stub sits between scalar and stubs */
    add_exit(e, dec[n - 1].pc + 4, dec[n - 1].pc, true);
    return scalar_start;
}
/* Patch guard-fail branches to a restore stub falling into scalar. */
static void idiom_patch_fails(emit *e, int scalar_start) {
    int stub = e->n;
    ew(e, enc_msr_nzcv(17));
    ew(e, enc_b(scalar_start - e->n));
    for (int i = 0; i < e->n_idiom_fail; i++) {
        int idx = e->idiom_fail[i];
        uint32_t w = e->buf[idx];
        if ((w & 0xFF000000u) == 0x54000000u)      /* b.cond */
            e->buf[idx] = enc_bcond(w & 0xF, stub - idx);
        else if ((w & 0x7E000000u) == 0x34000000u) /* cbz/cbnz */
            e->buf[idx] = enc_cbz(w & 31, (w >> 24) & 1,
                                  (w >> 31) & 1, stub - idx);
        else                                        /* b */
            e->buf[idx] = enc_b(stub - idx);
    }
}
/* Common idiom prologue: save NZCV, budget guard. */
static void idiom_prologue(emit *e) {
    nzcv_save_if_needed(e);
    idiom_fail_branch(e, enc_cbz(8, true, true, 0)); /* finite budget */
    e->stat_idiom = 1;
}
/* fast = total & ~(chunk-1); if fast == total, fast -= chunk.
 * total in x15, chunk pow2 imm; result fast in x12 and x15.
 * Caller guarded total > chunk. Clobbers flags. */
static void idiom_fast_amount(emit *e, int chunk) {
    /* and x12,x15,#~(chunk-1) via ubfm clear low bits: use
     * logical imm encoding through and with mask register-free:
     * lsr x12,x15,#log2; lsl x12,x12,#log2 */
    int lg = 0; while ((1 << lg) < chunk) lg++;
    ew(e, 0xD3400000u | (lg << 16) | (63 << 10) | (15 << 5) | 12);
    ew(e, 0xD3600000u | ((64 - lg) << 16) | (63 - lg) << 10 |
           (12 << 5) | 12); /* lsl x12,x12,#lg (ubfm) */
    ew(e, enc_cmp_reg(12, 15));
    int ne = e->n; ew(e, enc_bcond(1, 0)); /* b.ne keep */
    ew(e, enc_sub_imm(12, 12, chunk, 0));
    e->buf[ne] = enc_bcond(1, e->n - ne);
    ew(e, enc_mov_reg(15, 12)); /* remaining fast bytes */
}

typedef struct {
    int kind; /* 1 zero/fill-byte, 2 copy, 3 fill-stp, 4 matmul, 5 crc */
    int r[10];
    uint64_t imm;
} idiom_match;

static bool idiom_match_loop(dbt_decoded *dec, int n, uint64_t pc,
                             idiom_match *m) {
    if (n < 3 || n > 16) return false;
    dbt_decoded *t = &dec[n - 1];
    if (t->kind != K_BCOND || t->target != pc) return false;
    uint32_t *w = (uint32_t[16]){0};
    for (int i = 0; i < n; i++) w[i] = dec[i].insn;
    memset(m, 0, sizeof *m);
    /* 1: subs xC,xC,#1 ; strb wP,[xPtr],#1 ; b.ne */
    if (n == 3 && (t->insn & 0xF) == 1 &&
        (w[0] & 0xFFFFFC00u) == 0xF1000400u &&
        F(w[0], 9, 5) == F(w[0], 4, 0) &&
        (w[1] & 0xFFC00C00u) == 0x38000400u &&
        ((w[1] >> 12) & 0x1FF) == 1) {
        m->kind = 1;
        m->r[0] = F(w[0], 4, 0);       /* counter */
        m->r[1] = F(w[1], 9, 5);       /* ptr */
        m->r[2] = F(w[1], 4, 0);       /* pattern (31=wzr) */
        /* Written regs (C, Ptr) must not alias the invariant
         * pattern or SP (idiom_load_guest(31) is 0, not SP);
         * pattern 31 is wzr, exact. Build-8 differential suite
         * caught P==C / P==Ptr matching with a changing pattern. */
        if (m->r[0] == m->r[1] || m->r[0] == 31 || m->r[1] == 31 ||
            m->r[2] == m->r[0] || m->r[2] == m->r[1])
            return false;
        return true;
    }
    /* 3: add xT,xB,xC,lsl#3 ; cmp xC,xL ; add xC,xC,#4 ;
     *    stp xP,xP,[xT] ; stp xP,xP,[xT,#16] ; b.cc */
    if (n == 6 && (t->insn & 0xF) == 3 &&
        (w[0] & 0xFF20FC00u) == 0x8B000C00u && /* add xT,xB,xC,lsl3 */
        (w[1] & 0xFFE0001Fu) == 0xEB00001Fu && /* cmp xC,xL */
        (w[2] & 0xFFFFFC00u) == 0x91001000u && /* add xC,xC,#4 */
        (w[3] & 0xFFFF8000u) == 0xA9000000u && /* stp xP,xP,[xT] */
        (w[4] & 0xFFFF8000u) == 0xA9010000u) { /* stp xP,xP,[xT,#16] */
        int T = F(w[0], 4, 0), B = F(w[0], 9, 5), C = F(w[0], 20, 16);
        int L = F(w[1], 20, 16);
        int P = F(w[3], 4, 0);
        if (F(w[1], 9, 5) != C || F(w[2], 9, 5) != C ||
            F(w[2], 4, 0) != C || F(w[3], 9, 5) != T ||
            F(w[3], 14, 10) != P || F(w[4], 9, 5) != T ||
            F(w[4], 4, 0) != P || F(w[4], 14, 10) != P)
            return false;
        /* Written T/C must not alias invariants B/L/P or SP;
         * pattern 31 is xzr, exact. */
        if (C == B || C == L || C == P || B == L || B == P ||
            T == B || T == C || T == L || T == P ||
            T == 31 || B == 31 || C == 31 || L == 31)
            return false;
        m->kind = 3;
        m->r[0] = T; m->r[1] = B; m->r[2] = C; m->r[3] = L; m->r[4] = P;
        return true;
    }
    /* 4: ldr wA,[xB,xC] ; ldr wD,[xE,xC] ; madd wA,wA,wS,wD ;
     *    str wA,[xE,xC] ; add xC,xC,#4 ; cmp xC,#imm ; b.ne */
    if (n == 7 && (t->insn & 0xF) == 1 &&
        (w[0] & 0xFFE0FC00u) == 0xB8606800u &&
        (w[1] & 0xFFE0FC00u) == 0xB8606800u &&
        (w[2] & 0xFFE08000u) == 0x1B000000u &&
        (w[3] & 0xFFE0FC00u) == 0xB8206800u &&
        (w[4] & 0xFFFFFC00u) == 0x91001000u &&
        (w[5] & 0xFF00001Fu) == 0xF100001Fu) {
        int A = F(w[0], 4, 0), B = F(w[0], 9, 5), C = F(w[0], 20, 16);
        int D = F(w[1], 4, 0), E = F(w[1], 9, 5);
        int S = F(w[2], 20, 16);
        if (F(w[1], 20, 16) != C || F(w[2], 4, 0) != A ||
            F(w[2], 9, 5) != A || F(w[2], 14, 10) != D ||
            F(w[3], 4, 0) != A || F(w[3], 9, 5) != E ||
            F(w[3], 20, 16) != C || F(w[4], 9, 5) != C ||
            F(w[4], 4, 0) != C || F(w[5], 9, 5) != C)
            return false;
        /* Written A/D/C pairwise distinct, none aliasing
         * invariants B/E/S or SP/wzr-discard; scalar S==31 is
         * wzr in madd, exact. B==E (identical rows) is allowed
         * and overlap-guarded at entry. */
        if (C == B || C == E || S == C || A == C || D == C ||
            A == B || A == E || A == S || A == D ||
            D == B || D == E || D == S ||
            A == 31 || B == 31 || C == 31 || D == 31 || E == 31)
            return false;
        m->kind = 4;
        m->r[0] = A; m->r[1] = B; m->r[2] = C; m->r[3] = D;
        m->r[4] = E; m->r[5] = S;
        m->imm = (uint64_t)F(w[5], 21, 10) << (BIT(w[5], 22) ? 12 : 0);
        return true;
    }
    /* 2: copy indexed (14 insns, bench shape) */
    if (n == 14 && (t->insn & 0xF) == 3 &&
        (w[0] & 0xFFE0FC00u) == 0x8B000000u && /* add xA,xS,xO */
        (w[1] & 0xFFE0FC00u) == 0x8B000000u && /* add xB,xD,xO */
        (w[2] & 0xFFFFFC00u) == 0x91001000u && /* add xC,xC,#4 */
        (w[3] & 0xFFFFF000u) == 0xF85F0000u && /* ldur xT,[xA,#-16] */
        (w[4] & 0xFFE0001Fu) == 0xEB00001Fu && /* cmp xC,xL */
        (w[5] & 0xFFFFFC00u) == 0x91008000u && /* add xO,xO,#32 */
        (w[6] & 0xFFFFF000u) == 0xF81F0000u && /* stur xT,[xB,#-16] */
        (w[7] & 0xFFFFF000u) == 0xF85F8000u && /* ldur xT,[xA,#-8] */
        (w[8] & 0xFFFFF000u) == 0xF81F8000u && /* stur xT,[xB,#-8] */
        (w[9] & 0xFFFFFC00u) == 0xF9400000u && /* ldr xT,[xA] */
        (w[10] & 0xFFFFFC00u) == 0xF9000000u && /* str xT,[xB] */
        (w[11] & 0xFFFFFC00u) == 0xF9400400u && /* ldr xA,[xA,#8] */
        (w[12] & 0xFFFFFC00u) == 0xF9000400u) { /* str xA,[xB,#8] */
        int A = F(w[0], 4, 0), S = F(w[0], 9, 5), O = F(w[0], 20, 16);
        int B = F(w[1], 4, 0), D = F(w[1], 9, 5);
        int C = F(w[2], 4, 0), T = F(w[3], 4, 0), L = F(w[4], 20, 16);
        if (F(w[1], 20, 16) != O || F(w[2], 9, 5) != C ||
            F(w[3], 9, 5) != A || F(w[4], 9, 5) != C ||
            F(w[5], 9, 5) != O || F(w[5], 4, 0) != O ||
            F(w[6], 9, 5) != B || F(w[6], 4, 0) != T ||
            F(w[7], 9, 5) != A || F(w[7], 4, 0) != T ||
            F(w[8], 9, 5) != B || F(w[8], 4, 0) != T ||
            F(w[9], 9, 5) != A || F(w[9], 4, 0) != T ||
            F(w[10], 9, 5) != B || F(w[10], 4, 0) != T ||
            F(w[11], 9, 5) != A || F(w[11], 4, 0) != A ||
            F(w[12], 9, 5) != B || F(w[12], 4, 0) != A)
            return false;
        /* Written A/B/C/O/T pairwise distinct, none aliasing
         * invariants S/D/L or SP. */
        if (S == D || S == C || S == O || D == C || D == O ||
            C == O || A == S || B == D ||
            A == D || A == L || A == C || A == O || A == B ||
            A == T || B == S || B == L || B == C || B == O ||
            B == T || T == S || T == D || T == L || T == C ||
            T == O || C == L || O == L ||
            A == 31 || S == 31 || O == 31 || B == 31 || D == 31 ||
            C == 31 || T == 31 || L == 31)
            return false;
        m->kind = 2;
        m->r[0] = A; m->r[1] = S; m->r[2] = O; m->r[3] = B;
        m->r[4] = D; m->r[5] = C; m->r[6] = T; m->r[7] = L;
        return true;
    }
    /* 5: crc table + fnv (10 insns, bench shape) */
    if (n == 10 && (t->insn & 0xF) == 1 &&
        (w[0] & 0xFFE0FC00u) == 0x38606800u && /* ldrb wT,[xBuf,xC] */
        (w[1] & 0xFFFFFC00u) == 0x91000400u && /* add xC,xC,#1 */
        (w[2] & 0xFF00001Fu) == 0xF100001Fu && /* cmp xC,#imm */
        (w[3] & 0xFFE0FC00u) == 0x4A000000u && /* eor wU,wT,wCrc */
        (w[4] & 0xFFE0FC00u) == 0xCA000000u && /* eor xF,xF,xT */
        (w[5] & 0xFFFFFC00u) == 0x92401C00u && /* and xT,xU,#0xff */
        (w[6] & 0xFFE0FC00u) == 0x9B007C00u && /* mul xF,xF,xP */
        (w[7] & 0xFFE0FC00u) == 0xB8607800u && /* ldr wT,[xTab,xT,lsl2] */
        (w[8] & 0xFFE0FC00u) == 0x4A402000u) { /* eor wCrc,wT,wCrc,lsr8 */
        int T = F(w[0], 4, 0), Buf = F(w[0], 9, 5), C = F(w[0], 20, 16);
        int U = F(w[3], 4, 0), Crc = F(w[3], 20, 16);
        int Fn = F(w[4], 4, 0), P = F(w[6], 20, 16);
        int Tab = F(w[7], 9, 5);
        if (F(w[1], 9, 5) != C || F(w[1], 4, 0) != C ||
            F(w[2], 9, 5) != C || F(w[3], 9, 5) != T ||
            F(w[4], 9, 5) != Fn || F(w[4], 20, 16) != T ||
            F(w[5], 9, 5) != U || F(w[5], 4, 0) != T ||
            F(w[6], 9, 5) != Fn || F(w[6], 4, 0) != Fn ||
            F(w[7], 4, 0) != T || F(w[7], 20, 16) != T ||
            F(w[8], 9, 5) != T || F(w[8], 20, 16) != Crc ||
            F(w[8], 4, 0) != Crc)
            return false;
        /* Written T/C/U/Crc/Fn pairwise distinct, none aliasing
         * invariants Buf/Tab/P or SP/wzr-discard; prime P==31
         * is xzr in mul, exact. */
        if (C == Buf || C == Tab || Crc == C || Fn == C ||
            Buf == Tab ||
            T == Buf || T == Tab || T == P || T == C || T == U ||
            T == Crc || T == Fn ||
            U == Buf || U == Tab || U == P || U == C ||
            U == Crc || U == Fn ||
            Crc == Buf || Crc == Tab || Crc == P || Crc == Fn ||
            Fn == Buf || Fn == Tab || Fn == P || C == P ||
            T == 31 || Buf == 31 || C == 31 || U == 31 ||
            Crc == 31 || Fn == 31 || Tab == 31)
            return false;
        m->kind = 5;
        m->r[0] = T; m->r[1] = Buf; m->r[2] = C; m->r[3] = U;
        m->r[4] = Crc; m->r[5] = Fn; m->r[6] = P; m->r[7] = Tab;
        m->imm = (uint64_t)F(w[2], 21, 10) << (BIT(w[2], 22) ? 12 : 0);
        return true;
    }
    return false;
}

/* Emit idiom block. Returns true if emitted (caller then runs the
 * common stub tail). */
static bool emit_idiom(emit *e, dbt_decoded *dec, int n,
                       bool *live_after, idiom_match *m) {
    idiom_prologue(e);
    if (m->kind == 1) {
        int C = m->r[0], Ptr = m->r[1], P = m->r[2];
        idiom_load_guest(e, C, 15);            /* total = counter */
        ew(e, enc_cmp_reg(15, 15));            /* (flags dead) */
        emit_mov_imm64(e, 16, 64);
        ew(e, enc_cmp_reg(15, 16));
        idiom_bcond_fail(e, 9);                /* total <= 64 */
        idiom_load_guest(e, Ptr, 13);
        idiom_guard_range(e);
        idiom_guard_smc(e);
        idiom_fast_amount(e, 64);              /* x12=fast, x15=rem */
        idiom_load_guest(e, P, 9);
        ew(e, 0x4E010C00u | (9 << 5) | 16);    /* dup v16.16b,w9 */
        ew(e, 0x4EA01C00u | (16 << 16) | (16 << 5) | 17);
        ew(e, 0x4EA01C00u | (16 << 16) | (16 << 5) | 18);
        ew(e, 0x4EA01C00u | (16 << 16) | (16 << 5) | 19);
        ew(e, enc_add_reg(14, 13, 20));        /* host dst */
        int loop = e->n;
        ew(e, 0x4C9F2C00u | (14 << 5) | 16);   /* st1 v16-v19,[x14],64 */
        ew(e, enc_sub_imm(15, 15, 64, 0));
        ew(e, enc_cbz(15, true, true, loop - e->n)); /* cbnz loop */
        /* fixup: C -= fast, Ptr += fast */
        idiom_load_guest(e, C, 13);
        ew(e, enc_sub_reg(13, 13, 12));
        idiom_store_guest(e, C, 13);
        idiom_load_guest(e, Ptr, 13);
        ew(e, enc_add_reg(13, 13, 12));
        idiom_store_guest(e, Ptr, 13);
        ew(e, enc_msr_nzcv(17));
        int scalar = idiom_emit_scalar(e, dec, n, live_after);
        idiom_patch_fails(e, scalar);
        return true;
    }
    if (m->kind == 3) {
        int B = m->r[1], C = m->r[2], L = m->r[3], P = m->r[4];
        idiom_load_guest(e, L, 15);
        idiom_load_guest(e, C, 13);
        ew(e, enc_cmp_reg(15, 13));
        idiom_bcond_fail(e, 9);                /* L <= C */
        ew(e, enc_sub_reg(15, 15, 13));        /* words left */
        ew(e, 0xF24005FFu);                    /* tst x15,#3 */
        idiom_bcond_fail(e, 1);                /* not multiple of 4 */
        ew(e, 0xD37DF1EFu);                    /* lsl x15,x15,#3 bytes */
        emit_mov_imm64(e, 16, 64);
        ew(e, enc_cmp_reg(15, 16));
        idiom_bcond_fail(e, 9);
        /* base = B + C*8 */
        ew(e, 0xD37DF1ADu);                    /* lsl x13,x13,#3 */
        idiom_load_guest(e, B, 14);
        ew(e, enc_add_reg(13, 14, 13));
        idiom_guard_range(e);
        idiom_guard_smc(e);
        idiom_fast_amount(e, 64);
        idiom_load_guest(e, P, 9);
        ew(e, 0x4E080C00u | (9 << 5) | 16);    /* dup v16.2d,x9 */
        ew(e, 0x4EA01C00u | (16 << 16) | (16 << 5) | 17);
        ew(e, 0x4EA01C00u | (16 << 16) | (16 << 5) | 18);
        ew(e, 0x4EA01C00u | (16 << 16) | (16 << 5) | 19);
        ew(e, enc_add_reg(14, 13, 20));
        int loop = e->n;
        ew(e, 0x4C9F2C00u | (14 << 5) | 16);
        ew(e, enc_sub_imm(15, 15, 64, 0));
        ew(e, enc_cbz(15, true, true, loop - e->n));
        /* fixup C += fast/8 words */
        ew(e, 0xD343FD8Cu);                    /* lsr x12,x12,#3 */
        idiom_load_guest(e, C, 13);
        ew(e, enc_add_reg(13, 13, 12));
        idiom_store_guest(e, C, 13);
        ew(e, enc_msr_nzcv(17));
        int scalar = idiom_emit_scalar(e, dec, n, live_after);
        idiom_patch_fails(e, scalar);
        return true;
    }
    if (m->kind == 2) {
        int S = m->r[1], O = m->r[2], D = m->r[4], C = m->r[5],
            L = m->r[7];
        idiom_load_guest(e, L, 15);
        idiom_load_guest(e, C, 13);
        ew(e, enc_cmp_reg(15, 13));
        idiom_bcond_fail(e, 9);
        ew(e, enc_sub_reg(15, 15, 13));
        ew(e, 0xF24005FFu);                    /* tst x15,#3 */
        idiom_bcond_fail(e, 1);
        ew(e, 0xD37DF1EFu);                    /* total bytes */
        emit_mov_imm64(e, 16, 64);
        ew(e, enc_cmp_reg(15, 16));
        idiom_bcond_fail(e, 9);
        /* src = S + O - 16 ; dst = D + O - 16 (keep dst in x11) */
        idiom_load_guest(e, O, 11);
        ew(e, enc_sub_imm(11, 11, 16, 0));
        idiom_load_guest(e, S, 13);
        ew(e, enc_add_reg(13, 13, 11));
        idiom_load_guest(e, D, 10);
        ew(e, enc_add_reg(10, 10, 11));        /* dst guest in x10 */
        idiom_guard_range(e);                  /* src range */
        /* dst range: swap x13/x10, guard, swap back */
        ew(e, enc_mov_reg(11, 13));
        ew(e, enc_mov_reg(13, 10));
        idiom_guard_range(e);
        idiom_guard_smc(e);
        /* overlap: dst(x13) <= src(x11) || dst >= src+total */
        ew(e, enc_cmp_reg(13, 11));
        int ok1 = e->n; ew(e, enc_bcond(9, 0));
        ew(e, enc_add_reg(16, 11, 15));
        ew(e, enc_cmp_reg(13, 16));
        int ok2 = e->n; ew(e, enc_bcond(2, 0));
        idiom_fail_branch(e, enc_b(0));
        e->buf[ok1] = enc_bcond(9, e->n - ok1);
        e->buf[ok2] = enc_bcond(2, e->n - ok2);
        ew(e, enc_mov_reg(10, 13));            /* dst guest */
        ew(e, enc_mov_reg(13, 11));            /* src guest */
        idiom_fast_amount(e, 64);
        ew(e, enc_add_reg(13, 13, 20));        /* host src */
        ew(e, enc_add_reg(14, 10, 20));        /* host dst */
        int loop = e->n;
        ew(e, 0x4CDF2C00u | (13 << 5) | 24);   /* ld1 v24-v27,[x13],64 */
        ew(e, 0x4C9F2C00u | (14 << 5) | 24);   /* st1 v24-v27,[x14],64 */
        ew(e, enc_sub_imm(15, 15, 64, 0));
        ew(e, enc_cbz(15, true, true, loop - e->n));
        /* fixup C += fast/8, O += fast */
        ew(e, enc_mov_reg(11, 12));
        ew(e, 0xD343FD8Cu);
        idiom_load_guest(e, C, 13);
        ew(e, enc_add_reg(13, 13, 12));
        idiom_store_guest(e, C, 13);
        idiom_load_guest(e, O, 13);
        ew(e, enc_add_reg(13, 13, 11));
        idiom_store_guest(e, O, 13);
        ew(e, enc_msr_nzcv(17));
        int scalar = idiom_emit_scalar(e, dec, n, live_after);
        idiom_patch_fails(e, scalar);
        return true;
    }
    if (m->kind == 4) {
        int B = m->r[1], C = m->r[2], E = m->r[4], S = m->r[5];
        emit_mov_imm64(e, 15, m->imm);
        idiom_load_guest(e, C, 13);
        ew(e, enc_cmp_reg(15, 13));
        idiom_bcond_fail(e, 9);
        ew(e, enc_sub_reg(15, 15, 13));        /* bytes left */
        ew(e, 0xF24005FFu);
        idiom_bcond_fail(e, 1);
        emit_mov_imm64(e, 16, 32);
        ew(e, enc_cmp_reg(15, 16));
        idiom_bcond_fail(e, 9);
        idiom_load_guest(e, B, 11);
        ew(e, enc_add_reg(11, 11, 13));        /* brow guest x11 */
        idiom_load_guest(e, E, 10);
        ew(e, enc_add_reg(10, 10, 13));        /* crow guest x10 */
        ew(e, enc_mov_reg(13, 11));
        idiom_guard_range(e);
        ew(e, enc_mov_reg(13, 10));
        idiom_guard_range(e);
        idiom_guard_smc(e);
        /* overlap: crow==brow ok; else disjoint */
        ew(e, enc_cmp_reg(10, 11));
        int ok1 = e->n; ew(e, enc_bcond(0, 0));
        ew(e, enc_add_reg(16, 11, 15));
        ew(e, enc_cmp_reg(10, 16));
        int ok2 = e->n; ew(e, enc_bcond(2, 0));
        ew(e, enc_add_reg(16, 10, 15));
        ew(e, enc_cmp_reg(11, 16));
        int ok3 = e->n; ew(e, enc_bcond(2, 0));
        idiom_fail_branch(e, enc_b(0));
        e->buf[ok1] = enc_bcond(0, e->n - ok1);
        e->buf[ok2] = enc_bcond(2, e->n - ok2);
        e->buf[ok3] = enc_bcond(2, e->n - ok3);
        idiom_fast_amount(e, 32);
        idiom_load_guest(e, S, 9);
        ew(e, 0x4E040C00u | (9 << 5) | 20);    /* dup v20.4s,w9 */
        ew(e, enc_add_reg(13, 11, 20));
        ew(e, enc_add_reg(14, 10, 20));
        int loop = e->n;
        ew(e, 0x4CDF7800u | (13 << 5) | 24);
        ew(e, 0x4C407800u | (14 << 5) | 25);
        ew(e, 0x4EA09400u | (20 << 16) | (24 << 5) | 25);
        ew(e, 0x4C9F7800u | (14 << 5) | 25);
        ew(e, 0x4CDF7800u | (13 << 5) | 26);
        ew(e, 0x4C407800u | (14 << 5) | 27);
        ew(e, 0x4EA09400u | (20 << 16) | (26 << 5) | 27);
        ew(e, 0x4C9F7800u | (14 << 5) | 27);
        ew(e, enc_sub_imm(15, 15, 32, 0));
        ew(e, enc_cbz(15, true, true, loop - e->n));
        idiom_load_guest(e, C, 13);
        ew(e, enc_add_reg(13, 13, 12));
        idiom_store_guest(e, C, 13);
        ew(e, enc_msr_nzcv(17));
        int scalar = idiom_emit_scalar(e, dec, n, live_after);
        idiom_patch_fails(e, scalar);
        return true;
    }
    if (m->kind == 5) {
        int Buf = m->r[1], C = m->r[2], Crc = m->r[4], Fn = m->r[5],
            P = m->r[6], Tab = m->r[7];
        emit_mov_imm64(e, 15, m->imm);
        idiom_load_guest(e, C, 13);
        ew(e, enc_cmp_reg(15, 13));
        idiom_bcond_fail(e, 9);
        ew(e, enc_sub_reg(15, 15, 13));        /* total bytes */
        emit_mov_imm64(e, 16, 64);
        ew(e, enc_cmp_reg(15, 16));
        idiom_bcond_fail(e, 9);
        idiom_load_guest(e, Buf, 11);
        ew(e, enc_add_reg(11, 11, 13));        /* buf guest x11 */
        ew(e, enc_mov_reg(13, 11));
        idiom_guard_range(e);
        /* table range 1024 */
        idiom_load_guest(e, Tab, 10);
        ew(e, enc_mov_reg(13, 10));
        ew(e, enc_mov_reg(9, 15));
        emit_mov_imm64(e, 15, 1024);
        idiom_guard_range(e);
        ew(e, enc_mov_reg(15, 9));
        /* verify canonical table: for i in 0..255 table[i]==crc32b(0,i)
         * x10=tab guest, host tab in x14; i in x9, tmp x13/x16 */
        ew(e, enc_add_reg(14, 10, 20));
        ew(e, 0xD2800009u);                    /* movz x9,#0 */
        int vloop = e->n;
        ew(e, 0xB86979CDu);                    /* ldr w13,[x14,x9,lsl2] */
        ew(e, 0x1AC24000u | (9 << 16) | (31 << 5) | 16);
        /* crc32b w16,wzr,w9 */
        ew(e, 0x6B1001BFu);                    /* cmp w13,w16 */
        idiom_bcond_fail(e, 1);
        ew(e, enc_add_imm(9, 9, 1, 0));
        ew(e, enc_cmp_reg(9, 9));
        emit_mov_imm64(e, 16, 256);
        ew(e, enc_cmp_reg(9, 16));
        ew(e, enc_bcond(3, vloop - e->n));     /* b.cc vloop */
        idiom_fast_amount(e, 4);
        /* state: crc w17-host scratch? use x9=crc, x10=fnv, x11=prime,
         * x13=host buf, x12=fast total, x15=remaining */
        idiom_load_guest(e, Crc, 9);
        idiom_load_guest(e, Fn, 10);
        idiom_load_guest(e, P, 11);
        idiom_load_guest(e, Buf, 13);
        idiom_load_guest(e, C, 14);
        ew(e, enc_add_reg(13, 13, 14));
        ew(e, enc_add_reg(13, 13, 20));        /* host buf */
        ew(e, enc_mov_reg(16, 15));            /* remaining counter */
        int loop = e->n;
        ew(e, 0xB84045AEu);                    /* ldr w14,[x13],#4 */
        for (int b = 0; b < 4; b++) {
            if (b == 0) {
                ew(e, 0x12001DCFu);            /* and w15,w14,#0xff */
            } else {
                static const uint32_t ubfx[4] = {
                    0, 0xD3483DCFu, 0xD3505DCFu, 0xD3587DCFu };
                ew(e, ubfx[b]); /* ubfx x15,x14,#8b,#8 */
            }
            ew(e, 0x1AC24000u | (15 << 16) | (9 << 5) | 9);
            /* crc32b w9,w9,w15 */
            ew(e, 0xCA000000u | (15 << 16) | (10 << 5) | 10);
            /* eor x10,x10,x15 */
            ew(e, 0x9B007C00u | (11 << 16) | (10 << 5) | 10);
            /* mul x10,x10,x11 */
        }
        ew(e, enc_sub_imm(16, 16, 4, 0));
        ew(e, enc_cbz(16, true, true, loop - e->n));
        idiom_store_guest(e, Crc, 9);
        idiom_store_guest(e, Fn, 10);
        idiom_load_guest(e, C, 13);
        ew(e, enc_add_reg(13, 13, 12));
        idiom_store_guest(e, C, 13);
        ew(e, enc_msr_nzcv(17));
        int scalar = idiom_emit_scalar(e, dec, n, live_after);
        idiom_patch_fails(e, scalar);
        return true;
    }
    return false;
}



/* ---- Leaf frame-light template (build 12, tier-2 EL0) ----
 * Exact compiler base-case shape:
 *   stp x29,x30,[sp,#-32]! ; stp xB,xA,[sp,#16] ; mov xA,x0
 *   cmp x0,#K ; mov x29,sp ; b.hs internal
 *   mov xB,xzr ; b exit
 *   exit: add x0,xA,xB ; ldp xB,xA,[sp,#16]
 *         ldp x29,x30,[sp],#32 ; ret
 * A,B distinct callee-saved x19..x28; K any imm12[/sh].
 * Guest leaf final state = entry state except x0 unchanged (=n),
 * NZCV = cmp result, frame image written. Fast path: guard cmp,
 * write frame image via frame-pair emission (no SP writeback
 * commit: SP restored by never committing), re-derive NZCV,
 * direct exit to the guest ret pc (dispatcher chains to a
 * ret-only block whose PIC installs normally). Guard at
 * host_code+0: every entry route (chain/PIC/icache/dispatcher)
 * lands there. dep_end covers peeked exit insns for SMC. */
typedef struct leaf_match {
    bool valid;
    int a, b;
    uint32_t cmp_insn;
    uint64_t ret_pc;
} leaf_match;

static bool leaf_pair(const dbt_decoded *d, int mode, int imm7,
                      int rt, int rt2, bool load) {
    uint32_t w = d->insn;
    return d->kind == K_LDST_PAIR && F(w, 31, 30) == 2 &&
           !BIT(w, 26) && F(w, 24, 23) == mode &&
           BIT(w, 22) == (load ? 1 : 0) &&
           (int)((int32_t)(w << 10) >> 25) == imm7 &&
           F(w, 9, 5) == 31 && F(w, 4, 0) == rt && F(w, 14, 10) == rt2;
}
static bool leaf_peek(dbt_ctx *ctx, uint64_t pc, uint32_t *out) {
    if (!dbt_guest_range_ok(ctx, pc, 4)) return false;
    *out = dbt_read_guest_insn(ctx, pc);
    return true;
}
static void leaf_match_shape(dbt_ctx *ctx, const dbt_decoded *dec,
                             int n, uint64_t pc, leaf_match *lm) {
    lm->valid = false;
    if (n < 6) return;
    if (!leaf_pair(&dec[0], 3, -4, 29, 30, false)) return;
    uint32_t w1 = dec[1].insn;
    if (dec[1].kind != K_LDST_PAIR || F(w1, 31, 30) != 2 ||
        BIT(w1, 26) || F(w1, 24, 23) != 2 || BIT(w1, 22) ||
        (int)((int32_t)(w1 << 10) >> 25) != 2 || F(w1, 9, 5) != 31)
        return;
    int b = F(w1, 4, 0), a = F(w1, 14, 10);
    if (a < 19 || a > 28 || b < 19 || b > 28 || a == b) return;
    if (dec[2].insn != (0xAA0003E0u | (uint32_t)a)) return; /* mov xA,x0 */
    if ((dec[3].insn & 0xFF8003FFu) != 0xF100001Fu) return; /* cmp x0,#K */
    if (dec[4].insn != 0x910003FDu) return;                 /* mov x29,sp */
    if (dec[5].kind != K_BCOND || F(dec[5].insn, 3, 0) != 2) return;
    if (!dbt_guest_range_ok(ctx, dec[5].target, 4)) return;
    uint32_t w;
    if (!leaf_peek(ctx, pc + 24, &w) ||
        w != (0xAA1F03E0u | (uint32_t)b)) return;           /* mov xB,xzr */
    if (!leaf_peek(ctx, pc + 28, &w) || (w >> 26) != 0x05u) return;
    int64_t off = sext((uint64_t)(w & 0x3FFFFFFu) << 2, 28);
    uint64_t exit_pc = pc + 28 + (uint64_t)off;
    if (exit_pc <= pc) return; /* dep range [pc, dep_end) */
    dbt_decoded xd;
    if (!leaf_peek(ctx, exit_pc, &w)) return;
    /* add x0,xA,xB (either order), plain shifted-reg, no shift */
    if ((w & 0xFFC0FC1Fu) != 0x8B000000u) return; /* rd=0,shift/imm6=0 */
    int rn = F(w, 9, 5), rm = F(w, 20, 16);
    if (!((rn == a && rm == b) || (rn == b && rm == a))) return;
    if (!leaf_peek(ctx, exit_pc + 4, &w)) return;
    dbt_decode(w, exit_pc + 4, &xd);
    if (!leaf_pair(&xd, 2, 2, b, a, true)) return;
    if (!leaf_peek(ctx, exit_pc + 8, &w)) return;
    dbt_decode(w, exit_pc + 8, &xd);
    if (!leaf_pair(&xd, 1, 4, 29, 30, true)) return;
    if (!leaf_peek(ctx, exit_pc + 12, &w) || w != 0xD65F03C0u) return;
    lm->valid = true;
    lm->a = a; lm->b = b;
    lm->cmp_insn = dec[3].insn;
    lm->ret_pc = exit_pc + 12;
}

/* Emit guard + leaf fast path; internal path falls into the
 * normal merged body with live-in NZCV restored. */
static void emit_leaf_prefix(emit *e, const dbt_decoded *dec,
                             const leaf_match *lm) {
    e->cache_off = true; /* template owns its regs; state coherent */
    e->next_scratch = 9;
    ew(e, enc_mrs_nzcv(17)); /* save live-in NZCV */
    e->x17_valid = true;
    e->host_valid = false;
    uint32_t cmp_host = set_field(lm->cmp_insn, 9, 5, 23); /* x0->x23 */
    ew(e, cmp_host);
    int guard_b = e->n;
    ew(e, enc_bcond(2, 0)); /* b.hs internal */
    e->leaf_no_wb = true;
    e->pending_sp_x13 = true;
    int consumed = emit_frame_pair(e, dec, 0, 2);
    e->leaf_no_wb = false;
    e->pending_sp_x13 = false;
    assert(consumed == 2);
    (void)consumed;
    ew(e, cmp_host); /* re-derive guest exit NZCV */
    e->host_valid = true;
    int xi = add_exit(e, lm->ret_pc, e->block_pc, false);
    e->exits[xi].branch_idx = e->n;
    e->exits[xi].branch_kind = 0;
    ew(e, enc_b(0)); /* direct-chain eligible to ret block */
    e->buf[guard_b] = enc_bcond(2, e->n - guard_b);
    ew(e, enc_msr_nzcv(17)); /* restore live-in NZCV */
    e->host_valid = true;
    e->x17_valid = false;
    e->cache_off = false;
    e->stat_leaf = 1;
    /* Reset analyses the frame-pair emission recorded. */
    note_write_all(e);
    e->mem_off_valid = false;
    e->pending_alias[0] = e->pending_alias[1] = -1;
    e->pend_alias_guest = -1;
}

/* Tier-2 loop regalloc decision (docs/tier2-loop-regalloc.md
 * section 3). Called after fallthrough merging with the final
 * dec[] and mention counts (the cache voting scan, all regs).
 * Eligibility: EL0 tier-2 (caller gates sys/opt/wrap/idiom/leaf),
 * a self-loop branch to the block head inside the merged block,
 * and no indirect/BL/trap/system/unimplemented/CASP/exclusive/
 * LSE/CAS/MRS-MSR insn (templates and hard-coded scratch pairs
 * own their regs; MRS/MSR of NZCV/FPCR/FPSR/TPIDR excluded in
 * v1 along with every other MRS/MSR form). Assignment:
 * displaced pins are guest x0-x13 with zero mentions (never
 * x29/x30/SP); remap candidates are unpinned x14-x28 ranked by
 * mentions (hottest >= 4 required for P1), capped at
 * DBT_LOOP_REMAP_MAX; cache slots then take the top-2 remaining
 * unpinned/SP regs as today. Profitability: saved/iter estimate
 * = remapped mentions (state accesses eliminated) + 2 per
 * carried cache slot (backedge commit+reload); require
 * saved >= 8 and remaps <= saved for P1, else fall back to a
 * P0-only version when a cache slot exists, else reject. */
static int loop_cache_slot_count(const int uses[32],
                                 uint32_t remap_mask) {
    int picked[2] = {-1, -1}, count = 0;
    for (int slot = 0; slot < 2; slot++) {
        int best = -1, best_uses = 1; /* need >= 2, as cache voting */
        for (int g = 14; g <= 31; g++) {
            if (!(g < 29 || g == 31)) continue;
            if (g < 31 && ((remap_mask >> g) & 1u)) continue;
            if (uses[g] > best_uses && g != picked[0]) {
                best = g; best_uses = uses[g];
            }
        }
        picked[slot] = best;
        if (best >= 0) count++;
    }
    return count;
}
/* Build 19: collect loop-carried mem-proof candidates. A base
 * guest reg (0-30 or SP=31) qualifies when no insn in the merged
 * loop body writes it (insn_writes_reg, the apply_writes mirror;
 * excluded shapes -- BL/indirect/trap/system -- already returned
 * in the caller, so nothing in the body can call out, translate
 * new code, or grow the SMC span while the loop runs chained).
 * Accesses: imm-offset single/pair without writeback (reg-offset
 * index values vary; writeback writes the base). Per base the
 * guard covers the union range of all accesses and the store
 * sub-range; width capped so the guard window stays sane and a
 * near-end base demotes instead of slow-replaying every entry.
 * Saved estimate is conservative: bounds check (sub/cmp/b.hi = 3)
 * once per base per iteration (later same-base accesses are
 * already in-body proven) + SMC check (ldur/sub/tbnz = 3) once
 * per base with a store. Fills e->loop_proof[] with the top
 * DBT_LOOP_PROOF_MAX_BASES bases by saved estimate; returns the
 * total saved estimate. Caller decides profitability. */
static int loop_proof_collect(emit *e, const dbt_decoded *dec, int n) {
    e->loop_nproof = 0;
    e->loop_proof_saved = 0;
    if (!DBT_LOOP_PROOF || e->ctx->emit_suppress_loop_proof)
        return 0;
    uint64_t gsize = e->ctx->cfg.guest_size;
    if (gsize <= DBT_LOOP_PROOF_MAX_WIDTH + 64 ||
        e->ctx->cfg.guest_base > ~0ull - gsize)
        return 0; /* guard arithmetic assumes a non-wrapping window */
    bool written[32] = {false};
    for (int i = 0; i < n; i++)
        for (int g = 0; g < 32; g++)
            if (!written[g] && insn_writes_reg(&dec[i], g))
                written[g] = true;
    struct {
        bool any, has_store;
        int64_t lo, hi, slo, shi;
    } agg[32];
    memset(agg, 0, sizeof agg);
    for (int i = 0; i < n; i++) {
        const dbt_decoded *d = &dec[i];
        uint32_t insn = d->insn;
        int rn = F(insn, 9, 5);
        int64_t off;
        uint32_t access;
        bool is_store;
        if (d->kind == K_LDST_SINGLE) {
            int size = F(insn, 31, 30), v = BIT(insn, 26);
            int opc = F(insn, 23, 22), form = F(insn, 25, 24);
            if (!v && opc == 2 && size == 3) continue; /* prfm */
            int scale = v ? (opc >= 2 ? 4 : size) : size;
            access = 1u << scale;
            is_store = d->is_store;
            if (form == 1) {
                off = (int64_t)F(insn, 21, 10) << scale;
            } else if (!BIT(insn, 21) && F(insn, 11, 10) == 0) {
                off = (int)((int32_t)(insn << 11) >> 23); /* ldur */
            } else {
                continue; /* reg-offset / writeback / LDTR-STTR */
            }
        } else if (d->kind == K_LDST_PAIR) {
            int opc = F(insn, 31, 30), v = BIT(insn, 26);
            int mode = F(insn, 24, 23);
            if (mode == 1 || mode == 3) continue; /* writeback */
            int scale = v ? (opc == 0 ? 2 : opc == 1 ? 3 : 4)
                          : (opc == 2 ? 3 : 2);
            access = 2u << scale;
            is_store = !BIT(insn, 22);
            int imm7 = (int)((int32_t)(insn << 10) >> 25);
            off = (int64_t)imm7 << scale;
        } else {
            continue;
        }
        if (written[rn]) continue;
        int64_t end = off + (int64_t)access;
        if (!agg[rn].any) {
            agg[rn].any = true;
            agg[rn].lo = off; agg[rn].hi = end;
        } else {
            if (off < agg[rn].lo) agg[rn].lo = off;
            if (end > agg[rn].hi) agg[rn].hi = end;
        }
        if (is_store) {
            if (!agg[rn].has_store) {
                agg[rn].has_store = true;
                agg[rn].slo = off; agg[rn].shi = end;
            } else {
                if (off < agg[rn].slo) agg[rn].slo = off;
                if (end > agg[rn].shi) agg[rn].shi = end;
            }
        }
    }
    /* Rank bases by saved estimate desc, reg asc (deterministic). */
    int order[32], no = 0;
    for (int g = 0; g < 32; g++) {
        if (!agg[g].any) continue;
        if (agg[g].hi - agg[g].lo > DBT_LOOP_PROOF_MAX_WIDTH)
            continue;
        order[no++] = g;
    }
    for (int i = 1; i < no; i++) {
        int g = order[i], j = i - 1;
        int sg = 3 + (agg[g].has_store ? 3 : 0);
        while (j >= 0) {
            int h = order[j];
            int sh = 3 + (agg[h].has_store ? 3 : 0);
            if (sh > sg || (sh == sg && h < g)) break;
            order[j + 1] = h; j--;
        }
        order[j + 1] = g;
    }
    int total = 0;
    for (int i = 0; i < no && e->loop_nproof <
             DBT_LOOP_PROOF_MAX_BASES; i++) {
        int g = order[i];
        int k = e->loop_nproof++;
        e->loop_proof[k].base = g;
        e->loop_proof[k].lo = agg[g].lo;
        e->loop_proof[k].hi = agg[g].hi;
        e->loop_proof[k].slo = agg[g].slo;
        e->loop_proof[k].shi = agg[g].shi;
        e->loop_proof[k].has_store = agg[g].has_store;
        e->loop_proof[k].saved = 3 + (agg[g].has_store ? 3 : 0);
        total += e->loop_proof[k].saved;
    }
    e->loop_proof_saved = total;
    return total;
}
static void loop_regalloc_decide(emit *e, const dbt_decoded *dec,
                                 int n, uint64_t pc,
                                 const int uses[32]) {
    if (e->opt_level < 2 || e->ctx->cfg.wrap_mask_memory ||
        (!DBT_LOOP_CARRY && !DBT_LOOP_REMAP && !DBT_LOOP_PROOF))
        return;
    bool self_loop = false;
    for (int i = 0; i < n; i++) {
        const dbt_decoded *d = &dec[i];
        switch (d->kind) {
        case K_BR_BLR_RET: case K_TRAP: case K_SYSTEM:
        case K_UNIMPL: case K_CASP: case K_EXCLUSIVE:
        case K_LSE: case K_CAS: case K_MRS_MSR:
            return; /* excluded shape: plain tier-2 */
        case K_B_BL:
            if (BIT(d->insn, 31)) return; /* BL */
            if (d->target == pc) self_loop = true;
            break;
        case K_BCOND: case K_CBZ: case K_TBZ:
            if (d->target == pc) self_loop = true;
            break;
        default:
            break;
        }
    }
    if (!self_loop) return;
    /* Build 19: invariant-base mem proofs for this loop version.
     * Collected regardless of remap outcome; profitability below
     * decides whether they ride along or justify the version. */
    int proof_saved = loop_proof_collect(e, dec, n);
    int cand[15], ncand = 0;
    for (int g = 14; g <= 28; g++)
        if (uses[g] >= 2) cand[ncand++] = g;
    for (int i = 1; i < ncand; i++) { /* mentions desc, reg asc */
        int g = cand[i], j = i - 1;
        while (j >= 0 && (uses[cand[j]] < uses[g] ||
                          (uses[cand[j]] == uses[g] && cand[j] > g))) {
            cand[j + 1] = cand[j]; j--;
        }
        cand[j + 1] = g;
    }
    int disp[14], ndisp = 0;
    for (int g = 0; g <= 13; g++)
        if (uses[g] == 0) disp[ndisp++] = g;
    int cap = DBT_LOOP_REMAP ? DBT_LOOP_REMAP_MAX : 0;
    if (cap > 14) cap = 14;
    if (cap < 0 || ncand == 0 || uses[cand[0]] < 4) cap = 0;
    int nremap = ncand < ndisp ? ncand : ndisp;
    if (nremap > cap) nremap = cap;
    uint32_t remap_mask = 0;
    int saved = 0;
    for (int i = 0; i < nremap; i++) {
        remap_mask |= 1u << cand[i];
        saved += uses[cand[i]];
    }
    if (DBT_LOOP_CARRY)
        saved += 2 * loop_cache_slot_count(uses, remap_mask);
    bool accept = nremap > 0 && saved >= 8 && nremap <= saved;
    if (!accept && DBT_LOOP_CARRY) {
        /* P0-only fallback: carried cache slots, no remapping. */
        nremap = 0;
        saved = 2 * loop_cache_slot_count(uses, 0);
        accept = saved >= 2;
    }
    if (!accept && proof_saved >= 6) {
        /* Proof-only loop version: split entry exists solely so
         * the backedge skips the entry guard. Guard costs ~8-14
         * host insns per normal entry; saved >= 6/iter (one
         * invariant store, or two invariant bases) breaks even
         * within ~2 iterations. A lone invariant load (saved 3)
         * only rides along on a version accepted for remap/carry. */
        nremap = 0;
        saved = 0;
        accept = true;
    }
    if (!accept) {
        e->loop_nproof = 0;
        e->loop_proof_saved = 0;
        e->loop_rejected = true;
        return;
    }
    e->loop_active = true;
    e->loop_nremap = nremap;
    e->loop_saved = saved + proof_saved;
    for (int i = 0; i < nremap; i++) {
        e->loop_remap_guest[i] = cand[i];
        e->loop_displaced[i] = disp[i];
        e->loop_map[cand[i]] =
            (int8_t)pin_host_canonical(disp[i]);
        e->loop_displaced_mask |= 1u << disp[i];
    }
}
/* Build 19 entry guard for loop-carried mem proofs. Runs at the
 * normal entry only (backedge arrivals at loop_entry skip it),
 * before the shuffle, while residency is still canonical: base
 * values come from canonical pins / state slots. For each
 * invariant base: bounds-check the union range
 * [base+lo, base+hi) against the guest window and, for stores,
 * disjointness of [base+slo, base+shi) from the SMC span
 * [smc_lo, span_end) -- exact two-sided test, so stores below
 * the span (data before code) also prove. Temps x13-x16 are dead
 * at entry; no guest register, memory, or budget state is
 * touched. Any failure branches to the out-of-line demote stub
 * (emit_loop_guard_stub): exit_pc = block head, kind =
 * DBT_KIND_LOOP_GUARD, precise canonical state; the dispatcher
 * marks the pc demoted and retranslates without proofs, after
 * which the access faults / slow-replays / SMC-exits exactly as
 * unproven code (or is never reached, exactly as the guest
 * program dictates).
 * Pow2 guest size (the bench/app shape): fully flag-free guard
 * (bounds via offset|offset+width-1 mask test, SMC via sign
 * tests), so NZCV is never touched and short loops pay ~9 host
 * insns per entry. Otherwise cmp form with mrs/msr NZCV save. */
static void emit_loop_proof_guard(emit *e) {
    if (!e->loop_nproof) return;
    int start = e->n;
    uint64_t gsize = e->ctx->cfg.guest_size;
    bool pow2 = mem_pow2(e);
    if (!pow2) ew(e, enc_mrs_nzcv(17));
    for (int k = 0; k < e->loop_nproof; k++) {
        int g = e->loop_proof[k].base;
        int64_t lo = e->loop_proof[k].lo, hi = e->loop_proof[k].hi;
        int64_t width = hi - lo;
        if (g == 31) ew(e, enc_ldr_x(13, 19, OFF_SP));
        else if (pin_host_canonical(g) >= 0)
            ew(e, enc_mov_reg(13, pin_host_canonical(g)));
        else ew(e, enc_ldr_x(13, 19, OFF_X(g)));
        if (pow2 && width <= 4096) {
            /* x15 = offset_lo; fail iff offset_lo or
             * offset_lo+width-1 has bits outside the window
             * (negative offset sets high bits via the OR). */
            if (lo) emit_add_imm64(e, 14, 13, lo);
            ew(e, enc_sub_reg(15, lo ? 14 : 13, 22));
            ew(e, enc_add_imm(16, 15, (int)width - 1, 0));
            ew(e, 0xAA000000u | (15 << 16) | (16 << 5) | 16); /* orr */
            int bits = 63 - __builtin_clzll(gsize - 1) + 1;
            /* and x16,x16,#~(gsize-1): ones in bits [63:bits];
             * same encoding as the mem_prologue flag-free form. */
            ew(e, 0x92000000u | (1u << 22) |
                  ((uint32_t)((64 - bits) & 63) << 16) |
                  ((uint32_t)(63 - bits) << 10) | (16 << 5) | 16);
            e->loop_guard_fail[e->n_loop_guard_fail++] = e->n;
            ew(e, enc_cbz(16, true, true, 0)); /* cbnz demote */
        } else {
            emit_add_imm64(e, 14, 13, lo);
            ew(e, enc_sub_reg(15, 14, 22)); /* - guest_base (x22) */
            /* limit = guest_size-width, from x21 (size-64 with
             * interp slow path linked, else size) when the delta
             * fits imm12. */
            int64_t x21_val = (dbt_interp_step && gsize > 64)
                                  ? (int64_t)gsize - 64
                                  : (int64_t)gsize;
            int64_t delta = (int64_t)gsize - width - x21_val;
            if (delta >= 0 && delta < 4096)
                ew(e, enc_add_imm(16, 21, (int)delta, 0));
            else if (delta < 0 && delta > -4096)
                ew(e, enc_sub_imm(16, 21, (int)-delta, 0));
            else
                emit_mov_imm64(e, 16, gsize - (uint64_t)width);
            ew(e, enc_cmp_reg(15, 16));
            e->loop_guard_fail[e->n_loop_guard_fail++] = e->n;
            ew(e, enc_bcond(8, 0)); /* b.hi demote */
        }
        if (e->loop_proof[k].has_store) {
            int64_t slo = e->loop_proof[k].slo;
            int64_t shi = e->loop_proof[k].shi;
            if (pow2) {
                /* Flag-free two-sided: store_lo >= span_end
                 * passes inline; below-span stores fall through
                 * to the end <= smc_lo test. Bounds already
                 * passed, so addresses are in-window and the
                 * sign tests cannot wrap (span inside window,
                 * empty span end = guest_base <= store_lo). */
                if (slo) emit_add_imm64(e, 14, 13, slo);
                ew(e, enc_ldur_x(16, 19, DBT_RT_SMC_END));
                ew(e, enc_sub_reg(16, slo ? 14 : 13, 16));
                int ok_branch = e->n;
                ew(e, enc_tbz(16, 63, false, 0)); /* tbz: >= end */
                emit_add_imm64(e, 15, 13, shi); /* store end */
                ew(e, enc_ldur_x(16, 19, DBT_RT_SMC_LO));
                ew(e, enc_sub_reg(16, 16, 15)); /* smc_lo - end */
                e->loop_guard_fail[e->n_loop_guard_fail++] = e->n;
                ew(e, enc_tbz(16, 63, true, 0)); /* tbnz demote */
                e->buf[ok_branch] =
                    enc_tbz(16, 63, false, e->n - ok_branch);
            } else {
                emit_add_imm64(e, 14, 13, slo); /* store range lo */
                emit_add_imm64(e, 15, 13, shi); /* store range end */
                ew(e, enc_ldur_x(16, 19, DBT_RT_SMC_END));
                ew(e, enc_cmp_reg(14, 16));
                int ok_branch = e->n;
                ew(e, enc_bcond(2, 0)); /* b.hs: at/above span end */
                ew(e, enc_ldur_x(16, 19, DBT_RT_SMC_LO));
                ew(e, enc_cmp_reg(15, 16));
                e->loop_guard_fail[e->n_loop_guard_fail++] = e->n;
                ew(e, enc_bcond(8, 0)); /* b.hi: end > smc_lo */
                e->buf[ok_branch] = enc_bcond(2, e->n - ok_branch);
            }
        }
    }
    if (!pow2) ew(e, enc_msr_nzcv(17));
    e->stat_loop_guard = (uint32_t)(e->n - start);
}
/* Out-of-line demote stub, emitted with the other stubs. State
 * is canonical (guard ran pre-shuffle, nothing guest-visible was
 * touched); NZCV was restored on the guard ok path and is
 * restored here on the cmp-form fail path (pow2 guard is
 * flag-free, x17 never held NZCV). */
static void emit_loop_guard_stub(emit *e) {
    if (!e->n_loop_guard_fail) return;
    int start = e->n;
    bool pow2 = mem_pow2(e);
    if (!pow2) ew(e, enc_msr_nzcv(17));
    emit_exit_body(e, e->block_pc, DBT_KIND_LOOP_GUARD, 0, false);
    for (int i = 0; i < e->n_loop_guard_fail; i++) {
        int idx = e->loop_guard_fail[i];
        assert(start - idx < 8192); /* tbz imm14 reach */
        uint32_t w = e->buf[idx];
        if ((w & 0x7F000000u) == 0x36000000u) /* tbz/tbnz imm14 */
            e->buf[idx] = (w & ~0x0007FFE0u) |
                          (((uint32_t)(start - idx) & 0x3FFFu) << 5);
        else if ((w & 0x7E000000u) == 0x34000000u) /* cbz/cbnz */
            e->buf[idx] = (w & ~0x00FFFFE0u) |
                          (((uint32_t)(start - idx) & 0x7FFFFu) << 5);
        else /* b.cond imm19 */
            e->buf[idx] = enc_bcond(w & 15, start - idx);
    }
    e->stat_loop_guard += (uint32_t)(e->n - start);
}
/* Seed the guarded ranges into the body proof tables. Reserved
 * slots survive round-robin eviction for the whole body emission;
 * note_write(base) would still kill a seed, but the base is
 * invariant by construction, and note_write_all kinds are
 * excluded shapes. In-body records may merge-extend a seed only
 * on the strength of a check executed earlier in the same
 * iteration, which is sound for the same reason in-body proofs
 * are. */
static void seed_loop_proofs(emit *e) {
    int nsmc = 0;
    for (int k = 0; k < e->loop_nproof; k++) {
        struct proof_slot *p = &e->range_slots[k];
        p->valid = true;
        p->base = e->loop_proof[k].base;
        p->index = -1; p->option = 0; p->shift = 0;
        p->lo = e->loop_proof[k].lo;
        p->hi = e->loop_proof[k].hi;
        e->range_reserved_mask |= 1u << k;
        if (e->loop_proof[k].has_store) {
            struct proof_slot *s = &e->smc_slots[nsmc];
            s->valid = true;
            s->base = e->loop_proof[k].base;
            s->index = -1; s->option = 0; s->shift = 0;
            s->lo = e->loop_proof[k].slo;
            s->hi = e->loop_proof[k].shi;
            e->smc_reserved_mask |= 1u << nsmc;
            nsmc++;
        }
    }
    if (e->loop_nproof) {
        e->range_next = e->loop_nproof & 3;
        e->smc_next = nsmc & 3;
    }
}
/* Normal entry shuffle, then loop_entry. Plain str/ldr,
 * flag-free: spill displaced pins to state (state becomes
 * authoritative for them), load remapped regs from state, load
 * carried cache slots from state and mark them valid (the body
 * emission then assumes residency; loop_entry arrivals already
 * hold it). Arrivals here are dispatcher/icache/PIC/foreign
 * chains, all canonical residency with coherent state slots
 * for unpinned/cache regs. */
static void emit_loop_entry_shuffle(emit *e) {
    emit_loop_proof_guard(e); /* canonical residency, pre-shuffle */
    for (int i = 0; i < e->loop_nremap; i++) {
        ew(e, enc_str_x(pin_host_canonical(e->loop_displaced[i]), 19,
                        OFF_X(e->loop_displaced[i])));
        e->stat_loop_shuffle++;
    }
    for (int i = 0; i < e->loop_nremap; i++) {
        ew(e, enc_ldr_x(pin_host_canonical(e->loop_displaced[i]), 19,
                        OFF_X(e->loop_remap_guest[i])));
        e->stat_loop_shuffle++;
    }
    if (DBT_LOOP_CARRY) {
        for (int slot = 0; slot < 2; slot++) {
            if (e->cache_guest[slot] < 0) continue;
            ew(e, enc_ldr_x(cache_host(slot), 19,
                            cache_state_off(e->cache_guest[slot])));
            e->stat_loop_shuffle++;
            e->cache_valid[slot] = true;
            /* Dirty at body start in emission terms: a carried
             * slot may hold an uncommitted write from the
             * previous iteration when loop_entry is reached, so
             * every exit/pending mask snapshot must include it
             * until an in-body commit clears it. (Clean on the
             * normal-entry path, but masks are shared.) */
            e->cache_dirty[slot] = true;
        }
    }
    e->loop_entry_idx = e->n;
    seed_loop_proofs(e);
}

void dbt_emit_block(dbt_ctx *ctx, uint64_t pc, dbt_emit_result *res) {
    dbt_decoded dec[DBT_MAX_GUEST_INSNS];
    bool merged[DBT_MAX_GUEST_INSNS] = {false};
    int n = 0;
    uint64_t cur = pc;
    bool sys = ctx->cfg.system_mode;
    while (n < DBT_MAX_GUEST_INSNS &&
           (sys ? (cur & ~0xFFFull) == (pc & ~0xFFFull)
                : dbt_guest_range_ok(ctx, cur, 4))) {
        /* System blocks never cross a VA page: fetch translation is
         * per-page and the block records one PA page for SMC. */
        uint32_t insn;
        if (sys) {
            memcpy(&insn, ctx->emit_host_ptr + (cur - pc), 4);
        } else {
            insn = dbt_read_guest_insn(ctx, cur);
        }
        dbt_decode(insn, cur, &dec[n]);
        n++;
        cur += 4;
        if (dec[n - 1].terminal) {
            /* Block merging: a branch (not BL, which writes x30) to
             * the very next instruction is a nop -- both conditional
             * outcomes land at cur. Merge through it instead of
             * ending the block and paying an exit stub + chain hop.
             * Guest range stays contiguous, so SMC page tracking is
             * unaffected. */
            dbt_decoded *d = &dec[n - 1];
            bool mergeable =
                (d->kind == K_BCOND || d->kind == K_CBZ ||
                 d->kind == K_TBZ ||
                 (d->kind == K_B_BL && !BIT(d->insn, 31))) &&
                d->target == cur;
            if (!mergeable) break;
            d->kind = K_HINT;
            d->insn = NOP_WORD;
            d->terminal = false;
            d->nzcv_use = false;
        }
    }
    /* NZCV liveness: live-out at block end (exit stubs/trampoline). */
    bool live_after[DBT_MAX_GUEST_INSNS];
    bool live = true;
    for (int i = n - 1; i >= 0; i--) {
        live_after[i] = live;
        if (dec[i].nzcv_def) live = dec[i].nzcv_use;
        else if (dec[i].nzcv_use) live = true;
    }

    emit e;
    memset(&e, 0, sizeof e);
    e.ctx = ctx;
    e.buf = ctx->emit_buf;
    e.cap = ctx->emit_cap_words;
    e.block_pc = pc;
    res->pic_lit_off[0] = res->pic_lit_off[1] = -1;
    res->pic_branch_off[0] = res->pic_branch_off[1] = -1;
    res->pic_budget_cbz_off = res->pic_budget_cbnz_off = -1;
    res->pic_icache_off = -1;
    res->pic_branch_pc = 0;
    res->stat_leaf = 0;
    res->dep_end = 0;
    res->loop_entry_off = -1;
    res->loop_remaps = 0;
    res->loop_rejected = false;
    res->stat_loop_shuffle = 0;
    res->loop_proofs = 0;
    res->stat_loop_guard = 0;
    for (int i = 0; i < 31; i++) e.loop_map[i] = -1;
    e.loop_entry_idx = -1;
    e.host_valid = true;
    e.x17_valid = false;
    e.sys = sys;
    e.opt_level = ctx->emit_opt_level ? ctx->emit_opt_level : 1;
    if (sys) {
        e.el = ctx->emit_el;
        uint64_t sctlr = ctx->state->sys.sctlr_el1;
        e.mmu_on = (sctlr & 1) != 0;
        e.align_a = (sctlr & 2) != 0;
        e.sa = e.el == 1 ? (sctlr & (1ull << 3)) != 0
                         : (sctlr & (1ull << 4)) != 0;
        e.fp_trapped = dbt_sys_fp_trapped(ctx->state);
    }

    e.cache_guest[0] = e.cache_guest[1] = -1;
    e.scratch_alias[0] = e.scratch_alias[1] = -1;
    e.pending_alias[0] = e.pending_alias[1] = -1;
    e.pend_alias_guest = -1;
    bool ended = false;
    idiom_match im;
    if (!sys && e.opt_level >= 2 && !ctx->cfg.wrap_mask_memory &&
        idiom_match_loop(dec, n, pc, &im)) {
        e.cache_off = true; /* idiom bodies own x11/x12 */
        ended = emit_idiom(&e, dec, n, live_after, &im);
        e.cache_off = false;
    }
    leaf_match lm;
    lm.valid = false;
    if (!ended && !sys && e.opt_level >= 2 &&
        !ctx->cfg.wrap_mask_memory && dbt_interp_step &&
        ctx->cfg.guest_size > 64)
        leaf_match_shape(ctx, dec, n, pc, &lm);
    if (!ended && !sys) {
        /* Fallthrough merging (build 8): extend the block through
         * conditional branches (b.cond/cbz/tbz) into their
         * fallthrough successor, up to 4 merges / 64 guest insns.
         * The taken path exits via its stub (cache commit there);
         * fallthrough pays no chain hop and const/proof/cache state
         * carries across. Guest range stays contiguous (SMC page
         * tracking unchanged); budget still counts backedge exits
         * and indirect branches exactly. Done after the idiom
         * attempt so tier-2 loop templates see the unmerged shape. */
        int merges = 0;
        while (merges < 4 && n > 0 && n < DBT_MAX_GUEST_INSNS &&
               dec[n - 1].terminal &&
               (dec[n - 1].kind == K_BCOND ||
                dec[n - 1].kind == K_CBZ ||
                dec[n - 1].kind == K_TBZ) &&
               !(dec[n - 1].kind == K_BCOND &&
                 F(dec[n - 1].insn, 3, 0) >= 14) &&
               dbt_guest_range_ok(ctx, cur, 4)) {
            merged[n - 1] = true;
            dec[n - 1].terminal = false;
            merges++;
            while (n < DBT_MAX_GUEST_INSNS &&
                   dbt_guest_range_ok(ctx, cur, 4)) {
                uint32_t insn = dbt_read_guest_insn(ctx, cur);
                dbt_decode(insn, cur, &dec[n]);
                n++;
                cur += 4;
                if (dec[n - 1].terminal) {
                    dbt_decoded *d = &dec[n - 1];
                    bool mergeable =
                        (d->kind == K_BCOND || d->kind == K_CBZ ||
                         d->kind == K_TBZ ||
                         (d->kind == K_B_BL && !BIT(d->insn, 31))) &&
                        d->target == cur;
                    if (!mergeable) break;
                    d->kind = K_HINT;
                    d->insn = NOP_WORD;
                    d->terminal = false;
                    d->nzcv_use = false;
                }
            }
        }
        if (merges) {
            bool live = true;
            for (int i = n - 1; i >= 0; i--) {
                live_after[i] = live;
                if (dec[i].nzcv_def) live = dec[i].nzcv_use;
                else if (dec[i].nzcv_use) live = true;
            }
        }
    }
    if (!ended && !sys) {
        /* Intra-block cache assignment: top-2 unpinned guest regs
         * (x14-x28, SP) by operand-use count in this block, >=2
         * uses. Field extraction is kind-aware enough that imm
         * fields do not vote. */
        int uses[32] = {0};
        for (int i = 0; i < n; i++) {
            const dbt_decoded *d = &dec[i];
            uint32_t insn = d->insn;
            int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
            int rm = F(insn, 20, 16), ra = F(insn, 14, 10);
            switch (d->kind) {
            case K_ADR: case K_MOVE_WIDE:
                uses[rd]++; break;
            case K_ADD_SUB_IMM: case K_LOGICAL_IMM:
                uses[rd]++; uses[rn]++; break;
            case K_DP_LOGICAL_SHIFT: case K_DP_ADDSUB_SHIFT:
            case K_DP_ADDSUB_EXT: case K_ADC_SBC: case K_CSEL:
            case K_DP2: case K_EXTR:
                uses[rd]++; uses[rn]++; uses[rm]++; break;
            case K_DP3:
                uses[rd]++; uses[rn]++; uses[rm]++; uses[ra]++; break;
            case K_BITFIELD: case K_DP1:
                uses[rd]++; uses[rn]++; break;
            case K_CCMP:
                uses[rn]++; if (!BIT(insn, 11)) uses[rm]++; break;
            case K_CBZ: case K_TBZ:
                uses[rd]++; break;
            case K_BR_BLR_RET:
                uses[rn]++; break;
            case K_LDST_SINGLE: case K_LDAPUR: case K_DC_ZVA:
                uses[rn]++; uses[rd]++;
                if (F(insn, 25, 24) != 1 && BIT(insn, 21)) uses[rm]++; /* reg-offset form (build 10 voting fix) */
                break;
            case K_LDST_PAIR:
                uses[rn]++; uses[rd]++; uses[ra]++; break;
            case K_LDST_LITERAL:
                uses[rd]++; break;
            case K_EXCLUSIVE:
                uses[rn]++; uses[rd]++; uses[rm]++; uses[ra]++; break;
            case K_LSE: case K_CAS:
                uses[rn]++; uses[rd]++; uses[rm]++; break;
            case K_CASP:
                uses[rn]++; uses[rm]++; uses[rd]++; break;
            case K_SIMD_LDST_MULTI: case K_SIMD_LDST_SINGLE:
                uses[rn]++; if (BIT(insn, 23) && rm != 31) uses[rm]++;
                break;
            case K_MRS_MSR:
                uses[rd]++; break;
            case K_FP_CONVERT: {
                int opc = F(insn, 18, 16);
                if (opc <= 1 || opc == 4 || opc == 5 || opc == 6)
                    uses[rd]++;
                else uses[rn]++;
                break;
            }
            case K_SIMD_COPY: {
                int imm4 = F(insn, 14, 11);
                if (!BIT(insn, 29) && (imm4 == 1 || imm4 == 3))
                    uses[rn]++;
                else if (!BIT(insn, 29) && (imm4 == 5 || imm4 == 7))
                    uses[rd]++;
                break;
            }
            default: break;
            }
        }
        /* Loop regalloc decision on the final merged dec[] +
         * mention counts; cache slots then pick from regs not
         * remapped. Idiom (ended) and leaf blocks never reach a
         * loop version: templates own their regs. */
        if (!lm.valid)
            loop_regalloc_decide(&e, dec, n, pc, uses);
        for (int slot = 0; slot < 2; slot++) {
            int best = -1, best_uses = 1; /* need >= 2 */
            for (int g = 14; g <= 31; g++) {
                if (g < 29 || g == 31) {
                    if (uses[g] > best_uses &&
                        g != e.cache_guest[0] &&
                        (g == 31 || e.loop_map[g] < 0)) {
                        best = g; best_uses = uses[g];
                    }
                }
            }
            e.cache_guest[slot] = best;
        }
    }
    if (!ended && !sys) {
        /* self_defer_mask: slot guest reg overwritten before any
         * read or trap-capable insn from block entry. Conservative
         * kind whitelist (pure DP, no memory/trap/helper). */
        for (int slot = 0; slot < 2; slot++) {
            int g = e.cache_guest[slot];
            if (g < 0 || g == 31) continue; /* SP: rd=31 ambiguity */
            for (int i = 0; i < n; i++) {
                const dbt_decoded *d = &dec[i];
                uint32_t insn = d->insn;
                int rd = F(insn, 4, 0), rn = F(insn, 9, 5);
                int rm = F(insn, 20, 16), ra = F(insn, 14, 10);
                bool reads = false, writes = false, pure = true;
                switch (d->kind) {
                case K_ADR: case K_MOVE_WIDE:
                    writes = rd == g; break;
                case K_ADD_SUB_IMM: case K_LOGICAL_IMM:
                    reads = rn == g; writes = rd == g; break;
                case K_DP_LOGICAL_SHIFT: case K_DP_ADDSUB_SHIFT:
                case K_DP_ADDSUB_EXT: case K_ADC_SBC: case K_CSEL:
                case K_DP2: case K_EXTR:
                    reads = rn == g || rm == g; writes = rd == g;
                    break;
                case K_DP3:
                    reads = rn == g || rm == g || ra == g;
                    writes = rd == g; break;
                case K_BITFIELD: /* BFI reads old rd */
                    reads = rn == g || rd == g; break;
                case K_DP1:
                    reads = rn == g; writes = rd == g; break;
                case K_HINT:
                    break;
                default:
                    pure = false; break;
                }
                if (!pure || reads) break;
                if (writes) { e.self_defer_mask |= 1 << slot; break; }
            }
        }
    }
    if (!ended && lm.valid) emit_leaf_prefix(&e, dec, &lm);
    if (!ended && e.loop_active) emit_loop_entry_shuffle(&e);
    /* Win 3 lookahead view of the final (merged) block. Idiom and
     * leaf emission above run with dec=NULL (no widening). */
    e.dec = dec;
    e.dec_n = n;
    e.cur_i = 0;
    for (int i = 0; !ended && i < n; i++) {
        e.cur_i = i;
        e.next_scratch = 9; /* peephole emission allocates scratches */
        e.cache_inuse[0] = e.cache_inuse[1] = false;
        int consumed = emit_peephole(&e, dec, i, n);
        if (consumed > 0) {
            /* Peepholes form addresses in x13 (frame/quad/combine);
             * addr CSE does not survive them. Live aliases/extracts
             * survive via their internal note_write/alloc kills. */
            e.addr.valid = false;
            install_pending_live(&e);
            i += consumed - 1; continue;
        }
        int creg; uint64_t cval;
        bool has_const = pending_const(&e, &dec[i], &creg, &cval);
        int kreg; uint64_t kval;
        bool has_kz = pending_known_zero(&e, &dec[i], &kreg, &kval);
        e.cur_merged = merged[i];
        if (!emit_insn(&e, &dec[i], live_after[i])) { ended = true; break; }
        apply_writes(&e, &dec[i]);
        install_pending_live(&e);
        if (has_const) {
            e.const_valid[creg] = true;
            e.const_val[creg] = cval;
        }
        if (has_kz) e.known_zero[kreg] = kval;
    }
    if (!ended) {
        if (!e.loop_active) cache_commit_dirty(&e);
        /* Fallthrough exit (64-insn cap or end of guest memory);
         * loop version canonicalizes in its stub (mask snapshot). */
        int xi = add_exit(&e, cur, cur - 4, true);
        (void)xi;
    }
    /* Stub emission: residency is canonical from here (each stub
     * canonicalizes at its start), so host_of resolves canonical
     * pins -- load-bearing for the combine-fault stub replay. */
    e.loop_canonical = true;
    /* Exit stubs: fallthrough stub first so body falls into it.
     * The build-19 demote stub goes after it (branch target only;
     * placing it first would break body fallthrough). */
    for (int i = 0; i < e.n_exits; i++)
        if (e.exits[i].fallthrough) emit_exit_stub(&e, i);
    emit_loop_guard_stub(&e);
    for (int i = 0; i < e.n_exits; i++)
        if (!e.exits[i].fallthrough) emit_exit_stub(&e, i);
    if (e.stat_idiom && e.idiom_back_exit >= 0) {
        int pw = e.exits[e.idiom_back_exit].patch_word_idx;
        e.buf[pw] = enc_b(e.idiom_scalar_start - pw);
        int fpw = e.exits[e.n_exits - 1].patch_word_idx;
        e.buf[e.idiom_fall_b] = enc_b(fpw - e.idiom_fall_b);
    }
    /* Indirect stubs (build 7): budget/PIC/icache are inline at the
     * terminal; here only the out-of-line budget-exit and miss
     * bodies, the demoted-PIC icache stub, and literals.
     * Miss: exit_pc = target (src reg), fault_addr = owner block pc
     * (dispatcher finds the PIC site),
     * kind=INDIRECT. Budget exit: exit_pc = target, kind=BUDGET.
     * Both precise; NZCV already host-valid. */
    if (e.has_indirect) {
        int budget_ldr = -1;
        if (e.ind_budget_cbz >= 0) {
            int check_idx = e.ind_budget_cbz + 4;
            e.buf[e.ind_budget_cbz] =
                enc_cbz(8, false, true, check_idx - e.ind_budget_cbz);
            e.buf[e.ind_budget_cbnz] =
                enc_cbz(8, true, true, check_idx - e.ind_budget_cbnz);
            int budget_idx = e.n;
            e.buf[e.ind_budget_b] = enc_b(budget_idx - e.ind_budget_b);
            ew(&e, enc_str_x(e.indirect_src, 19, OFF_EXIT_PC));
            ew(&e, 0x52800000u | ((DBT_TRAP_BUDGET & 0xFFFF) << 5) | 16);
            ew(&e, 0xB9000000u | ((OFF_TRAP_KIND / 4) << 10) | (19 << 5) | 16);
            budget_ldr = e.n;
            ew(&e, 0x58000010u); /* ldr x16, trampoline lit */
            ew(&e, 0xD61F0200u); /* br x16 */
        }
        if (e.indirect_pic) {
            /* Demoted path: budget branches repointed here by the
             * dispatcher; icache check with the same src reg. */
            e.ind_icache_site = e.n;
            emit_icache_check(&e, e.indirect_src);
        }
        int miss_idx = e.n;
        for (int i = 0; i < e.n_ind_miss; i++) {
            int idx = e.ind_miss[i];
            if ((e.buf[idx] >> 24) == 0x36u) /* tbz imm14 */
                e.buf[idx] = (e.buf[idx] & ~0x0007FFE0u) |
                             (((uint32_t)(miss_idx - idx) & 0x3FFFu) << 5);
            else
                e.buf[idx] = enc_cbz(e.buf[idx] & 31, true, true,
                                     miss_idx - idx);
        }
        if (e.indirect_pic) {
            e.buf[e.ind_pic_cbnz[0]] = enc_cbz(
                16, true, true, e.ind_pic_ldr[1] - e.ind_pic_cbnz[0]);
            /* sys: slot-1 miss -> inline icache check; EL0: -> miss */
            int pic_miss_idx = e.sys ? e.ind_pic_fall : miss_idx;
            e.buf[e.ind_pic_cbnz[1]] =
                enc_cbz(16, true, true, pic_miss_idx - e.ind_pic_cbnz[1]);
            for (int s = 0; s < 2; s++)
                e.buf[e.ind_pic_patch[s]] =
                    enc_b(miss_idx - e.ind_pic_patch[s]);
        }
        ew(&e, enc_str_x(e.indirect_src, 19, OFF_EXIT_PC));
        /* fault_addr = owner block pc (both modes): dispatcher
         * finds the PIC site to arm. Branch pc is pic_branch_pc. */
        emit_mov_imm64(&e, 16, e.block_pc);
        ew(&e, enc_str_x(16, 19, OFF_FAULT));
        ew(&e, 0x52800000u | ((DBT_KIND_INDIRECT & 0xFFFF) << 5) | 16);
        ew(&e, 0xB9000000u | ((OFF_TRAP_KIND / 4) << 10) | (19 << 5) | 16);
        int miss_ldr = e.n;
        ew(&e, 0x58000010u);
        ew(&e, 0xD61F0200u);
        if (e.n & 1) ew(&e, NOP_WORD);
        int lit_idx = e.n;
        uint64_t exit_addr = (uint64_t)(uintptr_t)&dbt_exit_trampoline;
        ew(&e, (uint32_t)exit_addr);
        ew(&e, (uint32_t)(exit_addr >> 32));
        if (budget_ldr >= 0)
            e.buf[budget_ldr] =
                0x58000010u | (((lit_idx - budget_ldr) & 0x7FFFF) << 5);
        e.buf[miss_ldr] =
            0x58000010u | (((lit_idx - miss_ldr) & 0x7FFFF) << 5);
        if (e.indirect_pic) {
            for (int s = 0; s < 2; s++) {
                int pic_lit_idx = e.n;
                ew(&e, 0); /* cached target pc; 0 = uninstalled */
                ew(&e, 0);
                e.buf[e.ind_pic_ldr[s]] =
                    0x58000010u |
                    (((pic_lit_idx - e.ind_pic_ldr[s]) & 0x7FFFF) << 5);
                res->pic_lit_off[s] = pic_lit_idx;
                res->pic_branch_off[s] = e.ind_pic_patch[s];
            }
            res->pic_budget_cbz_off = e.ind_budget_cbz;
            res->pic_budget_cbnz_off = e.ind_budget_cbnz;
            res->pic_icache_off = e.ind_icache_site;
            res->pic_branch_pc = e.indirect_pc;
        }
    }
    /* Pending fault/SMC stubs. */
    e.cache_off = true; /* stub bodies use build-7 scratch behavior */
    for (int i = 0; i < e.n_pending; i++) {
        pending_stub *p = &e.pending[i];
        int stub_start = e.n;
        e.next_scratch = 9;
        e.cache_inuse[0] = e.cache_inuse[1] = false;
        if (p->branch_kind == 1)
            e.buf[p->branch_idx] =
                enc_cbz(16, true, true, stub_start - p->branch_idx);
        else if (p->branch_kind == 2)
            e.buf[p->branch_idx] =
                enc_tbz(16, 63, true, stub_start - p->branch_idx);
        else
            e.buf[p->branch_idx] =
                enc_bcond(e.buf[p->branch_idx] & 0xF,
                          stub_start - p->branch_idx);
        /* Intra-block cache: commit slots dirty at the branch point
         * before any stub code clobbers x11/x12. Loop version:
         * full canonicalize (remapped + displaced + cache mask)
         * at every pending stub -- bounds fault, SMC, mem-slow
         * (dispatcher interpreter-steps from state, so state must
         * be fully coherent), combine fault (replay below then
         * reads/writes canonical residency; its rt1 is mentioned
         * in the body, hence never a displaced guest). Snapshot
         * point is the check branch: remapped regs hold exactly
         * the architecturally-done writes at that point, same
         * argument as the cache dirty mask. */
        emit_canonicalize(&e, p->cache_dirty_mask);
        if (p->type == 5) { /* DSB flush: host DSB first (memory
                               ordering exactly as the zero-pending
                               path), then exit; dispatcher barrier
                               hook broadcasts + waits for peers
                               before resuming at pc+4. */
            ew(&e, p->size); /* guest DSB word */
            emit_exit_body(&e, p->pc, DBT_KIND_SYS_INSN,
                           (int64_t)p->size, p->nzcv_restore);
        } else if (p->type == 3) { /* system mem slow: x13 = VA */
            ew(&e, enc_str_x(13, 19, OFF_FAULT));
            emit_exit_body(&e, p->pc, DBT_KIND_SYS_MEM,
                           (int64_t)p->size, true);
        } else if (p->type == 4) { /* EL0 mem slow: interp-step one insn */
            ew(&e, enc_str_x(13, 19, OFF_FAULT));
            emit_exit_body(&e, p->pc, DBT_KIND_MEM_SLOW,
                           (int64_t)(p->size | (p->is_store_c ? 0x100 : 0)),
                           p->nzcv_restore);
        } else if (p->type == 0) { /* mem fault: x13 = guest fault address */
            ew(&e, enc_str_x(13, 19, OFF_FAULT));
            emit_exit_body(&e, p->pc, DBT_TRAP_MEM_FAULT, -1, true);
        } else if (p->type == 2) {
            /* Combine fault: combined bounds check failed. Replay
             * the first access alone for precise state: x13 = min
             * address, x17 = guest NZCV. First access at x13+delta1;
             * if it faults, exit at pc1 with no access; if it
             * succeeds (store: after its SMC check), fault at pc2
             * with fault_addr = the other half's address. */
            e.next_scratch = 9;
            uint32_t access = p->size;
            if (p->delta1) emit_add_imm64(&e, 13, 13, p->delta1);
            if (ctx->cfg.guest_base != 0)
                ew(&e, enc_sub_reg(15, 13, 22));
            else
                ew(&e, enc_mov_reg(15, 13));
            if (dbt_interp_step && ctx->cfg.guest_size > 64)
                ew(&e, enc_add_imm(16, 21, 64 - (int)access, 0));
            else
                ew(&e, enc_sub_imm(16, 21, (int)access, 0));
            ew(&e, enc_cmp_reg(15, 16));
            int hi_idx = e.n;
            ew(&e, enc_bcond(8, 0)); /* b.hi fault1 */
            ew(&e, enc_add_reg(14, 13, 20));
            dst_t dst = {0, 0, false, -1};
            int rt_host = p->is_store_c
                              ? src_reg(&e, p->rt1, false)
                              : dst_reg(&e, p->rt1, false, &dst);
            ew(&e, ((uint32_t)p->size_c << 30) | (7u << 27) |
                   (1u << 24) | ((p->is_store_c ? 0u : 1u) << 22) |
                   (14 << 5) | rt_host);
            if (!p->is_store_c) commit_dst(&e, &dst);
            int smc_branch = -1;
            if (p->is_store_c) {
                ew(&e, enc_ldur_x(16, 19, DBT_RT_SMC_END));
                ew(&e, enc_cmp_reg(13, 16)); /* addr vs absolute end */
                smc_branch = e.n;
                ew(&e, enc_bcond(3, 0)); /* b.lo smc exit */
            }
            /* Fault at second instruction. */
            emit_add_imm64(&e, 16, 13,
                           p->delta1 ? -(int64_t)access : (int64_t)access);
            ew(&e, enc_str_x(16, 19, OFF_FAULT));
            emit_exit_body(&e, p->pc2, DBT_TRAP_MEM_FAULT, -1, true);
            if (smc_branch >= 0) {
                e.buf[smc_branch] =
                    enc_bcond(3, e.n - smc_branch);
                ew(&e, enc_str_x(13, 19, OFF_FAULT));
                emit_exit_body(&e, p->pc2, DBT_KIND_SMC,
                               (int64_t)access, true);
            }
            e.buf[hi_idx] = enc_bcond(8, e.n - hi_idx);
            ew(&e, enc_str_x(13, 19, OFF_FAULT));
            emit_exit_body(&e, p->pc, DBT_TRAP_MEM_FAULT, -1, true);
        } else { /* SMC: x13 = store VA (EL0) / x14 = host addr (sys) */
            if (p->sp_x13) /* leaf: guest SP = frame addr in x13 */
                ew(&e, enc_str_x(13, 19, OFF_SP));
            ew(&e, enc_str_x(e.sys ? 14 : 13, 19, OFF_FAULT));
            emit_exit_body(&e, p->next_pc, DBT_KIND_SMC,
                           (int64_t)p->size, p->nzcv_restore);
        }
    }

    if (e.n_bl_lits) {
        if (e.n & 1) ew(&e, NOP_WORD);
        for (int i = 0; i < e.n_bl_lits; i++) {
            int lit_idx = e.n;
            e.buf[e.bl_lit_idx[i]] =
                0x5800001Eu |
                (((lit_idx - e.bl_lit_idx[i]) & 0x7FFFF) << 5);
            ew(&e, (uint32_t)e.bl_lit_val[i]);
            ew(&e, (uint32_t)(e.bl_lit_val[i] >> 32));
        }
    }
    res->host_words = e.n;
    res->stat_mem_checks = e.stat_mem_checks;
    res->stat_mem_proven = e.stat_mem_proven;
    res->stat_smc_checks = e.stat_smc_checks;
    res->stat_spill_loads = e.stat_spill_loads;
    res->stat_spill_stores = e.stat_spill_stores;
    res->stat_idiom = e.stat_idiom;
    res->stat_leaf = (uint32_t)e.stat_leaf;
    res->loop_entry_off = e.loop_active ? e.loop_entry_idx : -1;
    res->loop_remaps = e.loop_active ? e.loop_nremap : 0;
    res->loop_rejected = e.loop_rejected;
    res->stat_loop_shuffle = e.stat_loop_shuffle;
    res->loop_proofs = e.loop_active ? e.loop_nproof : 0;
    res->stat_loop_guard = e.stat_loop_guard;
    res->dep_end = lm.valid ? lm.ret_pc + 4 : 0;
    res->guest_end = cur;
    res->guest_insns = n;
    res->n_exits = e.n_exits;
    for (int i = 0; i < e.n_exits; i++) {
        res->exits[i].target = e.exits[i].target;
        res->exits[i].patch_word_off = e.exits[i].patch_word_idx;
        res->exits[i].direct_word_off = e.exits[i].direct_word_idx;
        res->exits[i].patch_kind = e.exits[i].branch_kind + 1;
        res->exits[i].no_chain = e.exits[i].no_chain;
        res->exits[i].backedge = e.exits[i].backedge;
        res->exits[i].loop_backedge = e.exits[i].loop_backedge;
    }
}
