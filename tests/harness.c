/* LazyDBT correctness harness.
 *
 * Suites:
 *   unit     interpreter precision unit tests (single-step)
 *   guests   every manifest guest through the standalone interpreter,
 *            checked against expected trap + x0
 *   random   randomized ALU differential vectors (Python model oracle,
 *            build/random_vectors.h from gen_random.py)
 *   dbt      (HAVE_CORE, aarch64) every guest through dbt_run and
 *            dbt_interp_run, full final state + memory compared against
 *            the standalone interpreter
 *   native   (aarch64) native_ok guests executed directly (under
 *            qemu-aarch64 locally), x0 + scratch result compared
 *   fuzz     (HAVE_CORE, aarch64) random ALU sequences, interp vs DBT
 *            full-state comparison
 *
 * Builds hosted (x86_64 dev) or freestanding aarch64 (-DFREESTANDING,
 * own syscalls, no libc) for qemu-aarch64-static. Exit code = number
 * of failed checks (capped at 125), 0 = all pass.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#include "../src/dbt.h"
#include "../src/dbt_interp.h"
#include "build/guest_blobs.h"
#if defined(__has_include)
#  if __has_include("build/random_vectors.h")
#    include "build/random_vectors.h"
#    define HAVE_RANDOM 1
#  endif
#endif

/* ---------------- platform layer ---------------- */
#ifdef FREESTANDING
static long sys3(long nr, long a, long b, long c) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
static void plat_write(const char *s, size_t n) { sys3(64, 1, (long)s, (long)n); }
static void plat_exit(int code) {
    register long x8 __asm__("x8") = 93;
    register long x0 __asm__("x0") = code;
    __asm__ volatile("svc #0" :: "r"(x8), "r"(x0));
    __builtin_unreachable();
}
static void *plat_mmap_exec(size_t n) {
    register long x8 __asm__("x8") = 222; /* mmap */
    register long x0 __asm__("x0") = 0;
    register long x1 __asm__("x1") = (long)n;
    register long x2 __asm__("x2") = 7;   /* PROT_READ|WRITE|EXEC */
    register long x3 __asm__("x3") = 0x22; /* MAP_PRIVATE|ANONYMOUS */
    register long x4 __asm__("x4") = -1;
    register long x5 __asm__("x5") = 0;
    __asm__ volatile("svc #0" : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return (void *)x0;
}
/* minimal libc bits the interpreter/harness need */
void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *dd = d; const uint8_t *ss = s;
    while (n--) *dd++ = *ss++;
    return d;
}
void *memset(void *d, int c, size_t n) {
    uint8_t *dd = d;
    while (n--) *dd++ = (uint8_t)c;
    return d;
}
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = a, *y = b;
    while (n--) { if (*x != *y) return *x < *y ? -1 : 1; x++; y++; }
    return 0;
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
void *memmove(void *d, const void *s, size_t n) {
    uint8_t *dd = d; const uint8_t *ss = s;
    if (dd < ss) { while (n--) *dd++ = *ss++; }
    else { dd += n; ss += n; while (n--) *--dd = *--ss; }
    return d;
}
#else
#include <unistd.h>
#include <stdlib.h>
#include <sys/mman.h>
static void plat_write(const char *s, size_t n) { (void)!write(1, s, n); }
static void plat_exit(int code) { exit(code); }
static void *plat_mmap_exec(size_t n) {
    return mmap(NULL, n, PROT_READ | PROT_WRITE | PROT_EXEC,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}
#endif

static void out_s(const char *s) { plat_write(s, strlen(s)); }
static void out_hex(uint64_t v) {
    char buf[19] = "0x0000000000000000";
    for (int i = 0; i < 16; i++) {
        int d = (v >> (60 - 4 * i)) & 0xF;
        buf[2 + i] = d < 10 ? '0' + d : 'a' + d - 10;
    }
    plat_write(buf, 18);
}
static void out_dec(uint64_t v) {
    char buf[24]; int i = 0;
    if (!v) { out_s("0"); return; }
    while (v) { buf[i++] = '0' + v % 10; v /= 10; }
    while (i) { char c = buf[--i]; plat_write(&c, 1); }
}
static void out_nl(void) { out_s("\n"); }

static const char *trap_name(int t) {
    switch (t) {
    case DBT_TRAP_NONE: return "NONE";
    case DBT_TRAP_EXIT: return "EXIT";
    case DBT_TRAP_SVC: return "SVC";
    case DBT_TRAP_BRK: return "BRK";
    case DBT_TRAP_HLT: return "HLT";
    case DBT_TRAP_UNIMPLEMENTED: return "UNIMPL";
    case DBT_TRAP_SYSTEM: return "SYSTEM";
    case DBT_TRAP_MEM_FAULT: return "MEMFAULT";
    case DBT_TRAP_BUDGET: return "BUDGET";
    default: return "?";
    }
}

static int failures, checks;
static const char *g_filter;
static void check(bool ok, const char *suite, const char *name, const char *what) {
    checks++;
    if (!ok) {
        failures++;
        out_s("FAIL "); out_s(suite); out_s(" "); out_s(name);
        out_s(": "); out_s(what); out_nl();
    }
}

/* ---------------- guest execution (interp) ---------------- */
#define GUEST_BASE 0x10000000ull
#define GUEST_SIZE 0x01000000ull
#define SCRATCH_OFF 0x10000ull
#define SCRATCH_SIZE 0xC00000ull

static uint8_t guest_mem[GUEST_SIZE];
static uint8_t guest_mem2[GUEST_SIZE];

static void setup_state(dbt_state *st) {
    memset(st, 0, sizeof(*st));
    st->pc = GUEST_BASE;
    st->sp = GUEST_BASE + GUEST_SIZE - 16;
    st->x[0] = GUEST_BASE + SCRATCH_OFF;
    st->x[1] = SCRATCH_SIZE;
}

static uint64_t mem_checksum(const uint8_t *m, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= m[i]; h *= 0x100000001b3ull; }
    return h;
}

/* Run guest through standalone interpreter. Returns trap; fills final
 * state + insn count. guest_mem holds final memory. */
static dbt_trap_kind run_interp(const guest_desc *g, dbt_state *final,
                                uint64_t *insns) {
    memset(guest_mem, 0, GUEST_SIZE);
    memcpy(guest_mem, g->data, g->len);
    interp_ctx c;
    interp_init(&c, guest_mem, GUEST_BASE, GUEST_SIZE);
    setup_state(&c.st);
    dbt_trap_kind t = interp_run(&c, 200000000ull);
    *final = c.st;
    *insns = c.insns_executed;
    return t;
}

static void suite_guests_interp(void) {
    out_s("== guests via interpreter ==\n");
    int pass = 0;
    for (int i = 0; i < guest_count; i++) {
        const guest_desc *g = &guests[i];
        dbt_state st; uint64_t insns;
        dbt_trap_kind t = run_interp(g, &st, &insns);
        bool ok = (int)t == g->expected_trap && st.x[0] == g->expected_x0;
        /* result block in scratch must agree when guest wrote it */
        uint64_t scratch_result;
        memcpy(&scratch_result, guest_mem + SCRATCH_OFF, 8);
        if (g->expected_trap == DBT_TRAP_SVC && scratch_result != st.x[0])
            ok = false;
        check(ok, "guests-interp", g->name, "trap/x0 mismatch");
        out_s(ok ? "pass " : "FAIL ");
        out_s(g->name);
        out_s(" trap="); out_s(trap_name(t));
        out_s(" x0="); out_hex(st.x[0]);
        out_s(" insns="); out_dec(insns);
        out_s(" memsum="); out_hex(mem_checksum(guest_mem, GUEST_SIZE));
        out_nl();
        if (ok) pass++;
        else {
            out_s("  expected trap="); out_s(trap_name(g->expected_trap));
            out_s(" x0="); out_hex(g->expected_x0);
            out_s(" pc="); out_hex(st.pc);
            out_s(" fault="); out_hex(st.fault_addr);
            out_nl();
        }
    }
    out_s("guests-interp: "); out_dec(pass); out_s("/");
    out_dec(guest_count); out_s(" pass\n");
}

/* ---------------- unit tests ---------------- */
static interp_ctx unit_ctx;
static uint8_t unit_mem[65536];
#define UNIT_BASE 0x40000000ull
static void unit_setup(const uint32_t *code, int n) {
    memset(unit_mem, 0, sizeof(unit_mem));
    memcpy(unit_mem, code, n * 4);
    interp_init(&unit_ctx, unit_mem, UNIT_BASE, sizeof(unit_mem));
    unit_ctx.st.pc = UNIT_BASE;
    unit_ctx.st.sp = UNIT_BASE + sizeof(unit_mem) - 16;
}

static void suite_unit(void) {
    out_s("== interpreter precision unit tests ==\n");
    int before = failures;
    /* 1: faulting post-index load: Rn/Rt unchanged, pc/fault precise.
     * ldr x5, [x6], #16 with x6 outside window. */
    {
        uint32_t code[] = { 0xF84104C5u };
        unit_setup(code, 1);
        unit_ctx.st.x[5] = 0xaaaa;
        unit_ctx.st.x[6] = UNIT_BASE - 8;
        dbt_trap_kind t = interp_step(&unit_ctx);
        check(t == DBT_TRAP_MEM_FAULT, "unit", "postidx-fault", "trap kind");
        check(unit_ctx.st.x[6] == UNIT_BASE - 8, "unit", "postidx-fault", "writeback applied on fault");
        check(unit_ctx.st.x[5] == 0xaaaa, "unit", "postidx-fault", "dest clobbered on fault");
        check(unit_ctx.st.pc == UNIT_BASE, "unit", "postidx-fault", "pc not precise");
        check(unit_ctx.st.fault_addr == UNIT_BASE - 8, "unit", "postidx-fault", "fault addr");
    }
    /* 2: faulting pair load crossing window end: neither reg written.
     * ldp x5, x6, [x7, #16], x7 = top-16 -> addr top, faults. */
    {
        uint32_t code[] = { 0xA94118E5u };
        unit_setup(code, 1);
        unit_ctx.st.x[5] = 0x1111; unit_ctx.st.x[6] = 0x2222;
        unit_ctx.st.x[7] = UNIT_BASE + sizeof(unit_mem) - 16;
        dbt_trap_kind t = interp_step(&unit_ctx);
        check(t == DBT_TRAP_MEM_FAULT, "unit", "pair-fault", "trap kind");
        check(unit_ctx.st.x[5] == 0x1111 && unit_ctx.st.x[6] == 0x2222,
              "unit", "pair-fault", "pair partially written");
    }
    /* 3: pair store crossing end: memory unchanged.
     * stp x5, x6, [x7] at top-8. */
    {
        uint32_t code[] = { 0xA90018E5u };
        unit_setup(code, 1);
        unit_ctx.st.x[5] = 0xdead; unit_ctx.st.x[6] = 0xbeef;
        unit_ctx.st.x[7] = UNIT_BASE + sizeof(unit_mem) - 8;
        dbt_trap_kind t = interp_step(&unit_ctx);
        check(t == DBT_TRAP_MEM_FAULT, "unit", "pair-store-fault", "trap kind");
        uint64_t tail; memcpy(&tail, unit_mem + sizeof(unit_mem) - 8, 8);
        check(tail == 0, "unit", "pair-store-fault", "memory partially written");
    }
    /* 4: budget + resume. add x0,x0,#1; b .-4 */
    {
        uint32_t code[] = { 0x91000400u, 0x17FFFFFFu };
        unit_setup(code, 2);
        dbt_trap_kind t = interp_run(&unit_ctx, 10);
        check(t == DBT_TRAP_BUDGET, "unit", "budget", "trap kind");
        check(unit_ctx.st.x[0] == 5, "unit", "budget", "insn count");
        check(unit_ctx.st.pc == UNIT_BASE, "unit", "budget", "pc precise");
        t = interp_run(&unit_ctx, 4);
        check(t == DBT_TRAP_BUDGET && unit_ctx.st.x[0] == 7,
              "unit", "budget-resume", "resume after budget");
    }
    /* 5: SVC pc + resume after advancing. svc #0; add x0,x0,#1; svc #0 */
    {
        uint32_t code[] = { 0xD4000001u, 0x91000400u, 0xD4000001u };
        unit_setup(code, 3);
        dbt_trap_kind t = interp_run(&unit_ctx, 0);
        check(t == DBT_TRAP_SVC && unit_ctx.st.pc == UNIT_BASE,
              "unit", "svc-pc", "pc at svc");
        unit_ctx.st.pc += 4;
        t = interp_run(&unit_ctx, 0);
        check(t == DBT_TRAP_SVC && unit_ctx.st.x[0] == 1 &&
              unit_ctx.st.pc == UNIT_BASE + 8, "unit", "svc-resume", "resume");
    }
    /* 6: unimplemented encoding fields. */
    {
        uint32_t code[] = { 0x00000000u };
        unit_setup(code, 1);
        dbt_trap_kind t = interp_step(&unit_ctx);
        check(t == DBT_TRAP_UNIMPLEMENTED && unit_ctx.st.trap_insn == 0 &&
              unit_ctx.st.pc == UNIT_BASE, "unit", "unimpl", "fields");
    }
    /* 7: fetch fault + misaligned pc. */
    {
        uint32_t code[] = { 0xD503201Fu };
        unit_setup(code, 1);
        unit_ctx.st.pc = UNIT_BASE + sizeof(unit_mem);
        check(interp_step(&unit_ctx) == DBT_TRAP_MEM_FAULT &&
              unit_ctx.st.fault_addr == UNIT_BASE + sizeof(unit_mem),
              "unit", "fetch-fault", "trap");
        unit_ctx.st.pc = UNIT_BASE + 2;
        check(interp_step(&unit_ctx) == DBT_TRAP_MEM_FAULT,
              "unit", "pc-align", "trap");
    }
    /* 8: wrap-mask mode wraps instead of faulting.
     * ldr x5, [x6] with x6 = base + size + 16 -> wraps to base+16. */
    {
        uint32_t code[] = { 0xF94000C5u }; /* ldr x5, [x6] */
        unit_setup(code, 1);
        uint64_t v = 0xcafe;
        memcpy(unit_mem + 16, &v, 8);
        unit_ctx.wrap_mask = true;
        unit_ctx.st.x[6] = UNIT_BASE + sizeof(unit_mem) + 16;
        dbt_trap_kind t = interp_step(&unit_ctx);
        check(t == DBT_TRAP_NONE && unit_ctx.st.x[5] == 0xcafe,
              "unit", "wrap-mask", "wrapped load");
    }
    /* 9: SMC through interpreter: patch nop -> mov x0,#0x5a, execute.
     * (Guest-level smc.s covers DBT; this pins interp fetch freshness.) */
    {
        uint32_t code[] = { 0xD503201Fu, 0xD4000001u }; /* nop; svc */
        unit_setup(code, 2);
        uint32_t mov = 0xD2800B40u; /* mov x0, #0x5a */
        memcpy(unit_mem, &mov, 4);
        dbt_trap_kind t = interp_run(&unit_ctx, 0);
        check(t == DBT_TRAP_SVC && unit_ctx.st.x[0] == 0x5a,
              "unit", "smc-interp", "patched insn executed");
    }
    out_s("unit: "); out_s(failures == before ? "all pass\n" : "FAILURES\n");
}

/* ---------------- random differential ---------------- */
#ifdef HAVE_RANDOM
static void suite_random(void) {
    out_s("== randomized ALU differential (interp vs Python model) ==\n");
    static uint8_t mem[4096];
    int bad = 0;
    for (int i = 0; i < random_vector_count; i++) {
        const random_vector *v = &random_vectors[i];
        memset(mem, 0, sizeof(mem));
        memcpy(mem, &v->insn, 4);
        interp_ctx c;
        interp_init(&c, mem, 0x10000, sizeof(mem));
        c.st.pc = 0x10000;
        c.st.sp = 0x10000 + sizeof(mem) - 16;
        c.st.x[3] = v->rd_init;
        c.st.x[4] = v->rn_val;
        c.st.x[5] = v->rm_val;
        c.st.x[6] = v->ra_val;
        c.st.nzcv = v->nzcv_in;
        dbt_trap_kind t = interp_step(&c);
        bool ok = t == DBT_TRAP_NONE && c.st.x[3] == v->rd_expect &&
                  c.st.nzcv == v->nzcv_expect;
        checks++;
        if (!ok) {
            bad++; failures++;
            if (bad <= 10) {
                out_s("FAIL random insn="); out_hex(v->insn);
                out_s(" rn="); out_hex(v->rn_val);
                out_s(" rm="); out_hex(v->rm_val);
                out_s(" got rd="); out_hex(c.st.x[3]);
                out_s(" nzcv="); out_hex(c.st.nzcv);
                out_s(" want rd="); out_hex(v->rd_expect);
                out_s(" nzcv="); out_hex(v->nzcv_expect);
                out_nl();
            }
        }
    }
    out_s("random: "); out_dec(random_vector_count - bad); out_s("/");
    out_dec(random_vector_count); out_s(" pass\n");
}
#endif

/* ---------------- DBT leg ---------------- */
#if defined(HAVE_CORE) && defined(__aarch64__)
static bool states_equal(const dbt_state *a, const dbt_state *b,
                         const char **field) {
    for (int i = 0; i < 31; i++)
        if (a->x[i] != b->x[i]) { *field = "x[]"; return false; }
    if (a->sp != b->sp) { *field = "sp"; return false; }
    if (a->pc != b->pc) { *field = "pc"; return false; }
    if (a->nzcv != b->nzcv) { *field = "nzcv"; return false; }
    if (a->fpcr != b->fpcr) { *field = "fpcr"; return false; }
    if (a->fpsr != b->fpsr) { *field = "fpsr"; return false; }
    for (int i = 0; i < 32; i++)
        if (a->v[i] != b->v[i]) { *field = "v[]"; return false; }
    return true;
}

static void icache_flush_cb(void *p, size_t n) {
    /* dc cvau + ic ivau over the range, then barriers */
    uintptr_t start = (uintptr_t)p & ~63ull;
    uintptr_t end = (uintptr_t)p + n;
    for (uintptr_t a = start; a < end; a += 64)
        __asm__ volatile("dc cvau, %0" :: "r"(a));
    __asm__ volatile("dsb ish");
    for (uintptr_t a = start; a < end; a += 64)
        __asm__ volatile("ic ivau, %0" :: "r"(a));
    __asm__ volatile("dsb ish\nisb");
}

#define CODE_CACHE_SIZE (8u << 20)
static uint8_t *code_cache;

static dbt_ctx *make_ctx_size(uint8_t *mem, uint64_t guest_size) {
    if (!code_cache) code_cache = plat_mmap_exec(CODE_CACHE_SIZE);
    dbt_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.guest_mem = mem;
    cfg.guest_base = GUEST_BASE;
    cfg.guest_size = guest_size;
    cfg.code_cache = code_cache;
    cfg.code_cache_size = CODE_CACHE_SIZE;
    cfg.icache_flush = icache_flush_cb;
    return dbt_create(&cfg);
}
static dbt_ctx *make_ctx(uint8_t *mem) {
    return make_ctx_size(mem, GUEST_SIZE);
}

static void suite_guests_dbt(void) {
    out_s("== guests via DBT + adapter, full-state vs interpreter ==\n");
    int pass = 0;
    for (int i = 0; i < guest_count; i++) {
        const guest_desc *g = &guests[i];
        dbt_state ist; uint64_t insns;
        dbt_trap_kind it = run_interp(g, &ist, &insns);
        uint64_t isum = mem_checksum(guest_mem, GUEST_SIZE);
        memcpy(guest_mem2, guest_mem, GUEST_SIZE); /* save interp memory */

        /* DBT leg on fresh memory */
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, g->data, g->len);
        dbt_ctx *ctx = make_ctx(guest_mem);
        setup_state(dbt_get_state(ctx));
        dbt_trap_kind dt = dbt_run(ctx, 0);
        dbt_state dst = *dbt_get_state(ctx);
        dbt_stats stats; dbt_get_stats(ctx, &stats);
        const char *field = "";
        bool ok = dt == it && states_equal(&ist, &dst, &field) &&
                  mem_checksum(guest_mem, GUEST_SIZE) == isum;
        check(ok, "guests-dbt", g->name, field);
        out_s(ok ? "pass " : "FAIL ");
        out_s(g->name);
        out_s(" trap="); out_s(trap_name(dt));
        out_s(" blocks="); out_dec(stats.blocks_translated);
        out_s(" chain_patches="); out_dec(stats.chain_patches);
        out_s(" dispatch="); out_dec(stats.dispatcher_entries);
        if (!ok) {
            out_s(" field="); out_s(field);
            out_s(" interp pc="); out_hex(ist.pc);
            out_s(" dbt pc="); out_hex(dst.pc);
            out_s(" interp x0="); out_hex(ist.x[0]);
            out_s(" dbt x0="); out_hex(dst.x[0]);
        }
        out_nl();
        dbt_destroy(ctx);

        /* Adapter leg: dbt_interp_run through the core ctx */
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, g->data, g->len);
        ctx = make_ctx(guest_mem);
        setup_state(dbt_get_state(ctx));
        dbt_trap_kind at = dbt_interp_run(ctx, 200000000ull);
        dbt_state ast = *dbt_get_state(ctx);
        bool aok = at == it && states_equal(&ist, &ast, &field) &&
                   memcmp(guest_mem, guest_mem2, GUEST_SIZE) == 0;
        check(aok, "guests-adapter", g->name, field);
        if (!aok) {
            out_s("FAIL adapter "); out_s(g->name);
            out_s(" trap="); out_s(trap_name(at));
            out_s(" field="); out_s(field); out_nl();
        }
        dbt_destroy(ctx);
        if (ok && aok) pass++;
    }
    out_s("guests-dbt+adapter: "); out_dec(pass); out_s("/");
    out_dec(guest_count); out_s(" pass\n");
}


/* ---------------- tier-2 loop regalloc differential suite ------- */
/* Hand-encoded guest programs: hot unpinned x14-x21 loop body,
 * displaced live-through sentinels in x0-x13, epilogue sums every
 * register. Interp is the oracle; full state + memory compared.
 * Covers design sec7: side/fallthrough/budget exits, late first-
 * taken self exit (unchained-stub canonicalize regression), fault
 * + mem-slow in loop, SMC own/foreign, indirect/PIC/foreign entry,
 * nested loops, W-write zero-extension, zero/one iteration. */
typedef struct { uint32_t code[512]; int n; } lprog;
static void le(lprog *p, uint32_t w) { p->code[p->n++] = w; }
static uint32_t l_movz(int rd, int imm, int shift) {
    return 0xD2800000u | ((uint32_t)(shift / 16) << 21) |
           ((uint32_t)imm << 5) | (uint32_t)rd;
}
static uint32_t l_movk(int rd, int imm, int shift) {
    return 0xF2800000u | ((uint32_t)(shift / 16) << 21) |
           ((uint32_t)imm << 5) | (uint32_t)rd;
}
static uint32_t l_addi(int rd, int rn, int imm) {
    return 0x91000000u | ((uint32_t)imm << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t l_subi(int rd, int rn, int imm) {
    return 0xD1000000u | ((uint32_t)imm << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t l_cmpi(int rn, int imm) {
    return 0xF1000000u | ((uint32_t)imm << 10) | ((uint32_t)rn << 5) | 31u;
}
static uint32_t l_addr(int rd, int rn, int rm) {
    return 0x8B000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t l_b(int off) { return 0x14000000u | ((uint32_t)off & 0x3FFFFFFu); }
static uint32_t l_bcond(int cond, int off) {
    return 0x54000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (uint32_t)cond;
}
static uint32_t l_cbnz(int rt, int off) {
    return 0xB5000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (uint32_t)rt;
}
static uint32_t l_cbz(int rt, int off) {
    return 0xB4000000u | (((uint32_t)off & 0x7FFFFu) << 5) | (uint32_t)rt;
}
static uint32_t l_ldr(int rd, int rn, int off) {
    return 0xF9400000u | ((uint32_t)(off / 8) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t l_str(int rd, int rn, int off) {
    return 0xF9000000u | ((uint32_t)(off / 8) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t l_strw(int rd, int rn, int off) {
    return 0xB9000000u | ((uint32_t)(off / 4) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
#define L_SVC 0xD4000001u
#define L_NOP 0xD503201Fu
/* setup: sentinels x0-x13, hot x14-x21 (x20 near W wrap), counter
 * x22, scratch ptr x24; branch over a pad so the loop block head
 * is its own block. Returns head index. */
static int l_setup(lprog *p, int counter) {
    for (int i = 0; i < 14; i++) le(p, l_movz(i, 0x1000 + i * 0x111, 0));
    for (int i = 14; i < 22; i++) le(p, l_movz(i, i, 0));
    le(p, l_movz(20, 0xFFF0, 0)); le(p, l_movk(20, 0xFFFF, 16));
    le(p, l_movz(22, counter, 0));
    le(p, l_movz(24, 0x0000, 0)); le(p, l_movk(24, 0x1001, 16));
    le(p, l_movz(25, 0, 0)); le(p, l_movz(26, 0, 0));
    le(p, l_b(2)); le(p, L_NOP);
    return p->n;
}
static void l_hot_body(lprog *p) {
    for (int k = 0; k < 2; k++) {
        le(p, l_addr(14, 14, 15)); le(p, l_addi(15, 15, 1));
        le(p, l_addr(16, 16, 17)); le(p, l_addi(17, 17, 2));
        le(p, l_addr(18, 18, 19)); le(p, l_addi(19, 19, 3));
        le(p, 0x11000400u | (20u << 5) | 20u); /* add w20,w20,#1 */
        le(p, l_addr(21, 21, 14));
    }
}
static void l_epi(lprog *p) {
    for (int i = 1; i < 22; i++) le(p, l_addr(0, 0, i));
    le(p, L_SVC);
}
static uint64_t loop_memsum(const uint8_t *m) {
    /* code + scratch + last 64K (mem-slow window); full 16MB
     * checksum under qemu would dominate the suite. */
    return mem_checksum(m, 0x20000) ^
           mem_checksum(m + GUEST_SIZE - 0x10000, 0x10000);
}
static void loop_case_impl(const char *name, lprog *p, int min_versions,
                           int min_remaps, int min_proofs,
                           int min_demote, int max_demote,
                           uint64_t guest_size) {
    memset(guest_mem, 0, 0x20000);
    memset(guest_mem + GUEST_SIZE - 0x10000, 0, 0x10000);
    memcpy(guest_mem, p->code, p->n * 4);
    interp_ctx c;
    interp_init(&c, guest_mem, GUEST_BASE, guest_size);
    setup_state(&c.st);
    dbt_trap_kind it = interp_run(&c, 10000000ull);
    uint64_t isum = loop_memsum(guest_mem);
    memset(guest_mem2, 0, 0x20000);
    memset(guest_mem2 + GUEST_SIZE - 0x10000, 0, 0x10000);
    memcpy(guest_mem2, p->code, p->n * 4);
    dbt_ctx *ctx = make_ctx_size(guest_mem2, guest_size);
    setup_state(dbt_get_state(ctx));
    dbt_trap_kind dt = dbt_run(ctx, 0);
    dbt_stats stats; dbt_get_stats(ctx, &stats);
    const char *field = "";
    bool ok = dt == it && states_equal(&c.st, dbt_get_state(ctx), &field) &&
              (it != DBT_TRAP_MEM_FAULT ||
               dbt_get_state(ctx)->fault_addr == c.st.fault_addr) &&
              loop_memsum(guest_mem2) == isum &&
              (int)stats.loop_versions >= min_versions &&
              (int)stats.loop_remaps >= min_remaps &&
              (int)stats.loop_proof_bases >= min_proofs &&
              (int)stats.loop_guard_demotions >= min_demote &&
              (int)stats.loop_guard_demotions <= max_demote;
    check(ok, "loop", name, field);
    out_s(ok ? "pass " : "FAIL "); out_s(name);
    out_s(" trap="); out_s(trap_name(dt));
    out_s(" loop_versions="); out_dec(stats.loop_versions);
    out_s(" remaps="); out_dec(stats.loop_remaps);
    out_s(" rejected="); out_dec(stats.loop_rejected);
    out_s(" shuffle="); out_dec(stats.loop_shuffle_insns);
    out_s(" proofs="); out_dec(stats.loop_proof_bases);
    out_s(" demote="); out_dec(stats.loop_guard_demotions);
    if (!ok) {
        out_s(" field="); out_s(field);
        out_s(" interp pc="); out_hex(c.st.pc);
        out_s(" dbt pc="); out_hex(dbt_get_state(ctx)->pc);
        out_s(" interp x0="); out_hex(c.st.x[0]);
        out_s(" dbt x0="); out_hex(dbt_get_state(ctx)->x[0]);
        out_s(" interp x14="); out_hex(c.st.x[14]);
        out_s(" dbt x14="); out_hex(dbt_get_state(ctx)->x[14]);
        out_s(" ifault="); out_hex(c.st.fault_addr);
        out_s(" dfault="); out_hex(dbt_get_state(ctx)->fault_addr);
        out_s(" isum="); out_hex(isum);
        out_s(" dsum="); out_hex(loop_memsum(guest_mem2));
    }
    out_nl();
    dbt_destroy(ctx);
}
static void loop_case(const char *name, lprog *p, int min_versions,
                      int min_remaps) {
    loop_case_impl(name, p, min_versions, min_remaps, 0, 0, 999,
                   GUEST_SIZE);
}
static void loop_proof_case(const char *name, lprog *p,
                            int min_proofs, int min_demote,
                            int max_demote) {
    loop_case_impl(name, p, 1, 0, min_proofs, min_demote, max_demote,
                   GUEST_SIZE);
}
static void suite_loop(void) {
    out_s("== loop regalloc differential (interp oracle) ==\n");
    lprog p;
    /* basic: displaced live-through + remapped after fallthrough
     * exit + W-write zero-extension (x20 wraps). */
    p.n = 0; int head = l_setup(&p, 50); l_hot_body(&p);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    loop_case("basic_displaced_remapped_wwrite", &p, 1, 1);
    /* side exit mid-loop (merged conditional, taken path). */
    p.n = 0; head = l_setup(&p, 50); l_hot_body(&p);
    le(&p, l_cmpi(22, 25)); int side_br = p.n; le(&p, l_bcond(0, 0));
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    int side = p.n; p.code[side_br] = l_bcond(0, side - side_br);
    l_epi(&p);
    loop_case("side_exit", &p, 1, 1);
    /* late first-taken self exit: b.lo self taken only once the
     * counter drops below 10, long after the loop version and the
     * cbnz chain exist. Regression for unchained-stub
     * canonicalize (sieve/matmul bug). */
    p.n = 0; head = l_setup(&p, 60); l_hot_body(&p);
    le(&p, l_subi(22, 22, 1));
    int zguard = p.n; le(&p, l_cbz(22, 0)); /* exit when done */
    le(&p, l_cmpi(22, 10));
    le(&p, l_bcond(3, head - p.n)); /* b.lo head, first taken late */
    le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP);
    p.code[zguard] = l_cbz(22, p.n - zguard);
    l_epi(&p);
    loop_case("late_first_taken_self_exit", &p, 1, 1);
    /* faulting load in loop with dirty remapped regs. */
    p.n = 0; head = l_setup(&p, 50);
    le(&p, l_movz(24, 0x0000, 0)); le(&p, l_movk(24, 0x2000, 16));
    /* head must be after ptr setup: rebuild with head here */
    p.n = 0; head = l_setup(&p, 50); l_hot_body(&p);
    le(&p, l_cmpi(22, 40)); int skip_br = p.n; le(&p, l_bcond(1, 0));
    /* x24 still scratch; make fault via x25 = bad addr from setup
     * is 0 -> load [x25] faults at 0. */
    le(&p, l_ldr(23, 25, 0));
    p.code[skip_br] = l_bcond(1, p.n - skip_br);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    loop_case("fault_in_loop_dirty_remapped", &p, 1, 1);
    /* mem-slow: load/store in last 64B of guest window. x24 set
     * in setup to scratch; loop body uses x25 as end-8 pointer
     * formed by adr-free movz/movk in a pre-head block is not
     * possible (mentions), so form it in body once per iter via
     * movz/movk (x25 mentions keep it out of displaced set). */
    p.n = 0; head = l_setup(&p, 40); l_hot_body(&p);
    le(&p, l_movz(25, 0xFFF8, 0)); le(&p, l_movk(25, 0x10FF, 16));
    le(&p, l_ldr(23, 25, 0)); le(&p, l_addi(23, 23, 1));
    le(&p, l_str(23, 25, 0));
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    loop_case("mem_slow_last64", &p, 1, 1);
    /* SMC own body: at counter 45 store add x14,x14,#7 over the
     * first body insn (add x14,x14,x15). x24/x25 formed in body. */
    p.n = 0; head = l_setup(&p, 50); l_hot_body(&p);
    le(&p, l_cmpi(22, 45)); skip_br = p.n; le(&p, l_bcond(1, 0));
    le(&p, l_movz(24, (int)((GUEST_BASE + (uint64_t)head * 4) & 0xFFFF), 0));
    le(&p, l_movk(24, (int)(((GUEST_BASE + (uint64_t)head * 4) >> 16) & 0xFFFF), 16));
    le(&p, l_movz(25, (int)(l_addi(14, 14, 7) & 0xFFFF), 0));
    le(&p, l_movk(25, (int)(l_addi(14, 14, 7) >> 16), 16));
    le(&p, l_strw(25, 24, 0));
    p.code[skip_br] = l_bcond(1, p.n - skip_br);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    loop_case("smc_own_body", &p, 1, 1);
    /* SMC foreign + re-entry: after first loop exit, another
     * block patches the body and re-enters; loop version must be
     * re-earned with identical results. */
    p.n = 0; head = l_setup(&p, 30); l_hot_body(&p);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP);
    le(&p, l_cmpi(26, 0)); int epi_br = p.n; le(&p, l_bcond(1, 0));
    le(&p, l_movz(26, 1, 0));
    le(&p, l_movz(24, (int)((GUEST_BASE + (uint64_t)head * 4) & 0xFFFF), 0));
    le(&p, l_movk(24, (int)(((GUEST_BASE + (uint64_t)head * 4) >> 16) & 0xFFFF), 16));
    le(&p, l_movz(25, (int)(l_addi(14, 14, 7) & 0xFFFF), 0));
    le(&p, l_movk(25, (int)(l_addi(14, 14, 7) >> 16), 16));
    le(&p, l_strw(25, 24, 0));
    le(&p, l_movz(22, 20, 0));
    le(&p, l_b(head - p.n));
    int epi_at = p.n; p.code[epi_br] = l_bcond(1, epi_at - epi_br);
    l_epi(&p);
    loop_case("smc_foreign_reearn", &p, 1, 1);
    /* entry routes: foreign b, indirect br, PIC ret to head,
     * each after the loop version exists. Phase in x26. */
    p.n = 0; head = l_setup(&p, 30);
    le(&p, l_movz(24, (int)((GUEST_BASE + (uint64_t)(head + 2) * 4) & 0xFFFF), 0));
    le(&p, l_movk(24, (int)(((GUEST_BASE + (uint64_t)(head + 2) * 4) >> 16) & 0xFFFF), 16));
    le(&p, l_b(2)); le(&p, L_NOP);
    head = p.n; l_hot_body(&p);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP);
    le(&p, l_addi(26, 26, 1)); le(&p, l_movz(22, 20, 0));
    le(&p, l_cmpi(26, 1)); int br1 = p.n; le(&p, l_bcond(0, 0));
    le(&p, l_cmpi(26, 2)); int br2 = p.n; le(&p, l_bcond(0, 0));
    le(&p, l_cmpi(26, 3)); int br3 = p.n; le(&p, l_bcond(0, 0));
    le(&p, l_b(head - p.n)); /* foreign chain entry */
    int do_br = p.n; p.code[br1] = l_bcond(0, do_br - br1);
    le(&p, 0xD61F0300u); /* br x24 */
    int do_ret = p.n; p.code[br2] = l_bcond(0, do_ret - br2);
    le(&p, l_addr(30, 24, 31)); /* mov x30, x24 (add x30,x24,xzr) */
    le(&p, 0xD65F03C0u); /* ret */
    int do_epi = p.n; p.code[br3] = l_bcond(0, do_epi - br3);
    l_epi(&p);
    loop_case("entry_foreign_br_ret", &p, 1, 1);
    /* nested loops: inner earns a loop version inside outer. */
    p.n = 0; head = l_setup(&p, 6);
    int outer = p.n;
    le(&p, l_movz(23, 30, 0)); le(&p, l_b(2)); le(&p, L_NOP);
    int inner = p.n; l_hot_body(&p);
    le(&p, l_subi(23, 23, 1)); le(&p, l_cbnz(23, inner - p.n));
    le(&p, l_b(2)); le(&p, L_NOP);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, outer - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    loop_case("nested_loops", &p, 1, 1);
    /* zero and one iteration. */
    p.n = 0; head = l_setup(&p, 0);
    le(&p, l_cbz(22, 0)); int zbr = p.n - 1;
    l_hot_body(&p);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head + 1 - p.n));
    le(&p, l_b(2)); le(&p, L_NOP);
    p.code[zbr] = l_cbz(22, p.n - zbr); l_epi(&p);
    loop_case("zero_iteration", &p, 0, 0);
    p.n = 0; head = l_setup(&p, 1); l_hot_body(&p);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    loop_case("one_iteration", &p, 0, 0);
    /* DP3 scratch pressure around carried cache slots. */
    p.n = 0; head = l_setup(&p, 40); l_hot_body(&p);
    le(&p, 0x9B1A1B17u); /* madd x23, x24, x26, x27-ish */
    le(&p, 0x9B181B38u); /* madd x24, x25, x24, x28-ish */
    le(&p, l_addr(14, 14, 23));
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    loop_case("dp3_pressure", &p, 1, 1);

    /* ---- build 19 loop-carried mem proofs ---- */
    /* invariant-base store+load (x24 scratch, never written in
     * body): guard at entry, checks skipped per iteration. */
    p.n = 0; head = l_setup(&p, 50); l_hot_body(&p);
    le(&p, 0x910006F7u); /* add x23, x23, #1 */
    le(&p, 0xF9000317u); /* str x23, [x24] */
    le(&p, 0xF9400317u); /* ldr x23, [x24] */
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    loop_proof_case("proof_invariant_store_load", &p, 1, 0, 0);
    /* re-entry with a changed (valid) base: guard rechecks. */
    p.n = 0; head = l_setup(&p, 30); l_hot_body(&p);
    le(&p, 0x910006F7u); le(&p, 0xF9000317u); le(&p, 0xF9400317u);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP);
    le(&p, l_cmpi(26, 0)); int pbr = p.n; le(&p, l_bcond(1, 0));
    le(&p, l_movz(26, 1, 0));
    le(&p, l_addi(24, 24, 256)); /* base moves, still valid */
    le(&p, l_movz(22, 20, 0));
    le(&p, l_b(head - p.n));
    p.code[pbr] = l_bcond(1, p.n - pbr); l_epi(&p);
    loop_proof_case("proof_reentry_changed_base", &p, 1, 0, 0);
    /* guard demote -> precise fault: second entry base = 0. */
    p.n = 0; head = l_setup(&p, 30); l_hot_body(&p);
    le(&p, 0x910006F7u); le(&p, 0xF9000317u); le(&p, 0xF9400317u);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP);
    le(&p, l_cmpi(26, 0)); pbr = p.n; le(&p, l_bcond(1, 0));
    le(&p, l_movz(26, 1, 0));
    le(&p, l_movz(24, 0, 0)); /* base invalid on re-entry */
    le(&p, l_movz(22, 20, 0));
    le(&p, l_b(head - p.n));
    p.code[pbr] = l_bcond(1, p.n - pbr); l_epi(&p);
    loop_proof_case("proof_guard_demote_fault", &p, 1, 1, 1);
    /* guard demote, access never reached (zero-trip re-entry):
     * no fault, exactly as interp. */
    p.n = 0; head = l_setup(&p, 30);
    int zcbz = p.n; le(&p, l_cbz(22, 0));
    l_hot_body(&p);
    le(&p, 0x910006F7u); le(&p, 0xF9000317u); le(&p, 0xF9400317u);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    int zexit = p.n; le(&p, l_b(2)); le(&p, L_NOP);
    p.code[zcbz] = l_cbz(22, zexit - zcbz);
    le(&p, l_cmpi(26, 0)); pbr = p.n; le(&p, l_bcond(1, 0));
    le(&p, l_movz(26, 1, 0));
    le(&p, l_movz(24, 0, 0));
    le(&p, l_movz(22, 0, 0)); /* zero-trip */
    le(&p, l_b(head - p.n));
    p.code[pbr] = l_bcond(1, p.n - pbr); l_epi(&p);
    loop_proof_case("proof_guard_demote_never_reached", &p, 1, 1, 1);
    /* guard demote on SMC overlap: second entry stores the
     * body's first insn encoding over itself (same value), so
     * SMC invalidation + retranslation must reproduce interp. */
    p.n = 0; head = l_setup(&p, 30); l_hot_body(&p);
    le(&p, 0xB9000317u); /* str w23, [x24] */
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP);
    le(&p, l_cmpi(26, 0)); pbr = p.n; le(&p, l_bcond(1, 0));
    le(&p, l_movz(26, 1, 0));
    le(&p, l_movz(24, (int)((GUEST_BASE + (uint64_t)head * 4) & 0xFFFF), 0));
    le(&p, l_movk(24, (int)(((GUEST_BASE + (uint64_t)head * 4) >> 16) & 0xFFFF), 16));
    le(&p, l_movz(23, (int)(l_addr(14, 14, 15) & 0xFFFF), 0));
    le(&p, l_movk(23, (int)(l_addr(14, 14, 15) >> 16), 16));
    le(&p, l_movz(22, 5, 0));
    le(&p, l_b(head - p.n));
    p.code[pbr] = l_bcond(1, p.n - pbr); l_epi(&p);
    loop_proof_case("proof_guard_demote_smc_overlap", &p, 1, 1, 1);
    /* near-end invariant base (last 8B): guard proves it, no
     * mem-slow replay, exact semantics. */
    p.n = 0; head = l_setup(&p, 40);
    le(&p, l_movz(24, 0xFFF8, 0)); le(&p, l_movk(24, 0x10FF, 16));
    le(&p, l_b(2)); le(&p, L_NOP); head = p.n; l_hot_body(&p);
    le(&p, 0x910006F7u); le(&p, 0xF9000317u); le(&p, 0xF9400317u);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    loop_proof_case("proof_near_end_base", &p, 1, 0, 0);
    /* SP-invariant base. */
    p.n = 0; head = l_setup(&p, 40); l_hot_body(&p);
    le(&p, 0x910006F7u);
    le(&p, 0xF90003F7u); /* str x23, [sp] */
    le(&p, 0xF94003F7u); /* ldr x23, [sp] */
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    loop_proof_case("proof_sp_base", &p, 1, 0, 0);
    /* non-pow2 guest size: cmp-form guard path. */
    p.n = 0; head = l_setup(&p, 40); l_hot_body(&p);
    le(&p, 0x910006F7u); le(&p, 0xF9000317u); le(&p, 0xF9400317u);
    le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
    le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
    loop_case_impl("proof_nonpow2_size", &p, 1, 0, 1, 0, 0, 0xC00000ull);
    /* budget exhaustion mid proof-loop: exact PC + state, resume. */
    {
        p.n = 0; head = l_setup(&p, 500); l_hot_body(&p);
        le(&p, 0x910006F7u); le(&p, 0xF9000317u); le(&p, 0xF9400317u);
        le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
        le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
        memset(guest_mem2, 0, 0x20000);
        memset(guest_mem2 + GUEST_SIZE - 0x10000, 0, 0x10000);
        memcpy(guest_mem2, p.code, p.n * 4);
        dbt_ctx *ctx = make_ctx(guest_mem2);
        setup_state(dbt_get_state(ctx));
        dbt_trap_kind dt = dbt_run(ctx, 7);
        dbt_state mid = *dbt_get_state(ctx);
        memset(guest_mem, 0, 0x20000);
        memset(guest_mem + GUEST_SIZE - 0x10000, 0, 0x10000);
        memcpy(guest_mem, p.code, p.n * 4);
        interp_ctx c;
        interp_init(&c, guest_mem, GUEST_BASE, GUEST_SIZE);
        setup_state(&c.st);
        uint64_t head_pc = GUEST_BASE + (uint64_t)head * 4;
        long steps = 0;
        while (!(c.st.pc == head_pc && c.st.x[22] == mid.x[22]) &&
               steps < 1000000) { interp_step(&c); steps++; }
        const char *field = "";
        dbt_stats stats; dbt_get_stats(ctx, &stats);
        bool ok = dt == DBT_TRAP_BUDGET && mid.pc == head_pc &&
                  states_equal(&c.st, &mid, &field) &&
                  stats.loop_proof_bases >= 1;
        check(ok, "loop", "proof_budget_exit_mid_state", field);
        out_s(ok ? "pass " : "FAIL ");
        out_s("proof_budget_exit_mid_state pc="); out_hex(mid.pc);
        out_s(" x22="); out_dec(mid.x[22]);
        out_s(" proofs="); out_dec(stats.loop_proof_bases);
        out_s(" field="); out_s(field); out_nl();
        dt = dbt_run(ctx, 0);
        dbt_trap_kind it = interp_run(&c, 10000000ull);
        ok = dt == it && states_equal(&c.st, dbt_get_state(ctx), &field) &&
             loop_memsum(guest_mem2) == loop_memsum(guest_mem);
        check(ok, "loop", "proof_budget_resume_to_completion", field);
        out_s(ok ? "pass " : "FAIL ");
        out_s("proof_budget_resume_to_completion field=");
        out_s(field); out_nl();
        dbt_destroy(ctx);
    }
    /* budget exhaustion mid-loop: exact PC + full state vs interp
     * stepped to the same head/counter, then run to completion. */
    {
        p.n = 0; head = l_setup(&p, 500); l_hot_body(&p);
        le(&p, l_subi(22, 22, 1)); le(&p, l_cbnz(22, head - p.n));
        le(&p, l_b(2)); le(&p, L_NOP); l_epi(&p);
        memset(guest_mem2, 0, 0x20000);
        memset(guest_mem2 + GUEST_SIZE - 0x10000, 0, 0x10000);
        memcpy(guest_mem2, p.code, p.n * 4);
        dbt_ctx *ctx = make_ctx(guest_mem2);
        setup_state(dbt_get_state(ctx));
        dbt_trap_kind dt = dbt_run(ctx, 7);
        dbt_state mid = *dbt_get_state(ctx);
        memset(guest_mem, 0, 0x20000);
        memset(guest_mem + GUEST_SIZE - 0x10000, 0, 0x10000);
        memcpy(guest_mem, p.code, p.n * 4);
        interp_ctx c;
        interp_init(&c, guest_mem, GUEST_BASE, GUEST_SIZE);
        setup_state(&c.st);
        uint64_t head_pc = GUEST_BASE + (uint64_t)head * 4;
        long steps = 0;
        while (!(c.st.pc == head_pc && c.st.x[22] == mid.x[22]) &&
               steps < 1000000) { interp_step(&c); steps++; }
        const char *field = "";
        bool ok = dt == DBT_TRAP_BUDGET && mid.pc == head_pc &&
                  states_equal(&c.st, &mid, &field);
        check(ok, "loop", "budget_exit_mid_state", field);
        out_s(ok ? "pass " : "FAIL ");
        out_s("budget_exit_mid_state pc="); out_hex(mid.pc);
        out_s(" x22="); out_dec(mid.x[22]);
        out_s(" field="); out_s(field); out_nl();
        dt = dbt_run(ctx, 0);
        dbt_trap_kind it = interp_run(&c, 10000000ull);
        ok = dt == it && states_equal(&c.st, dbt_get_state(ctx), &field) &&
             loop_memsum(guest_mem2) == loop_memsum(guest_mem);
        check(ok, "loop", "budget_resume_to_completion", field);
        out_s(ok ? "pass " : "FAIL ");
        out_s("budget_resume_to_completion field="); out_s(field); out_nl();
        dbt_destroy(ctx);
    }
}

/* Random ALU sequences: interp vs DBT full state. */
static uint64_t fuzz_rng_state;
static uint64_t fuzz_rand(void) {
    uint64_t z = (fuzz_rng_state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

static void suite_fuzz(int sequences, int seq_len) {
    out_s("== fuzz: random ALU sequences interp vs DBT ==\n");
    fuzz_rng_state = 0xC0FFEE123456789ull;
    int bad = 0;
    for (int s = 0; s < sequences; s++) {
        /* Build a sequence of register ALU ops on x0-x15 + svc exit.
         * Encodings: add/sub/logical shifted, madd, csel, adc/sbc,
         * shifts, mul/div, bitfield, mov-wide, cmp. */
        static uint32_t code[512];
        int n = seq_len;
        for (int i = 0; i < n; i++) {
            unsigned kind = fuzz_rand() % 10;
            unsigned rd = fuzz_rand() % 16, rn = fuzz_rand() % 16,
                     rm = fuzz_rand() % 16;
            uint32_t insn;
            switch (kind) {
            case 0: /* add/sub shifted */
                insn = 0x8B000000u | ((fuzz_rand() & 1) << 30) |
                       ((fuzz_rand() & 1) << 29) | ((fuzz_rand() & 3) << 22) |
                       (rm << 16) | ((fuzz_rand() % 64) << 10) | (rn << 5) | rd;
                if (((insn >> 22) & 3) == 3) insn &= ~(3u << 22);
                break;
            case 1: /* logical shifted */
                insn = 0x8A000000u | ((fuzz_rand() & 3) << 29) |
                       ((fuzz_rand() & 3) << 22) | ((fuzz_rand() & 1) << 21) |
                       (rm << 16) | ((fuzz_rand() % 64) << 10) | (rn << 5) | rd;
                break;
            case 2: /* add/sub imm */
                insn = 0x91000000u | ((fuzz_rand() & 1) << 30) |
                       ((fuzz_rand() & 1) << 29) |
                       ((fuzz_rand() & 0xFFF) << 10) | (rn << 5) | rd;
                break;
            case 3: /* madd/msub */
                insn = 0x9B000000u | (rm << 16) | ((fuzz_rand() & 1) << 15) |
                       ((fuzz_rand() % 16) << 10) | (rn << 5) | rd;
                break;
            case 4: /* csel family */
                insn = 0x9A800000u | ((fuzz_rand() & 1) << 30) | (rm << 16) |
                       ((fuzz_rand() & 0xF) << 12) | ((fuzz_rand() & 1) << 10) |
                       (rn << 5) | rd;
                break;
            case 5: /* adc/sbc */
                insn = 0x9A000000u | ((fuzz_rand() & 1) << 30) |
                       ((fuzz_rand() & 1) << 29) | (rm << 16) | (rn << 5) | rd;
                break;
            case 6: /* dp2: div/shift-var */
                insn = 0x9AC00000u | (rm << 16) |
                       ((2 + fuzz_rand() % 10) << 10) | (rn << 5) | rd;
                if (((insn >> 10) & 0x3F) > 0x0B)
                    insn = (insn & ~(0x3Fu << 10)) | (0x08u << 10);
                break;
            case 7: /* bitfield ubfm/sbfm */
                insn = 0xD3400000u | ((fuzz_rand() & 1) << 30) |
                       ((fuzz_rand() % 64) << 16) | ((fuzz_rand() % 64) << 10) |
                       (rn << 5) | rd;
                break;
            case 8: /* mov wide */
                insn = 0xD2800000u | ((fuzz_rand() & 1) << 30) |
                       ((fuzz_rand() & 3) << 21) |
                       ((fuzz_rand() & 0xFFFF) << 5) | rd;
                if (((insn >> 29) & 3) == 1) insn |= 2u << 29;
                break;
            default: /* logical imm (valid bitmask: use 0xff.. patterns) */
                insn = 0xB2400000u | ((fuzz_rand() & 1) << 29) |
                       (1u << 22) | ((fuzz_rand() % 64) << 16) |
                       ((fuzz_rand() % 63) << 10) | (rn << 5) | rd;
                break;
            }
            code[i] = insn;
        }
        code[n] = 0xD4000001u; /* svc #0 */
        /* interp */
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, code, (n + 1) * 4);
        interp_ctx c;
        interp_init(&c, guest_mem, GUEST_BASE, GUEST_SIZE);
        setup_state(&c.st);
        for (int r = 0; r < 16; r++) c.st.x[r] = fuzz_rand();
        uint64_t init_regs[16];
        memcpy(init_regs, c.st.x, sizeof(init_regs));
        c.st.nzcv = (fuzz_rand() & 0xF) << 28;
        uint64_t init_nzcv = c.st.nzcv;
        dbt_trap_kind it = interp_run(&c, 1000000);
        /* dbt */
        memset(guest_mem2, 0, GUEST_SIZE);
        memcpy(guest_mem2, code, (n + 1) * 4);
        dbt_ctx *ctx = make_ctx(guest_mem2);
        setup_state(dbt_get_state(ctx));
        memcpy(dbt_get_state(ctx)->x, init_regs, sizeof(init_regs));
        dbt_get_state(ctx)->nzcv = init_nzcv;
        dbt_trap_kind dt = dbt_run(ctx, 0);
        const char *field = "";
        bool ok = it == dt && states_equal(&c.st, dbt_get_state(ctx), &field);
        checks++;
        if (!ok) {
            bad++; failures++;
            out_s("FAIL fuzz seq="); out_dec(s);
            out_s(" field="); out_s(field);
            out_s(" interp trap="); out_s(trap_name(it));
            out_s(" dbt trap="); out_s(trap_name(dt));
            out_s(" pc="); out_hex(c.st.pc);
            out_nl();
            if (bad >= 5) { dbt_destroy(ctx); break; }
        }
        dbt_destroy(ctx);
    }
    out_s("fuzz: "); out_dec(sequences - bad); out_s("/");
    out_dec(sequences); out_s(" sequences match\n");
}
#endif /* HAVE_CORE && __aarch64__ */

/* ---------------- native leg ---------------- */
#ifdef __aarch64__
/* Call guest blob natively, preserving callee-saved regs. Guest exits
 * via svc (returns -ENOSYS under Linux/qem) then ret. */
static uint64_t native_call(const uint8_t *blob, size_t len,
                            uint8_t *scratch, uint64_t scratch_size) {
    uint8_t *code = plat_mmap_exec(65536);
    memcpy(code, blob, len);
    {
        uintptr_t start = (uintptr_t)code & ~63ull;
        for (uintptr_t a = start; a < (uintptr_t)code + len; a += 64)
            __asm__ volatile("dc cvau, %0" :: "r"(a));
        __asm__ volatile("dsb ish");
        for (uintptr_t a = start; a < (uintptr_t)code + len; a += 64)
            __asm__ volatile("ic ivau, %0" :: "r"(a));
        __asm__ volatile("dsb ish\nisb");
    }
    uint64_t result;
    register uint64_t x0 __asm__("x0") = (uint64_t)scratch;
    register uint64_t x1 __asm__("x1") = scratch_size;
    register uint64_t x16 __asm__("x16") = (uint64_t)code;
    __asm__ volatile(
        "stp x19, x20, [sp, #-176]!\n"
        "stp x21, x22, [sp, #16]\n"
        "stp x23, x24, [sp, #32]\n"
        "stp x25, x26, [sp, #48]\n"
        "stp x27, x28, [sp, #64]\n"
        "stp x29, x30, [sp, #80]\n"
        "str x18, [sp, #96]\n"
        "stp d8, d9, [sp, #112]\n"
        "stp d10, d11, [sp, #128]\n"
        "stp d12, d13, [sp, #144]\n"
        "stp d14, d15, [sp, #160]\n"
        "blr x16\n"
        "ldp d8, d9, [sp, #112]\n"
        "ldp d10, d11, [sp, #128]\n"
        "ldp d12, d13, [sp, #144]\n"
        "ldp d14, d15, [sp, #160]\n"
        "ldr x18, [sp, #96]\n"
        "ldp x21, x22, [sp, #16]\n"
        "ldp x23, x24, [sp, #32]\n"
        "ldp x25, x26, [sp, #48]\n"
        "ldp x27, x28, [sp, #64]\n"
        "ldp x29, x30, [sp, #80]\n"
        "ldp x19, x20, [sp], #176\n"
        : "+r"(x0)
        : "r"(x1), "r"(x16)
        : "x2","x3","x4","x5","x6","x7","x8","x9","x10","x11","x12",
          "x13","x14","x15","x17","x18","memory","cc",
          "v0","v1","v2","v3","v4","v5","v6","v7",
          "v16","v17","v18","v19","v20","v21","v22","v23",
          "v24","v25","v26","v27","v28","v29","v30","v31");
    result = x0;
    return result;
}

static void suite_native(void) {
    out_s("== guests native (direct execution) ==\n");
    static uint8_t scratch[SCRATCH_SIZE];
    int pass = 0, total = 0;
    for (int i = 0; i < guest_count; i++) {
        const guest_desc *g = &guests[i];
        if (!g->native_ok) continue;
        if (g_filter && strcmp(g_filter, g->name)) continue;
        total++;
        memset(scratch, 0, sizeof(scratch));
        out_s("  native "); out_s(g->name); out_nl();
        uint64_t r = native_call(g->data, g->len, scratch, SCRATCH_SIZE);
        uint64_t scratch_result;
        memcpy(&scratch_result, scratch, 8);
        bool ok = r == g->expected_x0 && scratch_result == g->expected_x0;
        check(ok, "guests-native", g->name, "x0 mismatch");
        out_s(ok ? "pass " : "FAIL ");
        out_s(g->name);
        out_s(" x0="); out_hex(r);
        out_nl();
        if (ok) pass++;
    }
    out_s("guests-native: "); out_dec(pass); out_s("/");
    out_dec(total); out_s(" pass\n");
}
#endif /* __aarch64__ */

int harness_main(int argc, char **argv) {
    const char *only = argc > 1 ? argv[1] : NULL;
    if (argc > 2) g_filter = argv[2];
    bool want_unit = !only || !strcmp(only, "unit");
    bool want_guests = !only || !strcmp(only, "guests");
    bool want_random = !only || !strcmp(only, "random");
    bool want_dbt = !only || !strcmp(only, "dbt");
    bool want_native = !only || !strcmp(only, "native");
    bool want_fuzz = !only || !strcmp(only, "fuzz");
    bool want_loop = only && !strcmp(only, "loop");
    if (want_unit) suite_unit();
    if (want_guests) suite_guests_interp();
#ifdef HAVE_RANDOM
    if (want_random) suite_random();
#else
    if (want_random && only) out_s("random: no vectors generated\n");
#endif
#if defined(HAVE_CORE) && defined(__aarch64__)
    if (want_dbt) suite_guests_dbt();
    if (want_fuzz) suite_fuzz(1000, 200);
    if (want_loop) suite_loop();
#else
    if (want_dbt && only) out_s("dbt: core/aarch64 not available in this build\n");
    if (want_fuzz && only) out_s("fuzz: core/aarch64 not available in this build\n");
#endif
#ifdef __aarch64__
    if (want_native) suite_native();
#else
    if (want_native && only) out_s("native: not an aarch64 build\n");
#endif
    out_s("TOTAL: "); out_dec(checks - failures); out_s("/");
    out_dec(checks); out_s(" checks pass, ");
    out_dec(failures); out_s(" failures\n");
    return failures > 125 ? 125 : failures;
}

#ifdef FREESTANDING
/* Bump allocator for the translator core (malloc/calloc/free). */
static uint8_t *arena;
static size_t arena_used;
#define ARENA_SIZE (256u << 20)
void *malloc(size_t n) {
    if (!arena) arena = plat_mmap_exec(ARENA_SIZE);
    n = (n + 15) & ~15ull;
    if (arena_used + n > ARENA_SIZE) return NULL;
    void *p = arena + arena_used;
    arena_used += n;
    return p;
}
void *calloc(size_t a, size_t b) {
    void *p = malloc(a * b);
    if (p) memset(p, 0, a * b);
    return p;
}
void free(void *p) { (void)p; }
void __clear_cache(void *start, void *end) {
    uintptr_t s = (uintptr_t)start & ~63ull;
    for (uintptr_t a = s; a < (uintptr_t)end; a += 64)
        __asm__ volatile("dc cvau, %0" :: "r"(a));
    __asm__ volatile("dsb ish");
    for (uintptr_t a = s; a < (uintptr_t)end; a += 64)
        __asm__ volatile("ic ivau, %0" :: "r"(a));
    __asm__ volatile("dsb ish\nisb");
}

__attribute__((naked)) void _start(void) {
    /* sp -> argc, argv[0], argv[1], ... (Linux initial stack) */
    __asm__ volatile(
        "mov x0, sp\n"
        "bl freestanding_main\n"
        "mov x8, #93\n"
        "svc #0\n");
}
int freestanding_main(long *stack) {
    int argc = (int)stack[0];
    char **argv = (char **)(stack + 1);
    return harness_main(argc, argv);
}
#else
int main(int argc, char **argv) { return harness_main(argc, argv); }
#endif
