/* LazyDBT runtime: block cache, direct chaining, inline indirect-
 * branch cache, SMC invalidation, code-cache bump allocation with
 * full flush, dispatcher loop.
 *
 * Threading: one guest thread per dbt_ctx (DESIGN.md). Phase 5
 * multicore: one ctx per vCPU, each on its own host thread with its
 * own code cache/TLB/block cache, sharing guest RAM. Cross-vCPU
 * invalidation goes through the thread-safe pending queue
 * (dbt_sys_request_invalidate) applied at dispatcher loop top;
 * dbt_invalidate_range/dbt_flush_all remain owner-thread calls
 * (between dbt_run calls, or internally while no translated block
 * of this ctx is executing).
 */
#include "dbt_internal.h"
#include <assert.h>

/* Weak: system-mode slow path interpreter-steps device/crossing
 * accesses when the interpreter is linked (see dbt_interp.c). */
__attribute__((weak)) extern dbt_trap_kind dbt_sys_interp_step(
    dbt_state *st, const dbt_sys_callbacks *cb, bool *excl_valid,
    uint64_t *excl_addr, unsigned *excl_size);
/* Weak: EL0 conservative-bounds slow path interpreter-steps the one
 * access when the interpreter is linked (emitter only emits the
 * conservative check then; see mem_prologue in dbt_emit.c). */
__attribute__((weak)) extern dbt_trap_kind dbt_interp_step(dbt_ctx *ctx);

/* Trampoline .S hardcodes these offsets. */
_Static_assert(offsetof(dbt_state, x) == 0, "x offset");
_Static_assert(offsetof(dbt_state, sp) == 248, "sp offset");
_Static_assert(offsetof(dbt_state, pc) == 256, "pc offset");
_Static_assert(offsetof(dbt_state, nzcv) == 264, "nzcv offset");
_Static_assert(offsetof(dbt_state, fpcr) == 272, "fpcr offset");
_Static_assert(offsetof(dbt_state, fpsr) == 280, "fpsr offset");
_Static_assert(offsetof(dbt_state, v) == 288, "v offset");
_Static_assert(offsetof(dbt_state, budget) == 800, "budget offset");
_Static_assert(offsetof(dbt_state, exit_pc) == 808, "exit_pc offset");
_Static_assert(offsetof(dbt_state, fault_addr) == 816, "fault offset");
_Static_assert(offsetof(dbt_state, trap_kind) == 824, "trap_kind offset");
_Static_assert(offsetof(dbt_state, trap_insn) == 828, "trap_insn offset");

#if !defined(__aarch64__)
/* Host-native build (x86_64 unit tests): translated ARM64 code cannot
 * execute here. dbt_run surfaces this as a precise UNIMPLEMENTED trap
 * at the entry pc instead of pretending to run. Decoder/emitter and
 * cache/chaining bookkeeping are fully testable in this build. */
int dbt_enter(dbt_state *state, uint8_t *mem, uint64_t size,
              uint64_t base, void *block_code) {
    (void)mem; (void)size; (void)base; (void)block_code;
    state->exit_pc = state->pc;
    state->trap_kind = DBT_TRAP_UNIMPLEMENTED;
    return DBT_TRAP_UNIMPLEMENTED;
}
void dbt_exit_trampoline(void) { }
void dbt_icache_empty_miss(void) { }
#endif

#define TOMBSTONE ((dbt_block *)(uintptr_t)-1)

static void default_icache_flush(void *p, size_t n) {
#if defined(__aarch64__)
    __builtin___clear_cache((char *)p, (char *)p + n);
#else
    (void)p; (void)n;
#endif
}
static void code_writable(dbt_ctx *ctx, bool w) {
    if (ctx->cfg.code_writable) ctx->cfg.code_writable(w);
}
static void code_flush_range(dbt_ctx *ctx, void *p, size_t n) {
    ctx->cfg.icache_flush(p, n);
}
/* Translate an execute-view code pointer to the writable alias when
 * the embedder dual-mapped the cache; identity otherwise. */
static void *code_write_ptr(dbt_ctx *ctx, void *exec_ptr) {
    if (!ctx->cfg.code_write_cache) return exec_ptr;
    return ctx->cfg.code_write_cache +
           ((uint8_t *)exec_ptr - ctx->cfg.code_cache);
}

static uint64_t *rt_slot(dbt_ctx *ctx, int off);
/* DSB-deferred broadcast queue (lane B; defined with the system
 * invalidation code below). */
static void defer_broadcast(dbt_ctx *ctx, int kind, uint64_t va,
                            uint64_t asid);
static void flush_deferred_broadcasts(dbt_ctx *ctx);
static void send_broadcast(dbt_ctx *ctx, int kind, uint64_t va,
                           uint64_t asid);
/* Preset every indirect-cache entry to the empty-miss trampoline
 * (plain-tag compare: only guest target 0 matches tag 0, and it
 * must miss precisely, never jump to NULL). */
static void icache_preset(dbt_ctx *ctx) {
    for (int i = 0; i < DBT_ICACHE_ENTRIES; i++) {
        ctx->icache[i].tag = 0;
        ctx->icache[i].host_code = (uint8_t *)&dbt_icache_empty_miss;
    }
    if (ctx->sys_icache)
        for (int i = 0; i < DBT_SYS_ICACHE_ENTRIES; i++) {
            ctx->sys_icache[i].tag = 0;
            ctx->sys_icache[i].host_code =
                (uint8_t *)&dbt_icache_empty_miss;
            ctx->sys_icache[i].class_key = 0;
            ctx->sys_icache[i].pad = 0;
        }
}
dbt_ctx *dbt_create(const dbt_config *cfg) {
    if (!cfg || !cfg->guest_mem || !cfg->code_cache ||
        cfg->code_cache_size < 4096)
        return NULL;
    if (cfg->system_mode &&
        (!cfg->sys_callbacks || !cfg->sys_callbacks->bus_read ||
         !cfg->sys_callbacks->bus_write || cfg->wrap_mask_memory ||
         ((uintptr_t)cfg->guest_mem & 0xFFF) != 0))
        return NULL; /* TLB host pointers carry flags in low bits */
    dbt_ctx *ctx = calloc(1, sizeof *ctx);
    if (!ctx) return NULL;
    ctx->cfg = *cfg;
    if (!ctx->cfg.icache_flush) ctx->cfg.icache_flush = default_icache_flush;
    ctx->state_alloc = calloc(1, DBT_STATE_PREFIX + sizeof(dbt_state) + 16);
    ctx->hash = calloc(DBT_HASH_INITIAL, sizeof *ctx->hash);
    ctx->hash_size = DBT_HASH_INITIAL;
    ctx->emit_cap_words = 8192;
    ctx->emit_buf = malloc(ctx->emit_cap_words * 4);
    ctx->icache = calloc(DBT_ICACHE_ENTRIES, sizeof *ctx->icache);
    if (cfg->system_mode) {
        ctx->sys_cb = *cfg->sys_callbacks;
        if (!ctx->sys_cb.ram_size) {
            ctx->sys_cb.ram_base = cfg->guest_base;
            ctx->sys_cb.ram_size = cfg->guest_size;
        }
        ctx->tlb = calloc(DBT_TLB_ENTRIES, sizeof *ctx->tlb);
        ctx->sys_icache = calloc(DBT_SYS_ICACHE_ENTRIES,
                                 sizeof *ctx->sys_icache);
        ctx->va_heads = calloc(32768, sizeof *ctx->va_heads);
        ctx->va_end_heads = calloc(32768, sizeof *ctx->va_end_heads);
        ctx->asid_heads = calloc(65537, sizeof *ctx->asid_heads);
        ctx->tlb_heads = malloc(65537 * sizeof *ctx->tlb_heads);
        ctx->tlb_next = malloc(DBT_TLB_ENTRIES * sizeof *ctx->tlb_next);
        ctx->tlb_prev = malloc(DBT_TLB_ENTRIES * sizeof *ctx->tlb_prev);
        ctx->tlb_slot_bucket =
            malloc(DBT_TLB_ENTRIES * sizeof *ctx->tlb_slot_bucket);
        if (ctx->tlb_heads)
            for (int i = 0; i < 65537; i++) ctx->tlb_heads[i] = -1;
        if (ctx->tlb_slot_bucket)
            for (int i = 0; i < DBT_TLB_ENTRIES; i++)
                ctx->tlb_slot_bucket[i] = -1;
        if (ctx->sys_cb.tlb_broadcast)
            ctx->defer_q = calloc(DBT_DEFER_MAX, sizeof *ctx->defer_q);
        if (!ctx->tlb || !ctx->sys_icache || !ctx->va_heads || !ctx->va_end_heads ||
            !ctx->asid_heads || !ctx->tlb_heads || !ctx->tlb_next ||
            !ctx->tlb_prev || !ctx->tlb_slot_bucket ||
            (ctx->sys_cb.tlb_broadcast && !ctx->defer_q)) {
            dbt_destroy(ctx);
            return NULL;
        }
    }
    if (!ctx->state_alloc || !ctx->hash || !ctx->emit_buf || !ctx->icache) {
        dbt_destroy(ctx);
        return NULL;
    }
    icache_preset(ctx);
    /* R4 initial mode (EL0 only: sys backedges must keep the
     * budget stub for dbt_run_sys quanta); first finite EL0 run
     * transitions + flushes icache. */
    ctx->budget_infinite = !cfg->system_mode;
    /* Align state to 16; runtime prefix lives at negative offsets. */
    uintptr_t base = (uintptr_t)ctx->state_alloc + DBT_STATE_PREFIX;
    base = (base + 15) & ~(uintptr_t)15;
    ctx->state = (dbt_state *)base;
    /* Page refcounts for SMC bitmap (skip if guest is enormous; SMC
     * handling then conservatively scans blocks). */
    uint64_t pages = (cfg->guest_size + 4095) / 4096;
    if (pages > 0 && pages <= (8ull << 20)) {
        ctx->page_refs = calloc(pages, sizeof(uint32_t));
        if (cfg->system_mode)
            ctx->pa_heads = calloc(pages, sizeof *ctx->pa_heads);
        if (ctx->page_refs) {
            ctx->n_pages = pages;
            /* Byte-per-page code bitmap for the inline sys SMC
             * check (the span covers all RAM once kernel+user code
             * is translated, so every store exited). +1 sentinel
             * byte, permanently 1. Only when the bitmap covers all
             * RAM (sys contract: guest_size == ram_size); otherwise
             * NULL and the emitter keeps the span check. */
            if (!cfg->system_mode ||
                ctx->sys_cb.ram_size <= cfg->guest_size) {
                ctx->page_code = calloc(pages + 1, 1);
                if (ctx->page_code) ctx->page_code[pages] = 1;
            }
        }
    }
    ctx->smc_lo = 0;
    ctx->smc_span = 0;
    dbt_update_smc_span(ctx);
    memset(ctx->loop_guard_demoted, 0xFF,
           sizeof ctx->loop_guard_demoted); /* pc 0 is a valid head */
    /* Indirect-cache base reachable from translated code at a fixed
     * negative offset from state (x19). */
    *(void **)((uint8_t *)ctx->state + DBT_RT_ICACHE) =
        cfg->system_mode ? (void *)ctx->sys_icache : (void *)ctx->icache;
    *rt_slot(ctx, DBT_RT_SMC_BITMAP) =
        (uint64_t)(uintptr_t)ctx->page_code; /* 0 if unavailable */
    *rt_slot(ctx, DBT_RT_DEFER_PENDING) = 0; /* no deferred bcasts */
    if (cfg->system_mode) {
        *rt_slot(ctx, DBT_RT_RAM_BASE) = ctx->sys_cb.ram_base;
        *rt_slot(ctx, DBT_RT_RAM_SIZE) = ctx->sys_cb.ram_size;
        ctx->state->sys.cpu_id = ctx->sys_cb.cpu_id;
#if defined(__aarch64__)
        if (ctx->sys_cb.host_cntvct && ctx->sys_cb.cntfrq) {
            uint64_t host_frq;
            __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(host_frq));
            ctx->cntvct_inline =
                host_frq == ctx->sys_cb.cntfrq(ctx->sys_cb.opaque);
        }
#endif
    }
    return ctx;
}

void dbt_destroy(dbt_ctx *ctx) {
    if (!ctx) return;
    if (ctx->hash) {
        for (size_t i = 0; i < ctx->hash_size; i++) {
            dbt_block *b = ctx->hash[i];
            if (b && b != TOMBSTONE) free(b);
        }
    }
    free(ctx->hash);
    free(ctx->icache);
    free(ctx->tlb);
    free(ctx->sys_icache);
    free(ctx->page_refs);
    free(ctx->page_code);
    free(ctx->pa_heads);
    free(ctx->va_heads);
    free(ctx->va_end_heads);
    free(ctx->asid_heads);
    free(ctx->tlb_heads);
    free(ctx->tlb_next);
    free(ctx->tlb_prev);
    free(ctx->tlb_slot_bucket);
    free(ctx->defer_q);
    free(ctx->emit_buf);
    free(ctx->state_alloc);
    free(ctx);
}

dbt_state *dbt_get_state(dbt_ctx *ctx) { return ctx->state; }

const dbt_config *dbt_get_config(dbt_ctx *ctx) { return &ctx->cfg; }

/* Runtime slots at negative offsets from state (see dbt_internal.h). */
static uint64_t *rt_slot(dbt_ctx *ctx, int off) {
    return (uint64_t *)((uint8_t *)ctx->state + off);
}
void dbt_update_smc_span(dbt_ctx *ctx) {
    *rt_slot(ctx, DBT_RT_SMC_LO) = ctx->smc_lo;
    *rt_slot(ctx, DBT_RT_SMC_SPAN) = ctx->smc_span;
    /* EL0 fast SMC check (build 14): absolute span END VA, so the
     * epilogue is ldur x16,[end]; sub x16,x13,x16; tbnz x16,#63
     * (3 host) even for bounds-proven stores, which previously paid
     * a fourth insn recomputing the bounds offset in x15. Stores
     * below smc_lo false-positive into the SMC exit; the dispatcher
     * checks page_refs and resumes without invalidating (correct,
     * and data below the code span is not a hot pattern). A store
     * inside the span always triggers: (addr-end) mod 2^64 has the
     * sign bit set whenever 0 < end-addr < 2^63, and the span is
     * far narrower than that. Empty span: end=guest_base, so every
     * in-window store has addr-end >= 0 and never triggers. */
    *rt_slot(ctx, DBT_RT_SMC_END) =
        ctx->cfg.system_mode ? 0
        : ctx->smc_span ? ctx->smc_lo + ctx->smc_span
                        : ctx->cfg.guest_base;
}
/* Icache fills always install the NORMAL entry (host_code),
 * never a loop version's loop_entry: an indirect arrival holds
 * canonical residency and must run the entry shuffle. Same rule
 * for PIC installs below. Only a block's own chained
 * self-backedge may target loop_entry (dbt_chain_exit). */
void dbt_icache_fill(dbt_ctx *ctx, dbt_block *b) {
    if (ctx->cfg.system_mode) {
        /* iter7b 4-way: prefer same-tag+class (refresh), then
         * empty way, else evict smallest pad (fill-sequence
         * LRU stamp). Host/class before tag, as EL0. */
        dbt_sys_icache_entry *set = &ctx->sys_icache[
            dbt_sys_icache_index(b->guest_pc) * DBT_SYS_ICACHE_WAYS];
        dbt_sys_icache_entry *e = NULL;
        for (int w = 0; w < DBT_SYS_ICACHE_WAYS && !e; w++)
            if (set[w].tag == b->guest_pc &&
                set[w].class_key == b->class_key)
                e = &set[w];
        for (int w = 0; w < DBT_SYS_ICACHE_WAYS && !e; w++)
            if (set[w].tag == 0) e = &set[w];
        if (!e) {
            e = &set[0];
            for (int w = 1; w < DBT_SYS_ICACHE_WAYS; w++)
                if (set[w].pad < e->pad) e = &set[w];
        }
        e->host_code = b->host_code;
        e->class_key = b->class_key; /* global for TTBR1 blocks */
        e->tag = b->guest_pc;
        e->pad = ctx->stats.indirect_cache_fills + 1;
        ctx->stats.indirect_cache_fills++;
        return;
    }
    /* Build 12 R4: finite-budget runs must miss every EL0 br so
     * the dispatcher counts budget there (br has no in-code
     * sequence). Suppress fills while finite. */
    if (!ctx->budget_infinite) return;
    dbt_icache_entry *e = &ctx->icache[dbt_icache_index(b->guest_pc)];
    /* Host pointer first, tag last: a (hypothetical) concurrent reader
     * in translated code then never sees a matching tag with a stale
     * host pointer. Single-threaded per ctx in v1, but free to do. */
    e->host_code = b->host_code;
    e->tag = b->guest_pc;
    ctx->stats.indirect_cache_fills++;
}
/* Drop the entry for pc if it still points at that pc's block (it may
 * have been evicted by a colliding pc, whose entry must survive). */
static void icache_clear_pc(dbt_ctx *ctx, uint64_t pc) {
    if (ctx->cfg.system_mode) {
        dbt_sys_icache_entry *set = &ctx->sys_icache[
            dbt_sys_icache_index(pc) * DBT_SYS_ICACHE_WAYS];
        for (int w = 0; w < DBT_SYS_ICACHE_WAYS; w++) {
            dbt_sys_icache_entry *e = &set[w];
            if (e->tag == pc &&
                e->host_code != (uint8_t *)&dbt_icache_empty_miss) {
                e->tag = 0;
                e->host_code = (uint8_t *)&dbt_icache_empty_miss;
                e->class_key = 0;
                e->pad = 0;
            }
        }
        return;
    }
    dbt_icache_entry *e = &ctx->icache[dbt_icache_index(pc)];
    if (e->tag == pc &&
            e->host_code != (uint8_t *)&dbt_icache_empty_miss) {
        e->tag = 0;
        e->host_code = (uint8_t *)&dbt_icache_empty_miss;
    }
}
static void smc_span_expand(dbt_ctx *ctx, uint64_t lo, uint64_t hi) {
    if (ctx->smc_span == 0) {
        ctx->smc_lo = lo;
        ctx->smc_span = hi - lo;
    } else {
        uint64_t cur_hi = ctx->smc_lo + ctx->smc_span;
        if (lo < ctx->smc_lo) ctx->smc_lo = lo;
        if (hi > cur_hi) cur_hi = hi;
        ctx->smc_span = cur_hi - ctx->smc_lo;
    }
    dbt_update_smc_span(ctx);
}
static void smc_span_recompute(dbt_ctx *ctx) {
    uint64_t lo = ~0ull, hi = 0;
    if (ctx->page_refs) {
        for (uint64_t i = 0; i < ctx->n_pages; i++) {
            if (!ctx->page_refs[i]) continue;
            /* System mode span is in RAM-offset space (PA - ram_base)
             * because translated code derives it from the host addr;
             * EL0 span is guest VA. */
            uint64_t a = ctx->cfg.system_mode
                             ? i * 4096
                             : ctx->cfg.guest_base + i * 4096;
            if (a < lo) lo = a;
            if (a + 4096 > hi) hi = a + 4096;
        }
    } else if (ctx->cfg.system_mode) {
        for (size_t i = 0; i < ctx->hash_size; i++) {
            dbt_block *b = ctx->hash[i];
            if (!b || b == TOMBSTONE) continue;
            uint64_t a = b->pa_page - ctx->sys_cb.ram_base;
            if (a < lo) lo = a;
            if (a + 4096 > hi) hi = a + 4096;
        }
    } else {
        for (size_t i = 0; i < ctx->hash_size; i++) {
            dbt_block *b = ctx->hash[i];
            if (!b || b == TOMBSTONE) continue;
            if (b->guest_pc < lo) lo = b->guest_pc;
            uint64_t dep = b->dep_end > b->guest_end ? b->dep_end
                                                     : b->guest_end;
            if (dep > hi) hi = dep;
        }
    }
    if (hi == 0) { ctx->smc_lo = 0; ctx->smc_span = 0; }
    else { ctx->smc_lo = lo; ctx->smc_span = hi - lo; }
    dbt_update_smc_span(ctx);
}

/* ---- block cache hash ---- */
static size_t hash_key(uint64_t pc, uint64_t class_key) {
    uint64_t h = (pc >> 2) ^ (class_key * 0x9E3779B97F4A7C15ull);
    h ^= h >> 16;
    h *= 0x9E3779B97F4A7C15ull;
    h ^= h >> 29;
    return (size_t)h;
}
dbt_block *dbt_lookup_class(dbt_ctx *ctx, uint64_t pc, uint64_t class_key) {
    size_t mask = ctx->hash_size - 1;
    size_t i = hash_key(pc, class_key) & mask;
    while (ctx->hash[i]) {
        if (ctx->hash[i] != TOMBSTONE && ctx->hash[i]->guest_pc == pc &&
            ctx->hash[i]->class_key == class_key)
            return ctx->hash[i];
        i = (i + 1) & mask;
    }
    return NULL;
}
dbt_block *dbt_lookup(dbt_ctx *ctx, uint64_t pc) {
    return dbt_lookup_class(ctx, pc, 0);
}
/* Any-class lookup by pc (direct-exit owner resolution in system
 * mode; returns NULL if ambiguous across classes). */
static dbt_block *lookup_any_class(dbt_ctx *ctx, uint64_t pc) {
    dbt_block *found = NULL;
    for (size_t i = 0; i < ctx->hash_size; i++) {
        dbt_block *b = ctx->hash[i];
        if (b && b != TOMBSTONE && b->guest_pc == pc) {
            if (found) return NULL;
            found = b;
        }
    }
    return found;
}
static bool hash_grow(dbt_ctx *ctx) {
    size_t nsize = ctx->hash_size * 2;
    dbt_block **nh = calloc(nsize, sizeof *nh);
    if (!nh) return false;
    for (size_t i = 0; i < ctx->hash_size; i++) {
        dbt_block *b = ctx->hash[i];
        if (!b || b == TOMBSTONE) continue;
        size_t j = hash_key(b->guest_pc, b->class_key) & (nsize - 1);
        while (nh[j]) j = (j + 1) & (nsize - 1);
        nh[j] = b;
    }
    free(ctx->hash);
    ctx->hash = nh;
    ctx->hash_size = nsize;
    ctx->hash_used = ctx->hash_count;
    return true;
}
static bool hash_insert(dbt_ctx *ctx, dbt_block *b) {
    if ((ctx->hash_used + 1) * 10 > ctx->hash_size * 7) {
        if (!hash_grow(ctx)) return false;
    }
    size_t mask = ctx->hash_size - 1;
    size_t i = hash_key(b->guest_pc, b->class_key) & mask;
    size_t first_tomb = (size_t)-1;
    while (ctx->hash[i]) {
        if (ctx->hash[i] == TOMBSTONE && first_tomb == (size_t)-1)
            first_tomb = i;
        i = (i + 1) & mask;
    }
    if (first_tomb != (size_t)-1) i = first_tomb;
    else ctx->hash_used++;
    ctx->hash[i] = b;
    ctx->hash_count++;
    return true;
}
static void hash_remove(dbt_ctx *ctx, dbt_block *b) {
    size_t mask = ctx->hash_size - 1;
    size_t i = hash_key(b->guest_pc, b->class_key) & mask;
    while (ctx->hash[i]) {
        if (ctx->hash[i] == b) {
            ctx->hash[i] = TOMBSTONE;
            ctx->hash_count--;
            return;
        }
        i = (i + 1) & mask;
    }
}

/* ---- chaining ---- */
void dbt_unchain_exit(dbt_ctx *ctx, dbt_exit *x) {
    if (!x->target) return;
    code_writable(ctx, true);
    if (x->patched == x->direct_site && x->direct_site)
        *(uint32_t *)code_write_ptr(ctx, x->direct_site) = x->direct_orig;
    else
        *(uint32_t *)code_write_ptr(ctx, x->patch_site) = x->orig_word;
    code_flush_range(ctx, x->patched ? x->patched : x->patch_site, 4);
    if (x->is_pic && x->owner) {
        /* PIC unpatch (one slot): branch back to miss first (above),
         * then tag literal 0 = unarmed. pic_target_pc[slot] is
         * retained so the slot rearms for the same pc on the next
         * miss (SMC refill); the other slot is untouched. Demotion
         * re-sets state after unchaining both slots. */
        dbt_block *o = x->owner;
        int slot = (x == &o->pic_exit[1]) ? 1 : 0;
        *(uint64_t *)code_write_ptr(ctx, o->pic_lit_site[slot]) = 0;
        code_flush_range(ctx, o->pic_lit_site[slot], 8);
        if (!o->pic_exit[0].target && !o->pic_exit[1].target &&
            o->pic_state != 2)
            o->pic_state = 0;
        ctx->stats.pic_unpatches++;
    }
    code_writable(ctx, false);
    x->patched = NULL;
    if (x->prev_in) x->prev_in->next_in = x->next_in;
    else x->target->incoming = x->next_in;
    if (x->next_in) x->next_in->prev_in = x->prev_in;
    x->next_in = x->prev_in = NULL;
    x->target = NULL;
}
bool dbt_chain_exit(dbt_ctx *ctx, dbt_exit *x, dbt_block *target) {
    if (x->no_chain) return false; /* IRQ-unmask: dispatcher must run */
    if (x->target == target) return true;
    if (x->target) dbt_unchain_exit(ctx, x);
    /* Loop-version split entry: patch to loop_entry iff this exit
     * is the target block's own self-loop backedge (owner ==
     * target, marked loop_backedge at emission). A backedge from
     * any other block to this head arrives with canonical
     * residency and must take the normal entry shuffle, or
     * remapped regs would hold garbage. set_budget_mode
     * re-patches through this same resolution, so finite/infinite
     * transitions preserve the loop_entry target on both the
     * direct body branch and the budget stub word. */
    uint8_t *entry = (x->loop_backedge && x->owner == target &&
                      target->loop_entry)
                         ? target->loop_entry
                         : target->host_code;
    /* Prefer patching the body branch directly to the target (saves
     * the stub hop); fall back to the stub nop->b when the target is
     * out of the conditional branch's range (code cache > 1 MiB). */
    uint32_t *site = x->patch_site;
    uint32_t word = 0;
    bool direct = false;
    /* Backedge direct patch skips the budget stub: only sound when
     * the current run's budget is infinite. Finite runs patch the
     * stub word so the budget check executes every iteration. */
    if (x->direct_site && (!x->backedge || ctx->budget_infinite)) {
        int64_t off = (int64_t)(entry -
                                (uint8_t *)x->direct_site) / 4;
        uint32_t orig = x->direct_orig;
        switch (x->patch_kind) {
        case 1: /* b, imm26 */
            if (off >= -(1 << 25) && off < (1 << 25)) {
                word = (orig & 0xFC000000u) | ((uint32_t)off & 0x3FFFFFFu);
                direct = true;
            }
            break;
        case 2: /* b.cond, imm19 */
        case 3: /* cbz/cbnz, imm19 */
            if (off >= -(1 << 18) && off < (1 << 18)) {
                word = (orig & ~0x00FFFFE0u) |
                       (((uint32_t)off & 0x7FFFFu) << 5);
                direct = true;
            }
            break;
        case 4: /* tbz/tbnz, imm14 */
            if (off >= -(1 << 13) && off < (1 << 13)) {
                word = (orig & ~0x0007FFE0u) |
                       (((uint32_t)off & 0x3FFFu) << 5);
                direct = true;
            }
            break;
        }
        if (direct) site = x->direct_site;
    }
    if (!direct) {
        int64_t off = (int64_t)(entry -
                                (uint8_t *)x->patch_site) / 4;
        if (off < -(1 << 25) || off >= (1 << 25)) return false;
        word = 0x14000000u | ((uint32_t)off & 0x3FFFFFFu);
    }
    code_writable(ctx, true);
    *(uint32_t *)code_write_ptr(ctx, site) = word;
    code_flush_range(ctx, site, 4);
    code_writable(ctx, false);
    x->patched = site;
    x->target = target;
    x->next_in = target->incoming;
    x->prev_in = NULL;
    if (target->incoming) target->incoming->prev_in = x;
    target->incoming = x;
    ctx->stats.chain_patches++;
    return true;
}

/* ---- bimorphic PIC (EL0 ret/blr; sys br/blr/ret, high-VA only) ---- */
/* Install owner slot -> tb. Tag literal first, then patch branch;
 * intermediate state misses safely. Range fail demotes. */
static bool pic_install(dbt_ctx *ctx, dbt_block *owner, int slot,
                        dbt_block *tb, uint64_t target_pc) {
    /* PIC target is tb->host_code (normal entry), never
     * loop_entry: a ret/blr arrival is canonical residency. */
    dbt_exit *x = &owner->pic_exit[slot];
    int64_t off = (int64_t)((uint8_t *)tb->host_code -
                            (uint8_t *)x->patch_site) / 4;
    if (off < -(1 << 25) || off >= (1 << 25)) return false;
    code_writable(ctx, true);
    *(uint64_t *)code_write_ptr(ctx, owner->pic_lit_site[slot]) =
        target_pc;
    code_flush_range(ctx, owner->pic_lit_site[slot], 8);
    *(uint32_t *)code_write_ptr(ctx, x->patch_site) =
        0x14000000u | ((uint32_t)off & 0x3FFFFFFu);
    code_flush_range(ctx, x->patch_site, 4);
    code_writable(ctx, false);
    x->patched = x->patch_site;
    x->target = tb;
    x->next_in = tb->incoming;
    x->prev_in = NULL;
    if (tb->incoming) tb->incoming->prev_in = x;
    tb->incoming = x;
    owner->pic_state = 1;
    owner->pic_target_pc[slot] = target_pc;
    owner->pic_sightings = owner->pic_streak = 0;
    owner->pic_streak_pc = 0;
    ctx->stats.pic_installs++;
    return true;
}
/* Demote: repoint budget branches at the icache stub, drop PIC.
 * Permanent for this block lifetime; SMC/reopt retranslates fresh. */
static void pic_demote(dbt_ctx *ctx, dbt_block *owner) {
    for (int s = 0; s < 2; s++)
        if (owner->pic_exit[s].target)
            dbt_unchain_exit(ctx, &owner->pic_exit[s]);
    code_writable(ctx, true);
    uint32_t *sites[2] = { owner->pic_budget_cbz,
                           owner->pic_budget_cbnz };
    for (int i = 0; i < 2; i++) {
        int64_t off = (int64_t)((uint8_t *)owner->pic_icache_site -
                                (uint8_t *)sites[i]) / 4;
        uint32_t w = *(uint32_t *)code_write_ptr(ctx, sites[i]);
        w = (w & ~0x00FFFFE0u) | (((uint32_t)off & 0x7FFFFu) << 5);
        *(uint32_t *)code_write_ptr(ctx, sites[i]) = w;
        code_flush_range(ctx, sites[i], 4);
    }
    code_writable(ctx, false);
    owner->pic_state = 2;
    ctx->stats.pic_demotions++;
}

/* Bimorphic policy on a PIC miss with a resolved target block.
 * Slot 0 = first-seen (dominant) target, slot 1 = second distinct.
 * A third distinct target is a sighting: the same third target 8
 * misses in a row replaces slot 1 (slot 0 is never evicted by
 * sightings); 16 replacements or 256 sightings demotes to the
 * icache path. (Build 7 monomorphic streak counted only misses --
 * hits are invisible and cannot reset it -- so any two-caller ret
 * site ping-ponged every 8 misses and demoted: qsort_rec demoted
 * at ret 242 of 112688 on device. Bimorphic slots hit both
 * callers; the rare top-level return is a sighting.)
 * Sys mode: caller arms only high-VA targets (see dbt_emit.c). */
static void pic_on_miss(dbt_ctx *ctx, dbt_block *owner, dbt_block *tb,
                        uint64_t target) {
    ctx->stats.pic_misses++;
    if (owner->pic_state == 2) return; /* demoted: icache only */
    int slot = -1;
    for (int i = 0; i < 2; i++)
        if (owner->pic_target_pc[i] == target &&
            !owner->pic_exit[i].target)
            slot = i; /* rearm after SMC unpatch */
    if (slot < 0)
        for (int i = 0; i < 2; i++)
            if (owner->pic_target_pc[i] == 0) { slot = i; break; }
    if (slot >= 0) {
        if (!pic_install(ctx, owner, slot, tb, target))
            pic_demote(ctx, owner);
        return;
    }
    /* Third distinct target: sighting. */
    owner->pic_sightings++;
    if (target == owner->pic_streak_pc)
        owner->pic_streak++;
    else {
        owner->pic_streak_pc = target;
        owner->pic_streak = 1;
    }
    if (owner->pic_streak >= 8) {
        unsigned repl = owner->pic_replacements + 1;
        dbt_unchain_exit(ctx, &owner->pic_exit[1]);
        owner->pic_target_pc[1] = 0;
        owner->pic_replacements = repl;
        if (repl >= 16 || !pic_install(ctx, owner, 1, tb, target))
            pic_demote(ctx, owner);
        else
            ctx->stats.pic_replacements++;
    } else if (owner->pic_sightings >= 256) {
        pic_demote(ctx, owner);
    }
}

/* Switch EL0 budget mode. On transition, every chained backedge
 * exit is re-patched: direct body branch (infinite, stub skipped)
 * <-> stub word (finite, budget check runs). Unchained exits pick
 * the right site when the dispatcher chains them. Re-chaining
 * goes through dbt_chain_exit, whose owner==target rule
 * re-resolves a loop version's loop_entry on both sites, so the
 * split-entry target survives budget-mode transitions. */
static void set_budget_mode(dbt_ctx *ctx, bool infinite) {
    if (ctx->budget_infinite == infinite) return;
    ctx->budget_infinite = infinite;
    if (!infinite && !ctx->cfg.system_mode) {
        /* R4: flush EL0 icache so finite brs always miss and get
         * counted in the dispatcher. */
        for (int i = 0; i < DBT_ICACHE_ENTRIES; i++) {
            ctx->icache[i].tag = 0;
            ctx->icache[i].host_code =
                (uint8_t *)&dbt_icache_empty_miss;
        }
    }
    for (size_t i = 0; i < ctx->hash_size; i++) {
        dbt_block *b = ctx->hash[i];
        if (!b || b == TOMBSTONE) continue;
        for (int j = 0; j < b->n_exits; j++) {
            dbt_exit *x = &b->exits[j];
            if (!x->valid || !x->backedge || !x->target ||
                !x->direct_site)
                continue;
            bool is_direct = x->patched == x->direct_site;
            if (is_direct == infinite) continue;
            dbt_block *t = x->target;
            dbt_unchain_exit(ctx, x);
            dbt_chain_exit(ctx, x, t);
        }
    }
}

/* ---- block lifecycle ---- */
static void pages_add(dbt_ctx *ctx, dbt_block *b, int delta) {
    if (!ctx->page_refs) return;
    if (ctx->cfg.system_mode) {
        if (b->pa_page < ctx->sys_cb.ram_base) return;
        uint64_t p = (b->pa_page - ctx->sys_cb.ram_base) / 4096;
        if (p < ctx->n_pages) {
            ctx->page_refs[p] += delta;
            if (ctx->page_code)
                ctx->page_code[p] = ctx->page_refs[p] != 0;
        }
        return;
    }
    uint64_t first = (b->guest_pc - ctx->cfg.guest_base) / 4096;
    uint64_t dep = b->dep_end > b->guest_end ? b->dep_end
                                             : b->guest_end;
    uint64_t last = (dep - 1 - ctx->cfg.guest_base) / 4096;
    for (uint64_t p = first; p <= last && p < ctx->n_pages; p++) {
        ctx->page_refs[p] += delta;
        if (ctx->page_code)
            ctx->page_code[p] = ctx->page_refs[p] != 0;
    }
}

/* ---- Arch iter6 invalidation lists ---- */
static size_t va_bucket(uint64_t va) {
    return (size_t)(((va >> 12) ^ (va >> 28)) & 32767);
}
static unsigned asid_bucket(uint64_t class_key) {
    uint64_t a = class_key >> 1;
    return a > 65536 ? 65536 : (unsigned)a;
}
#define LIST_LINK(head, b, next, prev)                                     \
    do {                                                                   \
        (b)->next = (head);                                                \
        (b)->prev = NULL;                                                  \
        if (head) (head)->prev = (b);                                      \
        (head) = (b);                                                      \
    } while (0)
#define LIST_UNLINK(head, b, next, prev)                                   \
    do {                                                                   \
        if ((b)->prev) (b)->prev->next = (b)->next;                        \
        else if ((head) == (b)) (head) = (b)->next;                        \
        if ((b)->next) (b)->next->prev = (b)->prev;                        \
        (b)->next = (b)->prev = NULL;                                      \
    } while (0)
static void inv_lists_link(dbt_ctx *ctx, dbt_block *b) {
    if (!ctx->cfg.system_mode) return;
    if (ctx->pa_heads && b->pa_page >= ctx->sys_cb.ram_base) {
        uint64_t pg = (b->pa_page - ctx->sys_cb.ram_base) / 4096;
        if (pg < ctx->n_pages)
            LIST_LINK(ctx->pa_heads[pg], b, pa_next, pa_prev);
    }
    if (ctx->va_heads) {
        LIST_LINK(ctx->va_heads[va_bucket(b->guest_pc)], b,
                  va_next, va_prev);
        if (((b->guest_end - 1) & ~0xFFFull) !=
            (b->guest_pc & ~0xFFFull))
            LIST_LINK(ctx->va_end_heads[va_bucket(b->guest_end - 1)], b,
                      va_end_next, va_end_prev);
    }
    if (ctx->asid_heads)
        LIST_LINK(ctx->asid_heads[asid_bucket(b->class_key)], b,
                  asid_next, asid_prev);
}
static void inv_lists_unlink(dbt_ctx *ctx, dbt_block *b) {
    if (!ctx->cfg.system_mode) return;
    if (ctx->pa_heads && b->pa_page >= ctx->sys_cb.ram_base) {
        uint64_t pg = (b->pa_page - ctx->sys_cb.ram_base) / 4096;
        if (pg < ctx->n_pages)
            LIST_UNLINK(ctx->pa_heads[pg], b, pa_next, pa_prev);
    }
    if (ctx->va_heads) {
        LIST_UNLINK(ctx->va_heads[va_bucket(b->guest_pc)], b,
                    va_next, va_prev);
        if (((b->guest_end - 1) & ~0xFFFull) !=
            (b->guest_pc & ~0xFFFull))
            LIST_UNLINK(ctx->va_end_heads[va_bucket(b->guest_end - 1)], b,
                        va_end_next, va_end_prev);
    }
    if (ctx->asid_heads)
        LIST_UNLINK(ctx->asid_heads[asid_bucket(b->class_key)], b,
                    asid_next, asid_prev);
}
/* TLB per-ASID slot lists (iter6). Bucket = ASID of class_key, or
 * 65536 for PF_GLOBAL entries (TLBI ASIDE1 must not flush those). */
static void tlb_slot_unlink(dbt_ctx *ctx, size_t i) {
    int32_t bk = ctx->tlb_slot_bucket[i];
    if (bk < 0) return;
    int32_t n = ctx->tlb_next[i], pr = ctx->tlb_prev[i];
    if (pr >= 0) ctx->tlb_next[pr] = n;
    else ctx->tlb_heads[bk] = n;
    if (n >= 0) ctx->tlb_prev[n] = pr;
    ctx->tlb_slot_bucket[i] = -1;
}
static void tlb_slot_link(dbt_ctx *ctx, size_t i, unsigned bucket) {
    tlb_slot_unlink(ctx, i);
    ctx->tlb_prev[i] = -1;
    ctx->tlb_next[i] = ctx->tlb_heads[bucket];
    if (ctx->tlb_heads[bucket] >= 0)
        ctx->tlb_prev[ctx->tlb_heads[bucket]] = (int32_t)i;
    ctx->tlb_heads[bucket] = (int32_t)i;
    ctx->tlb_slot_bucket[i] = (int32_t)bucket;
}
static void tlb_clear_all(dbt_ctx *ctx) {
    memset(ctx->tlb, 0, DBT_TLB_ENTRIES * sizeof *ctx->tlb);
    if (ctx->tlb_heads) {
        for (int i = 0; i < 65537; i++) ctx->tlb_heads[i] = -1;
        for (int i = 0; i < DBT_TLB_ENTRIES; i++)
            ctx->tlb_slot_bucket[i] = -1;
    }
}
void dbt_block_free(dbt_ctx *ctx, dbt_block *b) {
    /* Unchain everyone patched to us, our own outgoing patches, and
     * the indirect-cache entry for our pc: after SMC invalidation no
     * translated code may reach this block by any path. Entries for
     * other pcs stay valid (their host code is untouched). */
    icache_clear_pc(ctx, b->guest_pc);
    while (b->incoming) dbt_unchain_exit(ctx, b->incoming);
    for (int i = 0; i < b->n_exits; i++)
        if (b->exits[i].valid) dbt_unchain_exit(ctx, &b->exits[i]);
    for (int s = 0; s < 2; s++)
        if (b->pic_exit[s].valid) dbt_unchain_exit(ctx, &b->pic_exit[s]);
    hash_remove(ctx, b);
    inv_lists_unlink(ctx, b);
    pages_add(ctx, b, -1);
    ctx->stats.host_insns_live -= b->host_size / 4;
    ctx->stats.guest_insns_live -= (b->guest_end - b->guest_pc) / 4;
    ctx->stats.invalidations++;
    free(b);
}

/* Build 19 loop-proof demotion set (see dbt_internal.h). */
static bool loop_guard_demoted_contains(dbt_ctx *ctx, uint64_t pc) {
    for (int i = 0; i < 64; i++)
        if (ctx->loop_guard_demoted[i] == pc) return true;
    return false;
}
static void loop_guard_demote(dbt_ctx *ctx, uint64_t pc) {
    if (loop_guard_demoted_contains(ctx, pc)) return;
    ctx->loop_guard_demoted[ctx->loop_guard_demoted_next] = pc;
    ctx->loop_guard_demoted_next =
        (ctx->loop_guard_demoted_next + 1) & 63;
}

void dbt_flush_all(dbt_ctx *ctx) {
    /* Deliberately does not touch the deferred-broadcast queue:
     * flush_all runs inside peer-apply (INV_ALL) and code-cache
     * recycling, where broadcasting would re-enter the rendezvous;
     * queued entries stay valid for the next DSB/return flush.
     * dbt_sys_reset flushes the queue before calling this. */
    for (size_t i = 0; i < ctx->hash_size; i++) {
        dbt_block *b = ctx->hash[i];
        if (b && b != TOMBSTONE) free(b);
        ctx->hash[i] = NULL;
    }
    ctx->hash_count = 0;
    ctx->hash_used = 0;
    ctx->code_used = 0;
    /* Bump pointer resets: every cached host pointer is stale. */
    icache_preset(ctx);
    if (ctx->tlb) tlb_clear_all(ctx);
    if (ctx->pa_heads)
        memset(ctx->pa_heads, 0, ctx->n_pages * sizeof *ctx->pa_heads);
    if (ctx->va_heads)
        memset(ctx->va_heads, 0, 32768 * sizeof *ctx->va_heads);
    if (ctx->va_end_heads)
        memset(ctx->va_end_heads, 0, 32768 * sizeof *ctx->va_end_heads);
    if (ctx->asid_heads)
        memset(ctx->asid_heads, 0, 65537 * sizeof *ctx->asid_heads);
    if (ctx->page_refs)
        memset(ctx->page_refs, 0, ctx->n_pages * sizeof(uint32_t));
    if (ctx->page_code) /* keep the [n_pages] sentinel */
        memset(ctx->page_code, 0, ctx->n_pages);
    ctx->smc_lo = 0;
    ctx->smc_span = 0;
    dbt_update_smc_span(ctx);
    memset(ctx->loop_guard_demoted, 0xFF,
           sizeof ctx->loop_guard_demoted);
    ctx->loop_guard_demoted_next = 0;
    ctx->stats.host_insns_live = 0;
    ctx->stats.guest_insns_live = 0;
    ctx->generation++;
    ctx->stats.code_cache_flushes++;
}

/* defer_bcast: guest SMC store (queue peer SMC_PA per touched
 * page, coalesced, flushed at the guest DSB) vs host API call
 * (immediate broadcast, exact addr/len as before lane B). */
static void invalidate_range_internal(dbt_ctx *ctx, uint64_t guest_addr,
                                      uint64_t len, bool defer_bcast) {
    if (len == 0) return;
    /* Phase 5: a store to code on this vCPU must invalidate peer
     * vCPUs' blocks for that PA page too (unless we are applying
     * a peer's request right now, which must not re-broadcast). */
    if (ctx->cfg.system_mode && !ctx->applying_pending &&
        ctx->sys_cb.tlb_broadcast) {
        if (defer_bcast) {
            uint64_t first = guest_addr & ~0xFFFull;
            uint64_t last = (guest_addr + len - 1) & ~0xFFFull;
            for (uint64_t pg = first;; pg += 4096) {
                defer_broadcast(ctx, DBT_SYS_INV_SMC_PA, pg, 4096);
                if (pg == last) break;
            }
        } else {
            send_broadcast(ctx, DBT_SYS_INV_SMC_PA, guest_addr, len);
        }
    }
    uint64_t end = guest_addr + len;
    bool any = false;
    if (ctx->cfg.system_mode && ctx->pa_heads &&
        guest_addr >= ctx->sys_cb.ram_base &&
        end - ctx->sys_cb.ram_base <= ctx->sys_cb.ram_size &&
        len <= 16ull * 4096) {
        /* Iter6: walk only the touched PA pages' block lists.
         * Exact: sys hit test is pa_page overlap, one page/block. */
        uint64_t first = (guest_addr - ctx->sys_cb.ram_base) / 4096;
        uint64_t last = (end - 1 - ctx->sys_cb.ram_base) / 4096;
        for (uint64_t pg = first; pg <= last && pg < ctx->n_pages;
             pg++) {
            dbt_block *b = ctx->pa_heads[pg];
            while (b) {
                dbt_block *next = b->pa_next;
                if (b->pa_page < end &&
                    guest_addr < b->pa_page + 4096) {
                    dbt_block_free(ctx, b);
                    any = true;
                    ctx->stats.sys_inv_blocks_freed++;
                }
                b = next;
            }
        }
        if (any) smc_span_recompute(ctx);
        return;
    }
    for (size_t i = 0; i < ctx->hash_size; i++) {
        dbt_block *b = ctx->hash[i];
        if (!b || b == TOMBSTONE) continue;
        /* System mode: range is physical (SMC by PA page, any VA
         * alias / ASID). EL0: guest VA range. */
        bool hit = ctx->cfg.system_mode
                       ? (b->pa_page < end &&
                          guest_addr < b->pa_page + 4096)
                       : (b->guest_pc < end &&
                          guest_addr < (b->dep_end > b->guest_end
                                            ? b->dep_end
                                            : b->guest_end));
        if (hit) {
            dbt_block_free(ctx, b);
            any = true;
        }
    }
    if (any) smc_span_recompute(ctx);
}

void dbt_invalidate_range(dbt_ctx *ctx, uint64_t guest_addr, uint64_t len) {
    invalidate_range_internal(ctx, guest_addr, len, false);
}

/* Translate + install a block at pc. NULL + *trap on failure.
 * System mode: caller set ctx->emit_host_ptr/emit_el and passes the
 * block class + PA page; SMC span is RAM-offset space. */
static dbt_block *translate_common(dbt_ctx *ctx, uint64_t pc,
                                   uint64_t class_key, uint64_t pa_page,
                                   dbt_trap_kind *trap) {
    bool sys = ctx->cfg.system_mode;
    uint64_t span_lo = sys ? pa_page - ctx->sys_cb.ram_base
                           : pc & ~0xFFFull;
    /* Expand SMC span before emission so stores in this very block to
     * its own pages are caught. Span is conservative (never shrinks
     * except on invalidate/flush recompute). */
    smc_span_expand(ctx, span_lo, span_lo + 4096);
    /* Build 19: a demoted pc retranslates without loop proofs.
     * The flag stays set across the flush re-emit below even
     * though flush clears the demoted set. */
    ctx->emit_suppress_loop_proof =
        !sys && loop_guard_demoted_contains(ctx, pc);
    dbt_emit_result res;
    uint64_t t0 = ctx->cfg.now_ns ? ctx->cfg.now_ns(ctx->cfg.now_opaque) : 0;
    dbt_emit_block(ctx, pc, &res);
    if (ctx->cfg.now_ns)
        ctx->stats.translate_ns +=
            ctx->cfg.now_ns(ctx->cfg.now_opaque) - t0;
    ctx->stats.translate_calls++;
    size_t host_size = res.host_words * 4;
    size_t aligned = (ctx->code_used + 15) & ~(size_t)15;
    if (aligned + host_size > ctx->cfg.code_cache_size) {
        dbt_flush_all(ctx);
        aligned = 0;
        if (host_size > ctx->cfg.code_cache_size) {
            *trap = DBT_TRAP_UNIMPLEMENTED; /* code cache too small */
            return NULL;
        }
        /* Re-emit after flush: exit stub literals are position
         * independent, but SMC span was reset by the flush. */
        smc_span_expand(ctx, span_lo, span_lo + 4096);
        t0 = ctx->cfg.now_ns ? ctx->cfg.now_ns(ctx->cfg.now_opaque) : 0;
        dbt_emit_block(ctx, pc, &res);
        if (ctx->cfg.now_ns)
            ctx->stats.translate_ns +=
                ctx->cfg.now_ns(ctx->cfg.now_opaque) - t0;
        ctx->stats.translate_calls++;
        host_size = res.host_words * 4;
    }
    dbt_block *b = calloc(1, sizeof *b);
    if (!b) { *trap = DBT_TRAP_UNIMPLEMENTED; return NULL; }
    b->guest_pc = pc;
    b->opt_level = ctx->emit_opt_level ? ctx->emit_opt_level : 1;
    b->guest_end = res.guest_end;
    b->dep_end = res.dep_end;
    b->class_key = class_key;
    b->pa_page = pa_page;
    b->host_code = ctx->cfg.code_cache + aligned;
    b->host_size = host_size;
    b->loop_entry = res.loop_entry_off >= 0
                        ? b->host_code + res.loop_entry_off * 4
                        : NULL;
    b->loop_remaps = res.loop_remaps;
    b->loop_proofs = res.loop_proofs;
    b->loop_state = res.loop_entry_off >= 0 ? 1
                    : res.loop_rejected   ? 2
                                          : 0;
    code_writable(ctx, true);
    memcpy(code_write_ptr(ctx, b->host_code), ctx->emit_buf, host_size);
    code_flush_range(ctx, b->host_code, host_size);
    code_writable(ctx, false);
    ctx->code_used = aligned + host_size;
    b->n_exits = res.n_exits;
    for (int i = 0; i < res.n_exits; i++) {
        b->exits[i].valid = true;
        b->exits[i].owner = b;
        b->exits[i].target_pc = res.exits[i].target;
        b->exits[i].patch_site =
            (uint32_t *)(b->host_code + res.exits[i].patch_word_off * 4);
        b->exits[i].orig_word = *b->exits[i].patch_site;
        b->exits[i].patch_kind = res.exits[i].patch_kind;
        b->exits[i].no_chain = res.exits[i].no_chain;
        b->exits[i].backedge = res.exits[i].backedge;
        b->exits[i].loop_backedge = res.exits[i].loop_backedge;
        if (res.exits[i].direct_word_off >= 0) {
            b->exits[i].direct_site = (uint32_t *)(
                b->host_code + res.exits[i].direct_word_off * 4);
            b->exits[i].direct_orig = *b->exits[i].direct_site;
        }
    }
    if (res.pic_lit_off[0] >= 0) {
        for (int s = 0; s < 2; s++) {
            b->pic_exit[s].valid = true;
            b->pic_exit[s].is_pic = true;
            b->pic_exit[s].owner = b;
            b->pic_exit[s].patch_site =
                (uint32_t *)(b->host_code + res.pic_branch_off[s] * 4);
            b->pic_exit[s].orig_word = *b->pic_exit[s].patch_site;
            b->pic_exit[s].patch_kind = 1;
            b->pic_lit_site[s] =
                (uint32_t *)(b->host_code + res.pic_lit_off[s] * 4);
        }
        b->pic_budget_cbz =
            (uint32_t *)(b->host_code + res.pic_budget_cbz_off * 4);
        b->pic_budget_cbnz =
            (uint32_t *)(b->host_code + res.pic_budget_cbnz_off * 4);
        b->pic_icache_site =
            (uint32_t *)(b->host_code + res.pic_icache_off * 4);
        b->pic_branch_pc = res.pic_branch_pc;
        b->pic_state = 0;
        ctx->stats.pic_sites_emitted++;
    }
    if (!hash_insert(ctx, b)) {
        free(b);
        *trap = DBT_TRAP_UNIMPLEMENTED;
        return NULL;
    }
    pages_add(ctx, b, +1);
    inv_lists_link(ctx, b);
    {
        uint64_t dep = res.dep_end > res.guest_end ? res.dep_end
                                                   : res.guest_end;
        smc_span_expand(ctx, span_lo,
                        sys ? span_lo + 4096
                            : (dep + 4095) & ~0xFFFull);
    }
    ctx->stats.blocks_translated++;
    ctx->stats.guest_insns_translated += res.guest_insns;
    ctx->stats.host_insns_emitted += res.host_words;
    ctx->stats.host_insns_live += res.host_words;
    ctx->stats.guest_insns_live += res.guest_insns;
    ctx->stats.mem_checks_emitted += res.stat_mem_checks;
    ctx->stats.mem_proven_emitted += res.stat_mem_proven;
    ctx->stats.smc_checks_emitted += res.stat_smc_checks;
    ctx->stats.spill_loads_emitted += res.stat_spill_loads;
    ctx->stats.spill_stores_emitted += res.stat_spill_stores;
    ctx->stats.idiom_blocks += res.stat_idiom;
    ctx->stats.leaf_blocks += res.stat_leaf;
    if (res.loop_entry_off >= 0) ctx->stats.loop_versions++;
    ctx->stats.loop_remaps += (uint64_t)res.loop_remaps;
    if (res.loop_rejected) ctx->stats.loop_rejected++;
    ctx->stats.loop_shuffle_insns += res.stat_loop_shuffle;
    ctx->stats.loop_proof_bases += (uint64_t)res.loop_proofs;
    ctx->stats.loop_guard_insns += res.stat_loop_guard;
    /* Make the block reachable by indirect branches immediately;
     * collision eviction is repaired by the dispatcher on miss. */
    dbt_icache_fill(ctx, b);
    return b;
}

dbt_block *dbt_translate_block(dbt_ctx *ctx, uint64_t pc,
                               dbt_trap_kind *trap) {
    if ((pc & 3) || !dbt_guest_range_ok(ctx, pc, 4)) {
        ctx->state->fault_addr = pc;
        *trap = DBT_TRAP_MEM_FAULT;
        return NULL;
    }
    return translate_common(ctx, pc, 0, pc & ~0xFFFull, trap);
}

static dbt_trap_kind dbt_run_sys(dbt_ctx *ctx, uint64_t budget_backedges);

dbt_trap_kind dbt_run(dbt_ctx *ctx, uint64_t budget_backedges) {
    if (ctx->cfg.system_mode) return dbt_run_sys(ctx, budget_backedges);
    dbt_state *st = ctx->state;
    /* state.budget holds remaining+1; 0 = infinite. The +1 lets the
     * in-code back-edge check exit exactly when the budget is spent
     * while 0 remains the infinite sentinel. */
    st->budget = budget_backedges == 0 ? 0
                 : budget_backedges == ~0ull ? 0
                 : budget_backedges + 1;
    set_budget_mode(ctx, budget_backedges == 0 ||
                             budget_backedges == ~0ull);
    for (;;) {
        uint64_t pc = st->pc;
        dbt_block *b = dbt_lookup(ctx, pc);
        if (!b) {
            dbt_trap_kind trap;
            b = dbt_translate_block(ctx, pc, &trap);
            if (!b) {
                st->pc = pc;
                st->trap_kind = trap;
                if (trap == DBT_TRAP_MEM_FAULT)
                    st->trap_insn = 0;
                ctx->stats.traps++;
                return trap;
            }
        }
        uint64_t gen = ctx->generation;
        ctx->stats.dispatcher_entries++;
        b->entries++;
        /* EL0 register contract: x20 = host-guest delta (host addr =
         * guest addr + x20, one add), x21 = conservative bounds
         * limit guest_size-64 when the interpreter slow path is
         * linked (accesses in the last 64B exit precisely), else
         * exact guest_size for the exact check sequence. */
        uint64_t delta = (uint64_t)(uintptr_t)ctx->cfg.guest_mem -
                         ctx->cfg.guest_base;
        uint64_t limit = dbt_interp_step && ctx->cfg.guest_size > 64
                             ? ctx->cfg.guest_size - 64
                             : ctx->cfg.guest_size;
        int kind = dbt_enter(st, (uint8_t *)(uintptr_t)delta, limit,
                             ctx->cfg.guest_base, b->host_code);
        /* State is synced by the exit trampoline. exit_pc holds the
         * next/faulting guest pc; trap_kind the internal/real kind. */
        if (kind == DBT_KIND_DIRECT) {
            uint64_t target = st->exit_pc;
            int xi = (int)st->trap_insn;
            /* fault_addr = guest pc of the block that OWNS this exit
             * stub. Chained execution routinely exits through a stub
             * belonging to a different block than the one the
             * dispatcher entered (b); patching b->exits[xi] was the
             * sieve bug (1.7M dispatcher entries: the b.hi exit of
             * the prime block never chained because the entry block's
             * exit 0 targeted elsewhere). Look the owner up. */
            uint64_t owner_pc = st->fault_addr;
            st->pc = target;
            /* Translate target (may flush: then owner is stale, skip
             * patch) and patch the owner's exit for direct chaining
             * next time. */
            dbt_block *tb = dbt_lookup(ctx, target);
            if (!tb && (target & 3) == 0 &&
                dbt_guest_range_ok(ctx, target, 4)) {
                dbt_trap_kind trap;
                tb = dbt_translate_block(ctx, target, &trap);
                (void)trap; /* failure surfaces on next dispatch */
            }
            if (tb && ctx->generation == gen) {
                dbt_block *owner = dbt_lookup(ctx, owner_pc);
                if (owner && xi >= 0 && xi < owner->n_exits &&
                    owner->exits[xi].target_pc == target) {
                    /* Tier-2 adaptive re-optimization: a backedge
                     * exit being chained proves the target is a hot
                     * loop head (all future iterations run chained).
                     * Retranslate it once at opt_level 2 (quad
                     * combining, 128B proof windows); cost measured
                     * in stats.reopt_ns / reopt_blocks. SMC
                     * invalidation drops it back to baseline. */
                    if (owner->exits[xi].backedge && tb->opt_level < 2) {
                        uint64_t r0 = ctx->cfg.now_ns
                            ? ctx->cfg.now_ns(ctx->cfg.now_opaque) : 0;
                        dbt_block_free(ctx, tb);
                        ctx->emit_opt_level = 2;
                        dbt_trap_kind rtrap;
                        tb = dbt_translate_block(ctx, target, &rtrap);
                        ctx->emit_opt_level = 1;
                        if (ctx->cfg.now_ns)
                            ctx->stats.reopt_ns +=
                                ctx->cfg.now_ns(ctx->cfg.now_opaque) - r0;
                        ctx->stats.reopt_blocks++;
                        if (!tb || ctx->generation != gen) continue;
                        owner = dbt_lookup(ctx, owner_pc);
                        if (!owner || xi >= owner->n_exits ||
                            owner->exits[xi].target_pc != target)
                            continue;
                    }
                    dbt_chain_exit(ctx, &owner->exits[xi], tb);
                }
            }
            continue;
        }
        if (kind == DBT_KIND_INDIRECT) {
            /* Inline indirect cache missed (eviction / first visit /
             * invalid target). Budget was already counted in
             * translated code before the cache check, so indirect
             * loops are bounded even when every branch hits. Resolve
             * the target and refill the cache; an invalid target is
             * left for the dispatch loop top, which faults precisely
             * at pc = target exactly as before. */
            uint64_t target = st->exit_pc;
            uint64_t owner_pc = st->fault_addr; /* block pc / ~0 */
            st->pc = target;
            ctx->stats.indirect_exits++;
            if (!ctx->budget_infinite && owner_pc != ~0ull) {
                /* R4: EL0 br has no in-code budget sequence;
                 * finite brs always miss (icache flushed, fills
                 * suppressed) and are counted here, replicating
                 * the in-code semantics: budget holds N+1, exit
                 * BUDGET pc=target on the (N+1)th indirect before
                 * transfer. PIC owners (pic_exit registered,
                 * incl. demoted) already counted in code. */
                dbt_block *owner = dbt_lookup(ctx, owner_pc);
                if (owner && !owner->pic_exit[0].valid &&
                    st->budget > 0) {
                    if (--st->budget == 0) {
                        st->trap_kind = DBT_TRAP_BUDGET;
                        ctx->stats.traps++;
                        return DBT_TRAP_BUDGET;
                    }
                }
            }
            if ((target & 3) == 0 && dbt_guest_range_ok(ctx, target, 4)) {
                dbt_block *tb = dbt_lookup(ctx, target);
                if (!tb) {
                    dbt_trap_kind trap;
                    tb = dbt_translate_block(ctx, target, &trap);
                    (void)trap; /* failure surfaces on next dispatch */
                }
                if (tb) {
                    dbt_icache_fill(ctx, tb);
                    /* Bimorphic PIC policy: pic_on_miss. Generation
                     * guard: target translate may have flushed the
                     * owner. */
                    dbt_block *owner =
                        (ctx->generation == gen && owner_pc != ~0ull)
                            ? dbt_lookup(ctx, owner_pc) : NULL;
                    if (owner && owner->pic_exit[0].valid)
                        pic_on_miss(ctx, owner, tb, target);
                }
            }
            continue;
        }
        if (kind == DBT_KIND_MEM_SLOW) {
            /* Conservative bounds check failed: either a valid access
             * in the last 64B of the window or a true fault. Step the
             * one instruction in the interpreter for exact semantics
             * (destination/writeback/NZCV/fault_addr all precise). */
            uint64_t addr = st->fault_addr;
            uint32_t size = st->trap_insn & 0xFF;
            bool is_store = (st->trap_insn & 0x100) != 0;
            st->pc = st->exit_pc;
            ctx->stats.mem_slow_exits++;
            if (!dbt_interp_step) {
                st->trap_kind = DBT_TRAP_UNIMPLEMENTED;
                ctx->stats.traps++;
                return DBT_TRAP_UNIMPLEMENTED;
            }
            dbt_trap_kind t = dbt_interp_step(ctx);
            if (t != DBT_TRAP_NONE) {
                ctx->stats.traps++;
                return t;
            }
            if (is_store && ctx->page_refs &&
                dbt_guest_range_ok(ctx, addr, 1)) {
                uint64_t pg = (addr - ctx->cfg.guest_base) / 4096;
                bool flagged = ctx->page_refs[pg] != 0;
                if (!flagged && size > 1 &&
                    dbt_guest_range_ok(ctx, addr + size - 1, 1)) {
                    uint64_t pg2 =
                        (addr + size - 1 - ctx->cfg.guest_base) / 4096;
                    flagged = ctx->page_refs[pg2] != 0;
                }
                if (flagged) invalidate_range_internal(ctx, addr, size, true);
            }
            continue;
        }
        if (kind == DBT_KIND_SMC) {
            uint64_t addr = st->fault_addr;
            uint32_t size = st->trap_insn;
            st->pc = st->exit_pc;
            /* Only invalidate if the stored-to page really holds
             * translated blocks (span check is conservative). */
            bool flagged = true;
            if (ctx->page_refs &&
                dbt_guest_range_ok(ctx, addr, 1)) {
                uint64_t p = (addr - ctx->cfg.guest_base) / 4096;
                flagged = ctx->page_refs[p] != 0;
                if (!flagged && size > 1 &&
                    dbt_guest_range_ok(ctx, addr + size - 1, 1)) {
                    uint64_t p2 = (addr + size - 1 - ctx->cfg.guest_base) / 4096;
                    flagged = ctx->page_refs[p2] != 0;
                }
            }
            if (flagged) invalidate_range_internal(ctx, addr, size, true);
            continue;
        }
        if (kind == DBT_KIND_LOOP_GUARD) {
            /* Build 19: invariant-base guard failed at normal
             * entry, before any guest effect, canonical state,
             * pc = loop head. Demote the pc (sticky until flush)
             * and retranslate at tier-2 without loop proofs; the
             * proof-free body then faults / slow-replays / SMC-
             * exits / skips the access exactly as the guest
             * program dictates. No budget was charged (guard is
             * entry code, not a backedge). Retranslation failure
             * surfaces at the dispatch loop top. */
            uint64_t head = st->exit_pc;
            st->pc = head;
            ctx->stats.loop_guard_demotions++;
            loop_guard_demote(ctx, head);
            dbt_block *old = dbt_lookup(ctx, head);
            if (old && ctx->generation == gen) {
                dbt_block_free(ctx, old);
                ctx->emit_opt_level = 2;
                dbt_trap_kind rtrap;
                (void)dbt_translate_block(ctx, head, &rtrap);
                ctx->emit_opt_level = 1;
            }
            continue;
        }
        /* Real trap / budget / exit. */
        st->pc = st->exit_pc;
        st->trap_kind = kind;
        if (kind == DBT_TRAP_BUDGET) st->budget = 0;
        ctx->stats.traps++;
        return (dbt_trap_kind)kind;
    }
}

void dbt_get_stats(dbt_ctx *ctx, dbt_stats *out) {
    *out = ctx->stats;
    out->code_cache_used = ctx->code_used;
    out->sys_bcast_pending = ctx->defer_count;
}

/* ================= Phase 4 system-mode dispatcher =================
 * Translated code runs with x20 = RAM host base, x21 = TLB base,
 * x22 = TLB class key. Exits: direct/indirect (chaining, class-aware
 * lookup), SMC (by PA), SYS_MEM (TLB miss/device/crossing: walk+fill
 * or interpreter-step one insn), SYS_INSN (shared dbt_sys dispatch),
 * BUDGET (IRQ poll quantum). Guest exceptions never surface to the
 * embedder; WFI/HLT/SMC/PSCI-off/reset do. */

/* Apply an invalidation to THIS ctx (owner thread only). */
static void sys_invalidate_local(dbt_ctx *ctx, int kind, uint64_t va,
                                 uint64_t asid)
{
    ctx->stats.sys_inv_kind[kind == DBT_SYS_INV_ALL_LOCAL ? 0
                             : (kind >= 0 && kind < 8) ? kind : 0]++;
    if (kind == DBT_SYS_INV_ALL || kind == DBT_SYS_INV_ALL_LOCAL) {
        dbt_flush_all(ctx);
        return;
    }
    if (kind == DBT_SYS_INV_VMALLE1) {
        /* TLB all + free non-global blocks; global (TTBR1)
         * blocks, their icache entries and PIC slots survive.
         * Generation bump: in-flight dispatcher resolution must
         * not chain into a freed non-global block. */
        tlb_clear_all(ctx);
        bool any = false;
        for (size_t i = 0; i < ctx->hash_size; i++) {
            dbt_block *b = ctx->hash[i];
            if (!b || b == TOMBSTONE) continue;
            if ((b->class_key >> 1) != 0x10000) {
                dbt_block_free(ctx, b);
                any = true;
                ctx->stats.sys_inv_blocks_freed++;
            }
        }
        ctx->generation++;
        if (any) smc_span_recompute(ctx);
        return;
    }
    if (kind == DBT_SYS_INV_TLB_ALL) {
        tlb_clear_all(ctx);
        return;
    }
    if (kind == DBT_SYS_INV_SMC_PA) {
        bool save = ctx->applying_pending;
        ctx->applying_pending = true; /* do not re-broadcast */
        invalidate_range_internal(ctx, va, asid ? asid : 1, true);
        ctx->applying_pending = save;
        return;
    }
    uint64_t va_page = va >> 12; /* TLB tag form */
    if (kind == DBT_SYS_INV_VA_ASID || kind == DBT_SYS_INV_VA_ALL) {
        /* Direct-mapped by va_page: probe the one possible slot. */
        size_t ti = dbt_tlb_index(va);
        dbt_tlb_entry *e = &ctx->tlb[ti];
        if ((e->host_flags || e->va_page) && e->va_page == va_page &&
            (kind == DBT_SYS_INV_VA_ALL ||
             (e->class_key >> 1) == asid ||
             (e->host_flags & DBT_SYS_PF_GLOBAL))) {
            memset(e, 0, sizeof *e);
            if (ctx->tlb_slot_bucket) tlb_slot_unlink(ctx, ti);
        }
    } else if (kind == DBT_SYS_INV_ASID && ctx->tlb_heads) {
        /* Iter6: walk only this ASID's TLB slots (global bucket
         * 65536 untouched, matching the old scan's PF_GLOBAL
         * exemption). Generation-tag equivalent without taxing
         * the inline TLB check. */
        unsigned bk = asid > 65535 ? 65536 : (unsigned)asid;
        int32_t i = ctx->tlb_heads[bk];
        while (i >= 0) {
            int32_t next = ctx->tlb_next[i];
            memset(&ctx->tlb[i], 0, sizeof ctx->tlb[i]);
            ctx->tlb_slot_bucket[i] = -1;
            i = next;
        }
        ctx->tlb_heads[bk] = -1;
    } else if (kind == DBT_SYS_INV_ASID) {
        for (size_t i = 0; i < DBT_TLB_ENTRIES; i++) {
            dbt_tlb_entry *e = &ctx->tlb[i];
            if (!e->host_flags && !e->va_page) continue;
            if ((e->class_key >> 1) == asid &&
                !(e->host_flags & DBT_SYS_PF_GLOBAL))
                memset(e, 0, sizeof *e);
        }
    }
    bool any = false;
    uint64_t va_page_addr = va & ~0xFFFull;
    /* Iter6: walk the VA-page bucket (start + end lists) or the
     * ASID list instead of scanning the whole block hash. */
    if (kind == DBT_SYS_INV_ASID && ctx->asid_heads) {
        unsigned bk = asid > 65536 ? 65536 : (unsigned)asid;
        dbt_block *b = ctx->asid_heads[bk];
        while (b) {
            dbt_block *next = b->asid_next;
            if ((b->class_key >> 1) == asid) {
                dbt_block_free(ctx, b);
                any = true;
                ctx->stats.sys_inv_blocks_freed++;
            }
            b = next;
        }
    } else if ((kind == DBT_SYS_INV_VA_ASID ||
                kind == DBT_SYS_INV_VA_ALL) && ctx->va_heads) {
        for (int pass = 0; pass < 2; pass++) {
            dbt_block *b = pass ? ctx->va_end_heads[va_bucket(va)]
                                : ctx->va_heads[va_bucket(va)];
            while (b) {
                dbt_block *next = pass ? b->va_end_next : b->va_next;
                uint64_t b_asid = b->class_key >> 1;
                bool in_page =
                    (b->guest_pc & ~0xFFFull) == va_page_addr ||
                    ((b->guest_end - 1) & ~0xFFFull) == va_page_addr;
                bool hit = in_page &&
                    (kind == DBT_SYS_INV_VA_ALL || b_asid == asid ||
                     b_asid == 0x10000);
                if (hit) {
                    dbt_block_free(ctx, b);
                    any = true;
                    ctx->stats.sys_inv_blocks_freed++;
                }
                b = next;
            }
        }
    } else {
        for (size_t i = 0; i < ctx->hash_size; i++) {
            dbt_block *b = ctx->hash[i];
            if (!b || b == TOMBSTONE) continue;
            uint64_t b_asid = b->class_key >> 1;
            bool in_page = (b->guest_pc & ~0xFFFull) == va_page_addr ||
                           ((b->guest_end - 1) & ~0xFFFull) ==
                               va_page_addr;
            bool hit = false;
            if (kind == DBT_SYS_INV_VA_ASID)
                hit = in_page && (b_asid == asid || b_asid == 0x10000);
            else if (kind == DBT_SYS_INV_ASID)
                hit = b_asid == asid;
            else if (kind == DBT_SYS_INV_VA_ALL)
                hit = in_page;
            if (hit) {
                dbt_block_free(ctx, b);
                any = true;
                ctx->stats.sys_inv_blocks_freed++;
            }
        }
    }
    if (any) smc_span_recompute(ctx);
}

/* ---- DSB-deferred broadcast queue (LazyVM v0.3 lane B) ----
 * Guest TLBI/IC/SMC-store invalidations apply locally at once
 * (sys_invalidate_local / invalidate_range_internal above), but
 * the peer rendezvous is queued here and sent at the guest DSB
 * that architecturally completes the maintenance. Before that
 * DSB the architecture guarantees neither that peers have
 * dropped the stale entry nor that they still hold it, so
 * coalescing a burst (module-load IC IVAU loop, munmap TLBI
 * loop: N maintenance ops, one DSB) into one flush is exact,
 * and flushing earlier (dbt_run return, overflow) is safe.
 * Only reachable with tlb_broadcast set; single-vCPU contexts
 * never queue. */
static void send_broadcast(dbt_ctx *ctx, int kind, uint64_t va,
                           uint64_t asid)
{
    ctx->stats.sys_bcast_sent++;
    ctx->sys_cb.tlb_broadcast(ctx->sys_cb.opaque, kind, va, asid);
}

static void defer_sync_flag(dbt_ctx *ctx)
{
    *rt_slot(ctx, DBT_RT_DEFER_PENDING) = ctx->defer_count;
}

/* Does entry a make entry b redundant on a peer? Conservative
 * where scope differs: VMALLE1 clears the whole TLB but keeps
 * global (TTBR1) blocks, so it absorbs only low-VA VA entries
 * (their blocks are non-global by construction) and ASID/VMALLE1
 * entries -- never high-VA VA_ALL/VA_ASID (global code pages,
 * e.g. kernel modules) and never SMC_PA (PA page may hold
 * global blocks). ASID does not absorb VA_ASID: VAE1 also drops
 * the global TLB entry / global blocks for that VA, ASIDE1
 * architecturally does not. VA_ALL absorbs VA_ASID/VA_ALL for
 * the same page. SMC_PA dedupes by PA page only. ALL absorbs
 * everything. */
static bool defer_absorbs(int a_kind, uint64_t a_va, uint64_t a_asid,
                          int b_kind, uint64_t b_va, uint64_t b_asid)
{
    switch (a_kind) {
    case DBT_SYS_INV_ALL:
        return true;
    case DBT_SYS_INV_VMALLE1:
        if (b_kind == DBT_SYS_INV_VMALLE1 ||
            b_kind == DBT_SYS_INV_ASID)
            return true;
        return (b_kind == DBT_SYS_INV_VA_ASID ||
                b_kind == DBT_SYS_INV_VA_ALL) &&
               (int64_t)b_va >= 0;
    case DBT_SYS_INV_VA_ALL:
        return (b_kind == DBT_SYS_INV_VA_ALL ||
                b_kind == DBT_SYS_INV_VA_ASID) && a_va == b_va;
    case DBT_SYS_INV_ASID:
        return b_kind == DBT_SYS_INV_ASID && a_asid == b_asid;
    case DBT_SYS_INV_VA_ASID:
        return b_kind == DBT_SYS_INV_VA_ASID && a_va == b_va &&
               a_asid == b_asid;
    case DBT_SYS_INV_SMC_PA:
        return b_kind == DBT_SYS_INV_SMC_PA && a_va == b_va;
    default:
        return false;
    }
}

static void flush_deferred_broadcasts(dbt_ctx *ctx)
{
    if (!ctx->defer_count || ctx->defer_flushing) return;
    if (!ctx->sys_cb.tlb_broadcast) { /* cannot happen; stay safe */
        ctx->defer_count = 0;
        defer_sync_flag(ctx);
        return;
    }
    /* Take the queue before broadcasting: the pending flag drops
     * first (a DSB re-entered from the callback sees zero), and
     * defer_flushing makes any request arriving mid-flush send
     * immediately instead of overwriting unsent entries. The
     * embedder wait applies this ctx's own peer requests
     * (applying_pending), which never queue or re-broadcast, so
     * simultaneous flushes on two vCPUs cannot deadlock -- same
     * contract as the old immediate broadcast. */
    unsigned n = ctx->defer_count;
    ctx->defer_count = 0;
    defer_sync_flag(ctx);
    ctx->defer_flushing = true;
    ctx->stats.sys_bcast_flushes++;
    for (unsigned i = 0; i < n; i++)
        send_broadcast(ctx, ctx->defer_q[i].kind, ctx->defer_q[i].va,
                       ctx->defer_q[i].asid);
    ctx->defer_flushing = false;
}

static void defer_broadcast(dbt_ctx *ctx, int kind, uint64_t va,
                            uint64_t asid)
{
    /* Normalize: VA/SMC entries are page-scoped (local
     * invalidation already worked at page granularity). */
    if (kind == DBT_SYS_INV_VA_ASID || kind == DBT_SYS_INV_VA_ALL ||
        kind == DBT_SYS_INV_SMC_PA)
        va &= ~0xFFFull;
    if (kind == DBT_SYS_INV_ALL || kind == DBT_SYS_INV_VMALLE1)
        va = asid = 0;
    if (kind == DBT_SYS_INV_ASID)
        va = 0;
    if (kind == DBT_SYS_INV_VA_ALL)
        asid = 0;
    if (ctx->defer_flushing || !ctx->defer_q) {
        /* Mid-flush re-entry (or no queue allocated): send now. */
        send_broadcast(ctx, kind, va, asid);
        return;
    }
    for (unsigned i = 0; i < ctx->defer_count; i++) {
        if (defer_absorbs(ctx->defer_q[i].kind, ctx->defer_q[i].va,
                          ctx->defer_q[i].asid, kind, va, asid)) {
            ctx->stats.sys_bcast_coalesced++;
            return;
        }
    }
    /* Drop queued entries this request absorbs (ALL/VMALLE1/
     * VA_ALL arrival), preserving FIFO order of the rest. */
    unsigned w = 0;
    for (unsigned i = 0; i < ctx->defer_count; i++) {
        if (defer_absorbs(kind, va, asid, ctx->defer_q[i].kind,
                          ctx->defer_q[i].va, ctx->defer_q[i].asid))
            ctx->stats.sys_bcast_coalesced++;
        else
            ctx->defer_q[w++] = ctx->defer_q[i];
    }
    ctx->defer_count = w;
    if (ctx->defer_count >= DBT_DEFER_MAX)
        flush_deferred_broadcasts(ctx); /* overflow: send now,
                                           queue the new entry */
    ctx->defer_q[ctx->defer_count].kind = kind;
    ctx->defer_q[ctx->defer_count].va = va;
    ctx->defer_q[ctx->defer_count].asid = asid;
    ctx->defer_count++;
    ctx->stats.sys_bcast_deferred++;
    defer_sync_flag(ctx);
}

/* dbt_sys barrier hook: guest DSB reached the dispatcher (emit
 * pending-flag exit, or an interpreter-stepped DSB through
 * dbt_sys_handle_insn). Flush before the guest resumes. */
static void sys_barrier_hook(void *opaque, uint32_t insn)
{
    (void)insn;
    flush_deferred_broadcasts((dbt_ctx *)opaque);
}

static void sys_invalidate_hook(void *opaque, int kind, uint64_t va,
                                uint64_t asid)
{
    dbt_ctx *ctx = opaque;
    sys_invalidate_local(ctx, kind, va, asid); /* local: immediate */
    /* Phase 5 + lane B: TLBI / IC invalidation is broadcast to
     * peers, deferred + coalesced until the guest DSB (see
     * queue above). Local-only kinds (per-vCPU sysreg writes,
     * MAIR) do not broadcast. */
    if (!ctx->applying_pending && ctx->sys_cb.tlb_broadcast &&
        kind != DBT_SYS_INV_ALL_LOCAL && kind != DBT_SYS_INV_TLB_ALL)
        defer_broadcast(ctx, kind, va, asid);
}

/* ---- Phase 5 cross-vCPU invalidation queue ---- */
static void inv_lock(dbt_ctx *ctx) {
    while (__atomic_exchange_n(&ctx->inv_lock, 1, __ATOMIC_ACQUIRE))
        ;
}
static void inv_unlock(dbt_ctx *ctx) {
    __atomic_store_n(&ctx->inv_lock, 0, __ATOMIC_RELEASE);
}
uint64_t dbt_sys_request_invalidate(dbt_ctx *ctx, int kind,
                                    uint64_t va, uint64_t asid)
{
    inv_lock(ctx);
    uint64_t seq = ++ctx->inv_next_seq;
    if (ctx->inv_count < 64) {
        unsigned idx = (ctx->inv_head + ctx->inv_count) % 64;
        ctx->inv_q[idx].kind = kind;
        ctx->inv_q[idx].va = va;
        ctx->inv_q[idx].asid = asid;
        ctx->inv_q[idx].seq = seq;
        ctx->inv_count++;
    } else {
        ctx->inv_overflow = true; /* coalesce: flush-all covers it */
    }
    inv_unlock(ctx);
    return seq;
}
uint64_t dbt_sys_applied_seq(dbt_ctx *ctx)
{
    return __atomic_load_n(&ctx->inv_applied, __ATOMIC_ACQUIRE);
}
void dbt_sys_apply_pending(dbt_ctx *ctx)
{
    for (;;) {
        int kind; uint64_t va, asid, seq;
        inv_lock(ctx);
        if (ctx->inv_overflow) {
            ctx->inv_overflow = false;
            ctx->inv_count = 0;
            ctx->inv_head = 0;
            seq = ctx->inv_next_seq;
            inv_unlock(ctx);
            bool save = ctx->applying_pending;
            ctx->applying_pending = true;
            sys_invalidate_local(ctx, DBT_SYS_INV_ALL, 0, 0);
            ctx->applying_pending = save;
            __atomic_store_n(&ctx->inv_applied, seq, __ATOMIC_RELEASE);
            continue;
        }
        if (!ctx->inv_count) { inv_unlock(ctx); return; }
        kind = ctx->inv_q[ctx->inv_head].kind;
        va = ctx->inv_q[ctx->inv_head].va;
        asid = ctx->inv_q[ctx->inv_head].asid;
        seq = ctx->inv_q[ctx->inv_head].seq;
        ctx->inv_head = (ctx->inv_head + 1) % 64;
        ctx->inv_count--;
        inv_unlock(ctx);
        bool save = ctx->applying_pending;
        ctx->applying_pending = true;
        sys_invalidate_local(ctx, kind, va, asid);
        ctx->applying_pending = save;
        __atomic_store_n(&ctx->inv_applied, seq, __ATOMIC_RELEASE);
    }
}
void dbt_sys_set_event(dbt_ctx *ctx)
{
    __atomic_store_n(&ctx->state->sys.event_reg, 1, __ATOMIC_RELEASE);
}

void dbt_sys_reset(dbt_ctx *ctx, uint64_t pc, uint64_t x0_dtb)
{
    flush_deferred_broadcasts(ctx); /* old incarnation's queue */
    dbt_flush_all(ctx);
    dbt_sys_reset_state(ctx->state, pc, x0_dtb);
    ctx->state->sys.cpu_id = ctx->sys_cb.cpu_id;
    ctx->excl_valid = false;
}
void dbt_sys_reset_cpu(dbt_ctx *ctx, uint64_t pc, uint64_t x0,
                       unsigned cpu_id)
{
    flush_deferred_broadcasts(ctx);
    dbt_flush_all(ctx);
    dbt_sys_reset_state_cpu(ctx->state, pc, x0, cpu_id);
    ctx->excl_valid = false;
}

/* Interpreter-step one instruction (slow path). Returns trap kind;
 * DBT_TRAP_NONE means guest continues (possibly at a vector). */
static dbt_trap_kind sys_interp_step(dbt_ctx *ctx)
{
    /* Lane B: flush before stepping. The stepped insn may be a
     * DSB (device fetch) and the interpreter passes NULL hooks,
     * so the barrier hook cannot fire on this path; flushing
     * early is safe and the queue is normally empty here (the
     * TLBI..DSB window rarely contains a slow-path access). */
    flush_deferred_broadcasts(ctx);
    dbt_state *st = ctx->state;
    st->sys.last_store_pa = 0;
    st->sys.last_store_size = 0;
    if (!dbt_sys_interp_step) {
        st->trap_kind = DBT_TRAP_UNIMPLEMENTED;
        return DBT_TRAP_UNIMPLEMENTED;
    }
    dbt_trap_kind t = dbt_sys_interp_step(
        st, &ctx->sys_cb, &ctx->excl_valid, &ctx->excl_addr,
        &ctx->excl_size);
    if (st->sys.last_store_size) {
        /* Store may have hit a code page (any VA alias): SMC by PA. */
        invalidate_range_internal(ctx, st->sys.last_store_pa,
                                  st->sys.last_store_size, true);
        st->sys.last_store_size = 0;
    }
    return t;
}

/* Resolve/translate the block at pc under current state.
 * Returns NULL if fetch faults (abort already raised, pc = vector)
 * or the fetch PA is device memory (caller interpreter-steps). */
static dbt_block *sys_resolve_block(dbt_ctx *ctx, uint64_t pc,
                                    bool *need_interp)
{
    dbt_state *st = ctx->state;
    *need_interp = false;
    uint64_t class_key = dbt_sys_block_class(st, pc);
    dbt_block *b = dbt_lookup_class(ctx, pc, class_key);
    if (b) return b;
    ctx->stats.sys_walks++;
    dbt_sys_walk_result w = dbt_sys_walk(st, &ctx->sys_cb, pc,
                                         DBT_SYS_ACC_EXEC,
                                         (unsigned)st->sys.el);
    if (!w.ok) {
        dbt_sys_insn_abort(st, pc, w.dfsc, w.s1ptw, pc);
        return NULL;
    }
    if ((w.flags & DBT_SYS_PF_DEVICE) ||
        w.pa < ctx->sys_cb.ram_base ||
        w.pa - ctx->sys_cb.ram_base >= ctx->sys_cb.ram_size) {
        *need_interp = true; /* fetch from device: step it precisely */
        return NULL;
    }
    ctx->emit_host_ptr =
        ctx->cfg.guest_mem + (w.pa - ctx->sys_cb.ram_base);
    ctx->emit_pc = pc;
    ctx->emit_el = (unsigned)st->sys.el;
    dbt_trap_kind trap;
    b = translate_common(ctx, pc, class_key, w.pa & ~0xFFFull, &trap);
    if (!b) {
        st->trap_kind = trap;
        *need_interp = true;
    }
    return b;
}

static dbt_trap_kind dbt_run_sys(dbt_ctx *ctx, uint64_t budget_backedges)
{
    dbt_state *st = ctx->state;
    const uint64_t quantum = 50000;
    uint64_t remaining = budget_backedges; /* 0 = infinite */
    uint64_t dispatches = 0;
    uint64_t iter = 0;
    dbt_block *resume_b = NULL; /* TLB-fill fast re-entry */
    uint64_t resume_pc = 0;
    unsigned resume_streak = 0;
    dbt_sys_hooks hooks = {ctx, sys_invalidate_hook, sys_barrier_hook};
#if defined(__aarch64__)
    if (ctx->cntvct_inline && ctx->sys_cb.cntvct) {
        /* Refresh guest-host CNTVCT epoch offset once per dbt_run;
         * frequencies are verified equal, so it cannot drift
         * within the run. */
        uint64_t host_vct;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(host_vct));
        *rt_slot(ctx, DBT_RT_CNTVCT_OFF) =
            ctx->sys_cb.cntvct(ctx->sys_cb.opaque) - host_vct;
    }
#endif
    for (;;) {
        /* Budget must also bound dispatcher exits, not just in-code
         * back-edges: a TLB-miss / sys-insn exit storm otherwise
         * never returns to the embedder (no deadline, input or WFI
         * service; measured on Linux boot, Phase 5 profile). Each
         * dispatch is >= 1 guest insn, so counting dispatches
         * against the same bound is sound and precise (st->pc is
         * exact at loop top). */
        if (remaining && ++dispatches > remaining) {
            st->budget = 0;
            flush_deferred_broadcasts(ctx); /* budget exit */
            ctx->stats.traps++;
            return DBT_TRAP_BUDGET;
        }
        /* Cross-vCPU invalidations first: a peer TLBI broadcast is
         * waiting for this application before its DSB completes. */
        if (__atomic_load_n(&ctx->inv_count, __ATOMIC_ACQUIRE) ||
            ctx->inv_overflow) {
            dbt_sys_apply_pending(ctx);
            resume_b = NULL;
        }
        /* Tick throttling (Phase 5 profile: tick = clock_gettime
         * under qemu-user, called 1.9M times in 60 s of Linux
         * boot). Machine time is embedder-owned; refreshing it
         * every 64 dispatches bounds timer-IRQ delay to a small
         * guest-time window, and CNTVCT reads are inline/fresh.
         * WFI/BUDGET returns let the embedder tick exactly. */
        if (ctx->sys_cb.tick && ((iter++ & 63) == 0 || !resume_b))
            ctx->sys_cb.tick(ctx->sys_cb.opaque);
        if (!resume_b && dbt_sys_poll_irq(st, &ctx->sys_cb)) {
            ctx->excl_valid = false;
#if defined(__aarch64__)
            __asm__ volatile("clrex" ::: "memory");
#endif
        }
        uint64_t pc = st->pc;
        if (pc & 3) {
            resume_b = NULL;
            dbt_sys_exception_entry(st, DBT_SYS_EXC_SYNC, 0x22, 0, pc, pc);
            continue;
        }
        bool need_interp = false;
        dbt_block *b;
        if (resume_b && pc == resume_pc) {
            /* TLB just filled for this block's access: re-enter
             * directly, skipping tick/IRQ/resolve. Bounded streak
             * (4096) so IRQ latency stays finite; pending peer
             * invalidations above still apply every iteration. */
            b = resume_b;
            resume_b = NULL;
        } else {
            resume_b = NULL;
            resume_streak = 0;
            b = sys_resolve_block(ctx, pc, &need_interp);
        }
        if (!b) {
            if (need_interp) {
                dbt_trap_kind t = sys_interp_step(ctx);
                if (t != DBT_TRAP_NONE) {
                    flush_deferred_broadcasts(ctx);
                    ctx->stats.traps++;
                    return t;
                }
            }
            continue; /* abort raised: pc = vector */
        }
        uint64_t gen = ctx->generation;
        uint64_t q = remaining && remaining < quantum ? remaining
                                                       : quantum;
        st->budget = q + 1;
        ctx->stats.dispatcher_entries++;
        int kind = dbt_enter(st, ctx->cfg.guest_mem,
                             (uint64_t)(uintptr_t)ctx->tlb,
                             dbt_sys_tlb_class(st), b->host_code);
        if (kind == DBT_KIND_DIRECT) {
            uint64_t target = st->exit_pc;
            int xi = (int)st->trap_insn;
            uint64_t owner_pc = st->fault_addr;
            st->pc = target;
            if ((target & 3) == 0) {
                bool ni = false;
                /* Only chain if the target resolves without taking
                 * an abort now; otherwise loop top handles it. */
                uint64_t tclass = dbt_sys_block_class(st, target);
                dbt_block *tb = dbt_lookup_class(ctx, target, tclass);
                if (!tb) {
                    /* Peek: translate only if fetch would succeed. */
                    dbt_sys_walk_result w = dbt_sys_walk(
                        st, &ctx->sys_cb, target, DBT_SYS_ACC_EXEC,
                        (unsigned)st->sys.el);
                    ctx->stats.sys_walks++;
                    if (w.ok && !(w.flags & DBT_SYS_PF_DEVICE) &&
                        w.pa >= ctx->sys_cb.ram_base &&
                        w.pa - ctx->sys_cb.ram_base <
                            ctx->sys_cb.ram_size)
                        tb = sys_resolve_block(ctx, target, &ni);
                }
                if (tb && ctx->generation == gen) {
                    dbt_block *owner = lookup_any_class(ctx, owner_pc);
                    if (owner && xi >= 0 && xi < owner->n_exits &&
                        owner->exits[xi].target_pc == target)
                        dbt_chain_exit(ctx, &owner->exits[xi], tb);
                }
            }
            continue;
        }
        if (kind == DBT_KIND_INDIRECT) {
            uint64_t owner_pc = st->fault_addr; /* owner block pc */
            st->pc = st->exit_pc;
            ctx->stats.indirect_exits++;
            if ((st->pc & 3) == 0) {
                uint64_t tclass = dbt_sys_block_class(st, st->pc);
                dbt_block *tb = dbt_lookup_class(ctx, st->pc, tclass);
                if (tb) {
                    dbt_icache_fill(ctx, tb);
                    /* EL1 PIC: arm only high-VA (global-class)
                     * targets -- exact-pc compare is then
                     * ASID-independent. Low-VA targets keep the
                     * class-checked icache path (never armed, no
                     * sightings counted). Owner resolved by exact
                     * class; generation guard vs flush during the
                     * block run. Target not yet translated: loop
                     * top resolves it, next icache miss arms. */
                    if ((int64_t)st->pc < 0 &&
                        ctx->generation == gen &&
                        owner_pc != ~0ull) {
                        dbt_block *owner = dbt_lookup_class(
                            ctx, owner_pc,
                            dbt_sys_block_class(st, owner_pc));
                        if (owner && owner->pic_exit[0].valid)
                            pic_on_miss(ctx, owner, tb, st->pc);
                    }
                }
            }
            continue;
        }
        if (kind == DBT_KIND_SMC) {
            uint64_t host = st->fault_addr;
            st->pc = st->exit_pc;
            uint64_t off = host - (uint64_t)(uintptr_t)ctx->cfg.guest_mem;
            if (off < ctx->sys_cb.ram_size) {
                uint64_t pa = ctx->sys_cb.ram_base + off;
                bool flagged = true;
                if (ctx->page_refs && off / 4096 < ctx->n_pages) {
                    flagged = ctx->page_refs[off / 4096] != 0;
                    /* Crossing store (MMU-off): code may live only
                     * in the second page. */
                    if (!flagged && st->trap_insn > 1) {
                        uint64_t off2 = off + st->trap_insn - 1;
                        if (off2 < ctx->sys_cb.ram_size &&
                            off2 / 4096 < ctx->n_pages)
                            flagged =
                                ctx->page_refs[off2 / 4096] != 0;
                    }
                }
                if (flagged)
                    invalidate_range_internal(ctx, pa, st->trap_insn, true);
            }
            continue;
        }
        if (kind == DBT_KIND_SYS_MEM) {
            uint64_t insn_pc = st->exit_pc;
            uint64_t va = st->fault_addr;
            unsigned access = st->trap_insn & 0xFF;
            bool write = (st->trap_insn & 0x100) != 0;
            bool force = (st->trap_insn & 0x200) != 0;
            st->pc = insn_pc;
            ctx->stats.sys_mem_slow++;
            if (force) ctx->stats.sys_mem_force++;
            if (st->sys.el == 0) ctx->stats.sys_mem_el0++;
            bool filled = false;
            if (!force && access &&
                (va & 0xFFF) + access <= 4096) {
                ctx->stats.sys_walks++;
                dbt_sys_walk_result w = dbt_sys_walk(
                    st, &ctx->sys_cb, va,
                    write ? DBT_SYS_ACC_WRITE : DBT_SYS_ACC_READ,
                    (unsigned)st->sys.el);
                if (w.ok && !(w.flags & DBT_SYS_PF_DEVICE) &&
                    w.pa >= ctx->sys_cb.ram_base &&
                    w.pa - ctx->sys_cb.ram_base < ctx->sys_cb.ram_size) {
                    dbt_tlb_entry *e = &ctx->tlb[dbt_tlb_index(va)];
                    uint64_t host_page =
                        (uint64_t)(uintptr_t)ctx->cfg.guest_mem +
                        ((w.pa - ctx->sys_cb.ram_base) & ~0xFFFull);
                    e->va_page = va >> 12; /* tag form */
                    e->host_flags = host_page | (w.flags & 0x1F);
                    e->class_key = dbt_sys_tlb_class(st);
                    if (ctx->tlb_heads)
                        tlb_slot_link(
                            ctx, dbt_tlb_index(va),
                            (w.flags & DBT_SYS_PF_GLOBAL)
                                ? 65536
                                : asid_bucket(e->class_key));
                    ctx->stats.sys_tlb_fills++;
                    filled = true;
                } else if (w.ok) {
                    ctx->stats.sys_mem_device++;
                } else {
                    ctx->stats.sys_mem_fault++;
                }
            }
            if (filled) {
                /* Fast re-entry only when the faulting insn is the
                 * block head: host_code starts there, re-entering
                 * mid-block would re-execute the prefix. */
                if (ctx->generation == gen && b->guest_pc == insn_pc &&
                    ++resume_streak <= 4096) {
                    resume_b = b;
                    resume_pc = insn_pc;
                }
                continue; /* re-dispatch: TLB hit now */
            }
            dbt_trap_kind t = sys_interp_step(ctx);
            if (t != DBT_TRAP_NONE) {
                flush_deferred_broadcasts(ctx);
                ctx->stats.traps++;
                return t;
            }
            continue;
        }
        if (kind == DBT_KIND_SYS_INSN) {
            uint64_t insn_pc = st->exit_pc;
            uint32_t insn = st->trap_insn;
            ctx->stats.sys_insn_exits++;
            {   /* top-16 histogram, Rt masked (DAIF imm kept) */
                uint32_t enc = (insn & 0xFFFFF0FFu) == 0xD50340DFu ||
                               (insn & 0xFFFFF0FFu) == 0xD50340FFu
                                   ? insn : insn & 0xFFFFFFE0u;
                int slot = -1, min_slot = 0;
                for (int i = 0; i < 16; i++) {
                    if (ctx->stats.sys_insn_top_enc[i] == enc) {
                        slot = i; break;
                    }
                    if (ctx->stats.sys_insn_top_count[i] <
                        ctx->stats.sys_insn_top_count[min_slot])
                        min_slot = i;
                }
                if (slot < 0) {
                    slot = min_slot;
                    ctx->stats.sys_insn_top_enc[slot] = enc;
                    ctx->stats.sys_insn_top_count[slot] = 0;
                }
                ctx->stats.sys_insn_top_count[slot]++;
            }
            if ((insn & 0xFFFFFFE0u) == 0xD53BE040u ||
                (insn & 0xFFFFFFE0u) == 0xD53BE020u)
                ctx->stats.sys_insn_cntvct++;
            else if ((insn & 0xFFFFF0FFu) == 0xD50340DFu ||
                     (insn & 0xFFFFF0FFu) == 0xD50340FFu ||
                     (insn & 0xFFFFFFE0u) == 0xD51B4220u)
                ctx->stats.sys_insn_daif++;
            else if ((insn & 0xFF000000u) == 0xD4000000u ||
                     insn == 0xD69F03E0u)
                ctx->stats.sys_insn_eret_svc++;
            else if ((insn & 0xFF000000u) == 0xD5000000u &&
                     ((insn >> 12) & 0xF) == 8)
                ctx->stats.sys_insn_tlbi++;
            else {
                ctx->stats.sys_insn_other++;
                if (insn == ctx->stats.sys_insn_other_last)
                    ctx->stats.sys_insn_other_last_count++;
                else {
                    ctx->stats.sys_insn_other_last = insn;
                    ctx->stats.sys_insn_other_last_count = 1;
                }
            }
            st->sys.last_store_pa = 0;
            st->sys.last_store_size = 0;
            dbt_trap_kind t = dbt_sys_handle_insn(st, &ctx->sys_cb,
                                                  &hooks, insn, insn_pc);
            if (st->sys.last_store_size) {
                invalidate_range_internal(ctx, st->sys.last_store_pa,
                                          st->sys.last_store_size, true);
                st->sys.last_store_size = 0;
            }
            ctx->stats.sys_exceptions = st->sys.exc_count;
            ctx->stats.sys_irqs = st->sys.irq_count;
            ctx->stats.sys_wfi_exits = st->sys.wfi_count;
            if (t != DBT_TRAP_NONE) {
                if (t == DBT_TRAP_WFI &&
                    ctx->sys_cb.irq_pending &&
                    ctx->sys_cb.irq_pending(ctx->sys_cb.opaque,
                                            (unsigned)st->sys.cpu_id)) {
                    /* Pending (even masked) wakes WFI immediately;
                     * IRQ exception itself is taken at loop top if
                     * unmasked. */
                    continue;
                }
                flush_deferred_broadcasts(ctx); /* WFI/trap exit:
                    peers must not stay stale while we sleep/stop */
                ctx->stats.traps++;
                return t;
            }
            continue;
        }
        if (kind == DBT_TRAP_BUDGET) {
            st->pc = st->exit_pc;
            if (remaining) {
                if (remaining <= quantum) {
                    st->budget = 0;
                    flush_deferred_broadcasts(ctx); /* budget exit */
                    ctx->stats.traps++;
                    return DBT_TRAP_BUDGET;
                }
                remaining -= quantum;
            }
            continue; /* loop top ticks + polls IRQ */
        }
        /* Unexpected trap kind in system mode: surface precisely. */
        st->pc = st->exit_pc;
        st->trap_kind = kind;
        flush_deferred_broadcasts(ctx);
        ctx->stats.traps++;
        return (dbt_trap_kind)kind;
    }
}
