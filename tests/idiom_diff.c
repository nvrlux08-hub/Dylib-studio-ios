/* LazyDBT NEON idiom differential test suite (build 8 lane).
 *
 * AArch64 nostdlib static binary, run under qemu-aarch64-static (or
 * native ARM64). Each case places one idiom-shaped guest loop in
 * guest RAM, runs it under LazyDBT (tier-2 re-optimization triggered
 * by a warmup run of the same code so the idiom guards are entered
 * directly) and under the reference interpreter oracle on an
 * identical memory image, then compares trap kind, pc, fault_addr,
 * x0-x30, sp, nzcv, v0-v31 and the full guest memory image.
 *
 * Matrix (docs/neon-idioms.md section 8): trip counts around chunk
 * boundaries, alignment offsets 0-15, overlap shifts, bounds
 * straddle at window edge (exact fault pc/addr, partial effects),
 * SMC code-page overlap for stores, finite budget (idiom must not
 * engage), NZCV live-in (fault before first flag def) / live-out,
 * corrupted CRC table fallback, invalidation + retranslation,
 * guard-failure scalar replay, register-aliasing shapes that must
 * NOT match (written reg aliasing an invariant / SP roles).
 *
 * Build/run: tests/run_idiom_tests.sh
 */
#include "dbt.h"
#include "dbt_interp.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ---- minimal libc (same pattern as src/dbt_smoke.c) ---- */
static uint8_t heap[16 << 20];
static size_t heap_used;
void *malloc(size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (heap_used + n > sizeof heap) return NULL;
    void *p = heap + heap_used;
    heap_used += n;
    return p;
}
void *calloc(size_t a, size_t b) {
    void *p = malloc(a * b);
    if (p) for (size_t i = 0; i < a * b; i++) ((uint8_t *)p)[i] = 0;
    return p;
}
void free(void *p) { (void)p; }
void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *dd = d; const uint8_t *ss = s;
    for (size_t i = 0; i < n; i++) dd[i] = ss[i];
    return d;
}
void *memset(void *d, int c, size_t n) {
    uint8_t *dd = d;
    for (size_t i = 0; i < n; i++) dd[i] = (uint8_t)c;
    return d;
}
void *memmove(void *d, const void *s, size_t n) {
    uint8_t *dd = d; const uint8_t *ss = s;
    if (dd < ss) for (size_t i = 0; i < n; i++) dd[i] = ss[i];
    else for (size_t i = n; i > 0; i--) dd[i - 1] = ss[i - 1];
    return d;
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
void __clear_cache(void *begin, void *end) {
    (void)begin; (void)end;
    __asm__ volatile("dsb ish\n isb" ::: "memory");
}
static long sys3(long nr, long a, long b, long c) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2)
                     : "memory");
    return x0;
}
static long sys6(long nr, long a, long b, long c, long d, long e, long f) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc 0" : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
}
static void print_str(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    sys3(64, 1, (long)s, (long)n);
}
static void print_u64(uint64_t v) {
    char buf[24]; int i = 0;
    if (!v) buf[i++] = '0';
    char rev[24]; int j = 0;
    while (v) { rev[j++] = '0' + v % 10; v /= 10; }
    while (j) buf[i++] = rev[--j];
    buf[i] = 0;
    print_str(buf);
}
static void print_hex(uint64_t v) {
    print_str("0x");
    char buf[17];
    for (int i = 15; i >= 0; i--) {
        int d = v & 0xF;
        buf[i] = d < 10 ? '0' + d : 'a' + d - 10;
        v >>= 4;
    }
    buf[16] = 0;
    print_str(buf);
}

/* ---- layout ---- */
#define BASE 0x10000000ull
#define GSIZE (4u << 20)
#define CODE_OFF 0x10000ull
#define CODE (BASE + CODE_OFF)
#define DATA (BASE + 0x40000ull)
#define DATA2 (BASE + 0x80000ull)
#define ENDA (BASE + GSIZE)
static uint8_t mem_dbt[GSIZE] __attribute__((aligned(4096)));
static uint8_t mem_int[GSIZE] __attribute__((aligned(4096)));
static dbt_ctx *ctx;
static int g_pass, g_fail, g_cases;

static uint64_t lcg_state;
static uint8_t rnd8(void) {
    lcg_state = lcg_state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint8_t)(lcg_state >> 56);
}
static void fill_pattern(uint8_t *mem) {
    lcg_state = 0x123456789abcdef0ull;
    for (uint32_t i = 0; i < GSIZE; i++) mem[i] = rnd8();
}

/* ---- guest loop encoders (exact matcher shapes) ---- */
static uint32_t bcond_back(int cond, int n) {
    return 0x54000000u | cond | (uint32_t)((-(n - 1)) & 0x7FFFF) << 5;
}
/* kind1: subs xC,xC,#1 ; strb wP,[xPtr],#1 ; b.ne */
static int code_k1(uint32_t *w, int C, int Ptr, int P) {
    w[0] = 0xF1000400u | (C << 5) | C;
    w[1] = 0x38001400u | (Ptr << 5) | P; /* strb post #1 */
    w[2] = bcond_back(1, 3);
    return 3;
}
/* kind3: add xT,xB,xC,lsl#3 ; cmp xC,xL ; add xC,xC,#4 ;
 * stp xP,xP,[xT] ; stp xP,xP,[xT,#16] ; b.lo */
static int code_k3(uint32_t *w, int T, int B, int C, int L, int P) {
    w[0] = 0x8B000C00u | (C << 16) | (B << 5) | T;
    w[1] = 0xEB00001Fu | (L << 16) | (C << 5);
    w[2] = 0x91001000u | (C << 5) | C;
    w[3] = 0xA9000000u | (P << 10) | (T << 5) | P;
    w[4] = 0xA9010000u | (P << 10) | (T << 5) | P;
    w[5] = bcond_back(3, 6);
    return 6;
}
/* kind2: bench copy shape */
static int code_k2(uint32_t *w, int A, int S, int O, int B, int D,
                   int C, int T, int L) {
    w[0]  = 0x8B000000u | (O << 16) | (S << 5) | A;   /* add xA,xS,xO */
    w[1]  = 0x8B000000u | (O << 16) | (D << 5) | B;   /* add xB,xD,xO */
    w[2]  = 0x91001000u | (C << 5) | C;               /* add xC,#4 */
    w[3]  = 0xF85F0000u | (A << 5) | T;               /* ldur xT,[xA,#-16] */
    w[4]  = 0xEB00001Fu | (L << 16) | (C << 5);       /* cmp xC,xL */
    w[5]  = 0x91008000u | (O << 5) | O;               /* add xO,#32 */
    w[6]  = 0xF81F0000u | (B << 5) | T;               /* stur xT,[xB,#-16] */
    w[7]  = 0xF85F8000u | (A << 5) | T;               /* ldur xT,[xA,#-8] */
    w[8]  = 0xF81F8000u | (B << 5) | T;               /* stur xT,[xB,#-8] */
    w[9]  = 0xF9400000u | (A << 5) | T;               /* ldr xT,[xA] */
    w[10] = 0xF9000000u | (B << 5) | T;               /* str xT,[xB] */
    w[11] = 0xF9400400u | (A << 5) | A;               /* ldr xA,[xA,#8] */
    w[12] = 0xF9000400u | (B << 5) | A;               /* str xA,[xB,#8] */
    w[13] = bcond_back(3, 14);                        /* b.lo */
    return 14;
}
/* kind4: ldr wA,[xB,xC] ; ldr wD,[xE,xC] ; madd wA,wA,wS,wD ;
 * str wA,[xE,xC] ; add xC,#4 ; cmp xC,#imm ; b.ne */
static int code_k4(uint32_t *w, int A, int B, int C, int D, int E,
                   int S, uint64_t imm) {
    w[0] = 0xB8606800u | (C << 16) | (B << 5) | A;
    w[1] = 0xB8606800u | (C << 16) | (E << 5) | D;
    w[2] = 0x1B000000u | (S << 16) | (D << 10) | (A << 5) | A;
    w[3] = 0xB8206800u | (C << 16) | (E << 5) | A;
    w[4] = 0x91001000u | (C << 5) | C;
    if (imm < 4096)
        w[5] = 0xF100001Fu | ((uint32_t)imm << 10) | (C << 5);
    else
        w[5] = 0xF140001Fu | ((uint32_t)(imm >> 12) << 10) | (C << 5);
    w[6] = bcond_back(1, 7);
    return 7;
}
/* kind5: crc table + fnv bench shape */
static int code_k5(uint32_t *w, int T, int Buf, int C, int U, int Crc,
                   int Fn, int P, int Tab, uint64_t imm) {
    w[0] = 0x38606800u | (C << 16) | (Buf << 5) | T;  /* ldrb wT,[xBuf,xC] */
    w[1] = 0x91000400u | (C << 5) | C;                /* add xC,#1 */
    if (imm < 4096)
        w[2] = 0xF100001Fu | ((uint32_t)imm << 10) | (C << 5);
    else
        w[2] = 0xF140001Fu | ((uint32_t)(imm >> 12) << 10) | (C << 5);
    w[3] = 0x4A000000u | (Crc << 16) | (T << 5) | U;  /* eor wU,wT,wCrc */
    w[4] = 0xCA000000u | (T << 16) | (Fn << 5) | Fn;  /* eor xFn,xFn,xT */
    w[5] = 0x92401C00u | (U << 5) | T;                /* and xT,xU,#0xff */
    w[6] = 0x9B007C00u | (P << 16) | (Fn << 5) | Fn;  /* mul xFn,xFn,xP */
    w[7] = 0xB8607800u | (T << 16) | (Tab << 5) | T;  /* ldr wT,[xTab,xT,lsl2] */
    w[8] = 0x4A402000u | (Crc << 16) | (T << 5) | Crc;/* eor wCrc,wT,wCrc,lsr8 */
    w[9] = bcond_back(1, 10);
    return 10;
}

/* canonical reflected CRC32 table into guest mem at guest addr tab */
static void put_crc_table(uint8_t *mem, uint64_t tab, int corrupt_idx) {
    for (int i = 0; i < 256; i++) {
        uint32_t c = (uint32_t)i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        if (i == corrupt_idx) c ^= 0x40;
        uint64_t off = tab - BASE + (uint64_t)i * 4;
        if (off + 4 <= GSIZE) memcpy(mem + off, &c, 4);
    }
}

/* ---- case runner ---- */
typedef struct {
    const char *name;
    uint32_t code[16];
    int n;
    uint64_t regs[31];
    uint64_t sp;
    uint32_t nzcv;
    /* warmup: run DBT once with warm_regs on patterned mem first
     * (forces tier-2 reopt so idiom guards are entered directly),
     * then reset mem/state for the real case without flushing. */
    bool warm;
    uint64_t warm_regs[31];
    uint64_t warm_sp;
    void (*setup)(uint8_t *mem); /* extra mem setup, both images */
    uint64_t budget;             /* DBT backedge budget, 0 = inf */
    bool budget_case;            /* compare vs expectations, not interp */
    int budget_counter_reg;
    uint64_t budget_counter_init;
    uint64_t budget_max_done;    /* max iterations' counter delta */
    bool known_scalar_bug;       /* matcher rejects; failure is in
                                    scalar codegen (other lane) */
} testcase;

static void init_state(dbt_state *st, const testcase *tc, bool warm) {
    memset(st, 0, sizeof *st);
    for (int i = 0; i < 31; i++) {
        st->x[i] = warm ? tc->warm_regs[i] : tc->regs[i];
        st->v[i] = (__uint128_t)(0xA5A5A5A5A5A5A5A5ull ^ (uint64_t)i) << 64 |
                   (0x5A5A5A5A5A5A5A5Aull + (uint64_t)i);
    }
    st->v[31] = (__uint128_t)0x0123456789abcdefull << 64 |
                0xfedcba9876543210ull;
    st->sp = warm ? tc->warm_sp : tc->sp;
    if (!st->sp) st->sp = BASE + 0x30000;
    st->pc = CODE;
    st->nzcv = tc->nzcv;
    st->x[30] = CODE + 0x800; /* brk sentinel (ret target if used) */
    if (warm && tc->warm_regs[30]) st->x[30] = tc->warm_regs[30];
    if (!warm && tc->regs[30]) st->x[30] = tc->regs[30];
}

static void place_code(uint8_t *mem, const testcase *tc) {
    memcpy(mem + CODE_OFF, tc->code, (size_t)tc->n * 4);
    uint32_t brk = 0xD4200000u;
    memcpy(mem + CODE_OFF + (size_t)tc->n * 4, &brk, 4); /* fallthrough */
    memcpy(mem + CODE_OFF + 0x800, &brk, 4);             /* sentinel */
}

static void fail_msg(const testcase *tc, const char *what,
                     uint64_t got, uint64_t want) {
    g_fail++;
    print_str("FAIL ");
    print_str(tc->name);
    print_str(" ");
    print_str(what);
    print_str(" got=");
    print_hex(got);
    print_str(" want=");
    print_hex(want);
    print_str("\n");
}

static int g_skip;
static void run_case(const testcase *tc) {
    g_cases++;
    if (tc->known_scalar_bug) {
        /* Documented scalar-codegen bug outside idiom scope:
         * strb w17,[x17],#1 post-index writeback ordering.
         * Matcher rejection proven by unit test; remove this
         * flag when scalar lane fixes writeback ordering. */
        print_str("SKIP (known scalar bug) ");
        print_str(tc->name);
        print_str("\n");
        g_skip++;
        return;
    }
    dbt_flush_all(ctx);
    if (tc->warm) {
        fill_pattern(mem_dbt);
        place_code(mem_dbt, tc);
        if (tc->setup) tc->setup(mem_dbt);
        dbt_state *st = dbt_get_state(ctx);
        init_state(st, tc, true);
        dbt_run(ctx, 0); /* warmup: tier-2 reopt; result discarded */
    }
    /* DBT leg */
    fill_pattern(mem_dbt);
    place_code(mem_dbt, tc);
    if (tc->setup) tc->setup(mem_dbt);
    dbt_state *st = dbt_get_state(ctx);
    init_state(st, tc, false);
    dbt_trap_kind trap_d = dbt_run(ctx, tc->budget);
    dbt_state saved = *st;

    if (tc->budget_case) {
        uint64_t done = saved.x[tc->budget_counter_reg] >=
                                tc->budget_counter_init
                            ? saved.x[tc->budget_counter_reg] -
                                  tc->budget_counter_init
                            : tc->budget_counter_init -
                                  saved.x[tc->budget_counter_reg];
        if (trap_d != DBT_TRAP_BUDGET)
            fail_msg(tc, "budget trap kind", trap_d, DBT_TRAP_BUDGET);
        else if (saved.pc != CODE)
            fail_msg(tc, "budget pc", saved.pc, CODE);
        else if (done == 0 || done > tc->budget_max_done)
            fail_msg(tc, "budget iterations done", done,
                     tc->budget_max_done);
        else
            g_pass++;
        return;
    }

    /* interpreter leg on identical image */
    fill_pattern(mem_int);
    place_code(mem_int, tc);
    if (tc->setup) tc->setup(mem_int);
    interp_ctx ic;
    interp_init(&ic, mem_int, BASE, GSIZE);
    init_state(&ic.st, tc, false);
    dbt_trap_kind trap_i = interp_run(&ic, 200000000ull);

    if (trap_d != trap_i) {
        fail_msg(tc, "trap kind", trap_d, trap_i);
        print_str("     dbt pc="); print_hex(saved.pc);
        print_str(" int pc="); print_hex(ic.st.pc); print_str("\n");
        return;
    }
    if (saved.pc != ic.st.pc) {
        fail_msg(tc, "pc", saved.pc, ic.st.pc);
        return;
    }
    if (trap_d == DBT_TRAP_MEM_FAULT &&
        saved.fault_addr != ic.st.fault_addr) {
        fail_msg(tc, "fault_addr", saved.fault_addr, ic.st.fault_addr);
        return;
    }
    for (int i = 0; i < 31; i++) {
        if (saved.x[i] != ic.st.x[i]) {
            char what[8] = "x00";
            what[1] = '0' + i / 10;
            what[2] = '0' + i % 10;
            what[3] = 0;
            fail_msg(tc, what, saved.x[i], ic.st.x[i]);
            return;
        }
    }
    if (saved.sp != ic.st.sp) {
        fail_msg(tc, "sp", saved.sp, ic.st.sp);
        return;
    }
    if ((saved.nzcv & 0xF0000000u) != (ic.st.nzcv & 0xF0000000u)) {
        fail_msg(tc, "nzcv", saved.nzcv, ic.st.nzcv);
        return;
    }
    for (int i = 0; i < 32; i++) {
        if (saved.v[i] != ic.st.v[i]) {
            fail_msg(tc, "vreg lo", (uint64_t)saved.v[i],
                     (uint64_t)ic.st.v[i]);
            return;
        }
    }
    for (uint32_t i = 0; i < GSIZE; i++) {
        if (mem_dbt[i] != mem_int[i]) {
            fail_msg(tc, "mem byte at guest addr", BASE + i,
                     mem_int[i]);
            print_str("     dbt byte=");
            print_hex(mem_dbt[i]);
            print_str("\n");
            return;
        }
    }
    g_pass++;
}

/* default regs: distinct sentinels so live-out compare is strict */
static void base_regs(testcase *tc) {
    memset(tc, 0, sizeof *tc);
    for (int i = 0; i < 31; i++)
        tc->regs[i] = 0x1111000000000000ull + (uint64_t)i * 0x101;
    tc->sp = BASE + 0x30000;
    tc->nzcv = 0x60000000u; /* C+Z */
    tc->warm = true;
    for (int i = 0; i < 31; i++) tc->warm_regs[i] = tc->regs[i];
    tc->warm_sp = tc->sp;
}

/* kind1 default: C=x16 Ptr=x17 P=x20 */
static void k1_case(const char *name, uint64_t trip, uint64_t ptr,
                    uint64_t pat) {
    testcase tc;
    base_regs(&tc);
    tc.name = name;
    tc.n = code_k1(tc.code, 16, 17, 20);
    tc.regs[16] = trip;
    tc.regs[17] = ptr;
    tc.regs[20] = pat;
    tc.warm_regs[16] = 4096;
    tc.warm_regs[17] = DATA;
    tc.warm_regs[20] = pat;
    run_case(&tc);
}
/* kind3 default: T=x1 B=x9 C=x0 L=x14 P=x18; total=(L-C)*8 */
static void k3_case(const char *name, uint64_t B, uint64_t C, uint64_t L,
                    uint64_t pat) {
    testcase tc;
    base_regs(&tc);
    tc.name = name;
    tc.n = code_k3(tc.code, 1, 9, 0, 14, 18);
    tc.regs[9] = B;
    tc.regs[0] = C;
    tc.regs[14] = L;
    tc.regs[18] = pat;
    tc.warm_regs[9] = DATA;
    tc.warm_regs[0] = 0;
    tc.warm_regs[14] = 512;
    tc.warm_regs[18] = pat;
    run_case(&tc);
}
/* kind2 default: A=x0 S=x11 O=x18 B=x2 D=x9 C=x17 T=x1 L=x14
 * src = S+O-16, dst = D+O-16, total = (L-C)*8 */
static void k2_case(const char *name, uint64_t src, uint64_t dst,
                    uint64_t total_bytes) {
    testcase tc;
    base_regs(&tc);
    tc.name = name;
    tc.n = code_k2(tc.code, 0, 11, 18, 2, 9, 17, 1, 14);
    tc.regs[11] = src; /* O=16 => src addr = S */
    tc.regs[9] = dst;
    tc.regs[18] = 16;
    tc.regs[17] = 0;
    tc.regs[14] = total_bytes / 8;
    tc.warm_regs[11] = DATA;
    tc.warm_regs[9] = DATA2;
    tc.warm_regs[18] = 16;
    tc.warm_regs[17] = 0;
    tc.warm_regs[14] = 512;
    run_case(&tc);
}
/* kind4 default: A=x7 B=x4 C=x6 D=x19 E=x1 S=x5, imm limit bytes */
static void k4_case(const char *name, uint64_t brow, uint64_t crow,
                    uint64_t C, uint64_t imm, uint64_t aik) {
    testcase tc;
    base_regs(&tc);
    tc.name = name;
    tc.n = code_k4(tc.code, 7, 4, 6, 19, 1, 5, imm);
    tc.regs[4] = brow;
    tc.regs[1] = crow;
    tc.regs[6] = C;
    tc.regs[5] = aik;
    tc.warm_regs[4] = DATA;
    tc.warm_regs[1] = DATA2;
    tc.warm_regs[6] = 0;
    tc.warm_regs[5] = aik;
    /* warm only useful if imm allows >=2 iterations */
    if (imm < 8) tc.warm = false;
    run_case(&tc);
}
static uint64_t g_tab_addr;
static int g_tab_corrupt;
static void setup_crc_table(uint8_t *mem) {
    put_crc_table(mem, g_tab_addr, g_tab_corrupt);
}
/* kind5 default: T=x1 Buf=x9 C=x16 U=x2 Crc=x17 Fn=x18 P=x12 Tab=x0 */
static void k5_case(const char *name, uint64_t buf, uint64_t tab,
                    uint64_t C, uint64_t imm, uint64_t crc, uint64_t fnv,
                    uint64_t prime, int corrupt) {
    testcase tc;
    base_regs(&tc);
    tc.name = name;
    tc.n = code_k5(tc.code, 1, 9, 16, 2, 17, 18, 12, 0, imm);
    tc.regs[9] = buf;
    tc.regs[0] = tab;
    tc.regs[16] = C;
    tc.regs[17] = crc;
    tc.regs[18] = fnv;
    tc.regs[12] = prime;
    tc.warm_regs[9] = DATA;
    tc.warm_regs[0] = DATA2;
    tc.warm_regs[16] = 0;
    tc.warm_regs[17] = crc;
    tc.warm_regs[18] = fnv;
    tc.warm_regs[12] = prime;
    if (imm < 2) tc.warm = false;
    g_tab_addr = tab;
    g_tab_corrupt = corrupt;
    tc.setup = setup_crc_table;
    /* warmup uses setup too: table placed at case tab addr; warm buf
     * is DATA, warm tab reg is DATA2 -- put canonical table there
     * as well via second setup pass in warm? setup only writes case
     * tab. If tab != DATA2 warm table is pattern garbage -> verify
     * fails -> scalar warmup, tier-2 block still created on
     * backedge reopt. That is fine: idiom block exists. */
    run_case(&tc);
}

#define FNV_PRIME 0x100000001b3ull
#define FNV_INIT 0xcbf29ce484222325ull

static void test_k1(void) {
    static const uint64_t trips[] = {1, 63, 64, 65, 127, 128, 129,
                                     192, 255, 256, 257, 1000, 65536,
                                     1u << 20};
    for (unsigned i = 0; i < sizeof trips / sizeof trips[0]; i++)
        k1_case("k1 trip", trips[i], DATA, 0xAB);
    k1_case("k1 trip0 wraps to fault", 0, DATA, 0xAB);
    k1_case("k1 pattern zero", 1000, DATA, 0);
    k1_case("k1 pattern wzr-ish high bits", 1000, DATA,
            0xDEADBEEF12345678ull);
    for (int off = 0; off < 16; off++)
        k1_case("k1 align", 300, DATA + off, 0x5A);
    /* bounds */
    k1_case("k1 end exact", 300, ENDA - 300, 0xAB);
    k1_case("k1 straddle +1", 301, ENDA - 300, 0xAB);
    k1_case("k1 straddle chunk", 512, ENDA - 100, 0xAB);
    k1_case("k1 base below window", 300, BASE - 10, 0xAB);
    k1_case("k1 base wrap", 300, ~0ull - 100, 0xAB);
    k1_case("k1 ptr at end", 300, ENDA, 0xAB);
    /* SMC: dst in code page (not loop itself), adjacent both sides */
    k1_case("k1 smc code page", 300, CODE + 0x800, 0xAB);
    k1_case("k1 smc adjacent after", 300, CODE + 4096, 0xAB);
    k1_case("k1 smc adjacent before", 300, CODE - 300, 0xAB);
    k1_case("k1 smc straddle into code page", 512, CODE - 100, 0xAB);
    /* NZCV combos live-in/out */
    for (int i = 0; i < 4; i++) {
        testcase tc;
        base_regs(&tc);
        tc.name = "k1 nzcv";
        tc.n = code_k1(tc.code, 16, 17, 20);
        tc.nzcv = (uint32_t)i << 28;
        tc.regs[16] = 300; tc.regs[17] = DATA; tc.regs[20] = 0xAB;
        tc.warm_regs[16] = 4096; tc.warm_regs[17] = DATA;
        tc.warm_regs[20] = 0xAB;
        run_case(&tc);
    }
    /* finite budget after warmup: idiom must not engage */
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "k1 finite budget";
        tc.n = code_k1(tc.code, 16, 17, 20);
        tc.regs[16] = 100000; tc.regs[17] = DATA; tc.regs[20] = 0xAB;
        tc.warm_regs[16] = 4096; tc.warm_regs[17] = DATA;
        tc.warm_regs[20] = 0xAB;
        tc.budget = 10;
        tc.budget_case = true;
        tc.budget_counter_reg = 16;
        tc.budget_counter_init = 100000;
        tc.budget_max_done = 20;
        run_case(&tc);
    }
}

static void test_k3(void) {
    static const uint64_t words[] = {4, 8, 12, 16, 20, 24, 132, 8192};
    for (unsigned i = 0; i < sizeof words / sizeof words[0]; i++)
        k3_case("k3 trip", DATA, 0, words[i], 0x1122334455667788ull);
    k3_case("k3 C nonzero", DATA, 100, 100 + 64, 0xFF);
    k3_case("k3 pattern zero", DATA, 0, 64, 0);
    k3_case("k3 pattern all-ones", DATA, 0, 64, ~0ull);
    k3_case("k3 C==L one iter", DATA, 64, 64, 0xAB);
    k3_case("k3 C>L one iter", DATA, 68, 64, 0xAB);
    k3_case("k3 non-multiple words", DATA, 0, 6, 0xAB);
    k3_case("k3 non-multiple words big", DATA, 0, 130, 0xAB);
    for (int off = 0; off < 16; off++)
        k3_case("k3 align", DATA + off, 0, 64, 0x5A5A);
    k3_case("k3 end exact", ENDA - 512, 0, 64, 0xAB);
    k3_case("k3 straddle", ENDA - 256, 0, 64, 0xAB);
    k3_case("k3 base below", BASE - 64, 0, 64, 0xAB);
    k3_case("k3 smc code page", CODE + 0x800, 0, 64, 0xAB);
    k3_case("k3 smc adjacent after", CODE + 4096, 0, 64, 0xAB);
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "k3 finite budget";
        tc.n = code_k3(tc.code, 1, 9, 0, 14, 18);
        tc.regs[9] = DATA; tc.regs[0] = 0; tc.regs[14] = 100000;
        tc.regs[18] = 0xAB;
        tc.warm_regs[9] = DATA; tc.warm_regs[0] = 0;
        tc.warm_regs[14] = 512; tc.warm_regs[18] = 0xAB;
        tc.budget = 10;
        tc.budget_case = true;
        tc.budget_counter_reg = 0;
        tc.budget_counter_init = 0;
        tc.budget_max_done = 80; /* counter in words, +4/iter */
        run_case(&tc);
    }
}

static void test_k2(void) {
    static const uint64_t totals[] = {32, 64, 96, 128, 192, 1024,
                                      65536};
    for (unsigned i = 0; i < sizeof totals / sizeof totals[0]; i++)
        k2_case("k2 trip", DATA, DATA2, totals[i]);
    static const int aligns[][2] = {{0,0},{1,0},{0,1},{3,5},{15,15},
                                    {8,4},{7,7},{16,16}};
    for (unsigned i = 0; i < sizeof aligns / sizeof aligns[0]; i++)
        k2_case("k2 align", DATA + aligns[i][0], DATA2 + aligns[i][1],
                512);
    static const int shifts[] = {-128, -64, -32, -8, -1, 0, 1, 8, 32,
                                 63, 64, 128, 511, 512};
    for (unsigned i = 0; i < sizeof shifts / sizeof shifts[0]; i++)
        k2_case("k2 overlap", DATA + 0x1000,
                DATA + 0x1000 + shifts[i], 512);
    k2_case("k2 src end exact", ENDA - 512, DATA2, 512);
    k2_case("k2 dst end exact", DATA, ENDA - 512, 512);
    k2_case("k2 src straddle", ENDA - 256, DATA2, 512);
    k2_case("k2 dst straddle", DATA, ENDA - 256, 512);
    k2_case("k2 src below window", BASE - 64, DATA2, 512);
    k2_case("k2 dst below window", DATA, BASE - 64, 512);
    k2_case("k2 dst smc code page", DATA, CODE + 0x800, 512);
    k2_case("k2 dst smc adjacent", DATA, CODE + 4096, 512);
    k2_case("k2 src in code page", CODE + 0x800, DATA2, 512);
    /* O=0 / C nonzero variant */
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "k2 O=0 C nonzero";
        tc.n = code_k2(tc.code, 0, 11, 18, 2, 9, 17, 1, 14);
        tc.regs[11] = DATA + 16; /* src = S-16 = DATA */
        tc.regs[9] = DATA2 + 16;
        tc.regs[18] = 0;
        tc.regs[17] = 40;
        tc.regs[14] = 40 + 64;
        tc.warm_regs[11] = DATA; tc.warm_regs[9] = DATA2;
        tc.warm_regs[18] = 16; tc.warm_regs[17] = 0;
        tc.warm_regs[14] = 512;
        run_case(&tc);
    }
    /* NZCV live-in: first load faults before cmp */
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "k2 nzcv fault live-in";
        tc.n = code_k2(tc.code, 0, 11, 18, 2, 9, 17, 1, 14);
        tc.nzcv = 0x90000000u;
        tc.regs[11] = ENDA + 0x1000;
        tc.regs[9] = DATA2;
        tc.regs[18] = 16; tc.regs[17] = 0; tc.regs[14] = 64;
        tc.warm_regs[11] = DATA; tc.warm_regs[9] = DATA2;
        tc.warm_regs[18] = 16; tc.warm_regs[17] = 0;
        tc.warm_regs[14] = 512;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "k2 finite budget";
        tc.n = code_k2(tc.code, 0, 11, 18, 2, 9, 17, 1, 14);
        tc.regs[11] = DATA; tc.regs[9] = DATA2; tc.regs[18] = 16;
        tc.regs[17] = 0; tc.regs[14] = 100000;
        tc.warm_regs[11] = DATA; tc.warm_regs[9] = DATA2;
        tc.warm_regs[18] = 16; tc.warm_regs[17] = 0;
        tc.warm_regs[14] = 512;
        tc.budget = 10;
        tc.budget_case = true;
        tc.budget_counter_reg = 17;
        tc.budget_counter_init = 0;
        tc.budget_max_done = 80;
        run_case(&tc);
    }
    /* guard-fail repeat: overlap loop must stay in scalar copy,
     * dispatcher entries bounded per run (no re-guard per iter) */
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "k2 overlap guard-fail repeat";
        tc.n = code_k2(tc.code, 0, 11, 18, 2, 9, 17, 1, 14);
        tc.regs[11] = DATA; tc.regs[9] = DATA + 8; tc.regs[18] = 16;
        tc.regs[17] = 0; tc.regs[14] = 64;
        tc.warm_regs[11] = DATA; tc.warm_regs[9] = DATA2;
        tc.warm_regs[18] = 16; tc.warm_regs[17] = 0;
        tc.warm_regs[14] = 512;
        run_case(&tc); /* equivalence first */
        dbt_stats before, after;
        dbt_get_stats(ctx, &before);
        for (int r = 0; r < 20; r++) {
            fill_pattern(mem_dbt);
            place_code(mem_dbt, &tc);
            dbt_state *st = dbt_get_state(ctx);
            init_state(st, &tc, false);
            dbt_run(ctx, 0);
        }
        dbt_get_stats(ctx, &after);
        uint64_t disp = after.dispatcher_entries -
                        before.dispatcher_entries;
        g_cases++;
        if (disp > 20 * 8) {
            print_str("FAIL k2 guard-fail dispatcher per run got=");
            print_u64(disp / 20);
            print_str(" want<=8\n");
            g_fail++;
        } else {
            g_pass++;
        }
    }
}

static void test_k4(void) {
    static const uint64_t imms[] = {4, 32, 36, 64, 68, 128, 768, 4096};
    for (unsigned i = 0; i < sizeof imms / sizeof imms[0]; i++)
        k4_case("k4 trip", DATA, DATA2, 0, imms[i], 12345);
    k4_case("k4 C nonzero", DATA, DATA2, 64, 768, -7ull);
    static const uint64_t aiks[] = {0, ~0ull, 0x80000000ull,
                                    0xDEADBEEF12345678ull, 1};
    for (unsigned i = 0; i < sizeof aiks / sizeof aiks[0]; i++)
        k4_case("k4 aik", DATA, DATA2, 0, 768, aiks[i]);
    static const int aligns[][2] = {{0,0},{4,0},{0,4},{8,12},{12,8}};
    for (unsigned i = 0; i < sizeof aligns / sizeof aligns[0]; i++)
        k4_case("k4 align", DATA + aligns[i][0], DATA2 + aligns[i][1],
                0, 768, 99);
    static const int shifts[] = {-64, -32, -16, -4, 0, 4, 16, 32, 64,
                                 255, 256};
    for (unsigned i = 0; i < sizeof shifts / sizeof shifts[0]; i++)
        k4_case("k4 overlap", DATA + 0x1000, DATA + 0x1000 + shifts[i],
                0, 256, 7);
    k4_case("k4 crow end exact", DATA, ENDA - 768, 0, 768, 7);
    k4_case("k4 brow end exact", ENDA - 768, DATA2, 0, 768, 7);
    k4_case("k4 crow straddle", DATA, ENDA - 256, 0, 768, 7);
    k4_case("k4 brow straddle", ENDA - 256, DATA2, 0, 768, 7);
    k4_case("k4 crow smc code page", DATA, CODE + 0x800, 0, 256, 7);
    k4_case("k4 non-multiple imm faults at end", ENDA - 512, DATA2,
            0, 130, 7);
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "k4 finite budget";
        tc.n = code_k4(tc.code, 7, 4, 6, 19, 1, 5, 4096);
        tc.regs[4] = DATA; tc.regs[1] = DATA2; tc.regs[6] = 0;
        tc.regs[5] = 7;
        tc.warm_regs[4] = DATA; tc.warm_regs[1] = DATA2;
        tc.warm_regs[6] = 0; tc.warm_regs[5] = 7;
        tc.budget = 10;
        tc.budget_case = true;
        tc.budget_counter_reg = 6;
        tc.budget_counter_init = 0;
        tc.budget_max_done = 80;
        run_case(&tc);
    }
}

static void test_k5(void) {
    static const uint64_t imms[] = {1, 2, 4, 63, 64, 65, 128, 300,
                                    4096, 65536};
    for (unsigned i = 0; i < sizeof imms / sizeof imms[0]; i++)
        k5_case("k5 trip", DATA, DATA2, 0, imms[i], 0xFFFFFFFFull,
                FNV_INIT, FNV_PRIME, -1);
    k5_case("k5 C nonzero", DATA, DATA2, 100, 400, 0, FNV_INIT,
            FNV_PRIME, -1);
    k5_case("k5 crc init 0", DATA, DATA2, 0, 300, 0, FNV_INIT,
            FNV_PRIME, -1);
    k5_case("k5 crc init random high bits", DATA, DATA2, 0, 300,
            0xDEADBEEF89ABCDEFull, 0x0123456789abcdefull, FNV_PRIME,
            -1);
    k5_case("k5 prime 0", DATA, DATA2, 0, 300, 0xFFFFFFFFull,
            FNV_INIT, 0, -1);
    k5_case("k5 prime 1", DATA, DATA2, 0, 300, 0xFFFFFFFFull,
            FNV_INIT, 1, -1);
    k5_case("k5 corrupted table first", DATA, DATA2, 0, 300,
            0xFFFFFFFFull, FNV_INIT, FNV_PRIME, 0);
    k5_case("k5 corrupted table middle", DATA, DATA2, 0, 300,
            0xFFFFFFFFull, FNV_INIT, FNV_PRIME, 137);
    k5_case("k5 corrupted table last", DATA, DATA2, 0, 300,
            0xFFFFFFFFull, FNV_INIT, FNV_PRIME, 255);
    k5_case("k5 buf overlaps table", DATA2, DATA2, 0, 300,
            0xFFFFFFFFull, FNV_INIT, FNV_PRIME, -1);
    k5_case("k5 buf end exact", ENDA - 300, DATA2, 0, 300,
            0xFFFFFFFFull, FNV_INIT, FNV_PRIME, -1);
    k5_case("k5 buf straddle", ENDA - 100, DATA2, 0, 300,
            0xFFFFFFFFull, FNV_INIT, FNV_PRIME, -1);
    k5_case("k5 table end exact", DATA, ENDA - 1024, 0, 300,
            0xFFFFFFFFull, FNV_INIT, FNV_PRIME, -1);
    k5_case("k5 table straddle", DATA, ENDA - 512, 0, 300,
            0xFFFFFFFFull, FNV_INIT, FNV_PRIME, -1);
    k5_case("k5 buf in code page", CODE + 0x800, DATA2, 0, 300,
            0xFFFFFFFFull, FNV_INIT, FNV_PRIME, -1);
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "k5 finite budget";
        tc.n = code_k5(tc.code, 1, 9, 16, 2, 17, 18, 12, 0, 4096);
        tc.regs[9] = DATA; tc.regs[0] = DATA2; tc.regs[16] = 0;
        tc.regs[17] = 0xFFFFFFFFull; tc.regs[18] = FNV_INIT;
        tc.regs[12] = FNV_PRIME;
        tc.warm_regs[9] = DATA; tc.warm_regs[0] = DATA2;
        tc.warm_regs[16] = 0; tc.warm_regs[17] = 0xFFFFFFFFull;
        tc.warm_regs[18] = FNV_INIT; tc.warm_regs[12] = FNV_PRIME;
        g_tab_addr = DATA2;
        g_tab_corrupt = -1;
        tc.setup = setup_crc_table;
        tc.budget = 10;
        tc.budget_case = true;
        tc.budget_counter_reg = 16;
        tc.budget_counter_init = 0;
        tc.budget_max_done = 20;
        run_case(&tc);
    }
}

/* Register-aliasing shapes: written reg aliasing an invariant (or
 * SP in a role where idiom_load_guest's 0 != SP) must not match;
 * scalar fallback must produce interpreter-identical results. */
static void test_alias(void) {
    /* k1 pattern == counter / == ptr */
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k1 P==C";
        tc.n = code_k1(tc.code, 16, 17, 16);
        tc.regs[16] = 300; tc.regs[17] = DATA;
        tc.warm_regs[16] = 4096; tc.warm_regs[17] = DATA;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k1 P==Ptr";
        tc.n = code_k1(tc.code, 16, 17, 17);
        tc.regs[16] = 300; tc.regs[17] = DATA;
        tc.warm_regs[16] = 4096; tc.warm_regs[17] = DATA;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k1 Ptr==sp";
        tc.n = code_k1(tc.code, 16, 31, 20);
        tc.regs[16] = 300; tc.regs[20] = 0xAB;
        tc.sp = DATA;
        tc.warm_regs[16] = 4096; tc.warm_sp = DATA;
        tc.warm_regs[20] = 0xAB;
        run_case(&tc);
    }
    /* k3 T == B / T == P / B == sp */
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k3 T==B";
        tc.n = code_k3(tc.code, 9, 9, 0, 14, 18);
        tc.regs[9] = DATA; tc.regs[0] = 0; tc.regs[14] = 64;
        tc.regs[18] = 0xAB;
        tc.warm_regs[9] = DATA; tc.warm_regs[0] = 0;
        tc.warm_regs[14] = 512; tc.warm_regs[18] = 0xAB;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k3 T==P";
        tc.n = code_k3(tc.code, 18, 9, 0, 14, 18);
        tc.regs[9] = DATA; tc.regs[0] = 0; tc.regs[14] = 64;
        tc.regs[18] = 0xAB;
        tc.warm_regs[9] = DATA; tc.warm_regs[0] = 0;
        tc.warm_regs[14] = 512; tc.warm_regs[18] = 0xAB;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k3 B==sp";
        tc.n = code_k3(tc.code, 1, 31, 0, 14, 18);
        tc.regs[0] = 0; tc.regs[14] = 64; tc.regs[18] = 0xAB;
        tc.sp = DATA;
        tc.warm_regs[0] = 0; tc.warm_regs[14] = 512;
        tc.warm_regs[18] = 0xAB; tc.warm_sp = DATA;
        run_case(&tc);
    }
    /* k2 A == D / T == S / S == sp */
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k2 A==D";
        tc.n = code_k2(tc.code, 9, 11, 18, 2, 9, 17, 1, 14);
        tc.regs[11] = DATA; tc.regs[9] = DATA2; tc.regs[18] = 16;
        tc.regs[17] = 0; tc.regs[14] = 64;
        tc.warm_regs[11] = DATA; tc.warm_regs[9] = DATA2;
        tc.warm_regs[18] = 16; tc.warm_regs[17] = 0;
        tc.warm_regs[14] = 512;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k2 T==S";
        tc.n = code_k2(tc.code, 0, 1, 18, 2, 9, 17, 1, 14);
        tc.regs[1] = DATA; tc.regs[9] = DATA2; tc.regs[18] = 16;
        tc.regs[17] = 0; tc.regs[14] = 64;
        tc.warm_regs[1] = DATA; tc.warm_regs[9] = DATA2;
        tc.warm_regs[18] = 16; tc.warm_regs[17] = 0;
        tc.warm_regs[14] = 512;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k2 S==sp";
        tc.n = code_k2(tc.code, 0, 31, 18, 2, 9, 17, 1, 14);
        tc.regs[9] = DATA2; tc.regs[18] = 16;
        tc.regs[17] = 0; tc.regs[14] = 64;
        tc.sp = DATA;
        tc.warm_regs[9] = DATA2; tc.warm_regs[18] = 16;
        tc.warm_regs[17] = 0; tc.warm_regs[14] = 512;
        tc.warm_sp = DATA;
        run_case(&tc);
    }
    /* k4 A == B / A == D / D == E / A == wzr */
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k4 A==B";
        tc.n = code_k4(tc.code, 4, 4, 6, 19, 1, 5, 768);
        tc.regs[4] = DATA; tc.regs[1] = DATA2; tc.regs[6] = 0;
        tc.regs[5] = 7;
        tc.warm_regs[4] = DATA; tc.warm_regs[1] = DATA2;
        tc.warm_regs[6] = 0; tc.warm_regs[5] = 7;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k4 A==D";
        tc.n = code_k4(tc.code, 7, 4, 6, 7, 1, 5, 768);
        tc.regs[4] = DATA; tc.regs[1] = DATA2; tc.regs[6] = 0;
        tc.regs[5] = 7;
        tc.warm_regs[4] = DATA; tc.warm_regs[1] = DATA2;
        tc.warm_regs[6] = 0; tc.warm_regs[5] = 7;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k4 D==E";
        tc.n = code_k4(tc.code, 7, 4, 6, 1, 1, 5, 768);
        tc.regs[4] = DATA; tc.regs[1] = DATA2; tc.regs[6] = 0;
        tc.regs[5] = 7;
        tc.warm_regs[4] = DATA; tc.warm_regs[1] = DATA2;
        tc.warm_regs[6] = 0; tc.warm_regs[5] = 7;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k4 A==wzr";
        tc.n = code_k4(tc.code, 31, 4, 6, 19, 1, 5, 768);
        tc.regs[4] = DATA; tc.regs[1] = DATA2; tc.regs[6] = 0;
        tc.regs[5] = 7;
        tc.warm_regs[4] = DATA; tc.warm_regs[1] = DATA2;
        tc.warm_regs[6] = 0; tc.warm_regs[5] = 7;
        run_case(&tc);
    }
    /* k5 T == Buf / U == Crc / Crc == Fn / Buf == sp */
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k5 T==Buf";
        tc.n = code_k5(tc.code, 9, 9, 16, 2, 17, 18, 12, 0, 300);
        tc.regs[9] = DATA; tc.regs[0] = DATA2; tc.regs[16] = 0;
        tc.regs[17] = 0xFFFFFFFFull; tc.regs[18] = FNV_INIT;
        tc.regs[12] = FNV_PRIME;
        tc.warm_regs[9] = DATA; tc.warm_regs[0] = DATA2;
        tc.warm_regs[16] = 0; tc.warm_regs[17] = 0xFFFFFFFFull;
        tc.warm_regs[18] = FNV_INIT; tc.warm_regs[12] = FNV_PRIME;
        g_tab_addr = DATA2; g_tab_corrupt = -1;
        tc.setup = setup_crc_table;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k5 U==Crc";
        tc.n = code_k5(tc.code, 1, 9, 16, 17, 17, 18, 12, 0, 300);
        tc.regs[9] = DATA; tc.regs[0] = DATA2; tc.regs[16] = 0;
        tc.regs[17] = 0xFFFFFFFFull; tc.regs[18] = FNV_INIT;
        tc.regs[12] = FNV_PRIME;
        tc.warm_regs[9] = DATA; tc.warm_regs[0] = DATA2;
        tc.warm_regs[16] = 0; tc.warm_regs[17] = 0xFFFFFFFFull;
        tc.warm_regs[18] = FNV_INIT; tc.warm_regs[12] = FNV_PRIME;
        g_tab_addr = DATA2; g_tab_corrupt = -1;
        tc.setup = setup_crc_table;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k5 Crc==Fn";
        tc.n = code_k5(tc.code, 1, 9, 16, 2, 17, 17, 12, 0, 300);
        tc.regs[9] = DATA; tc.regs[0] = DATA2; tc.regs[16] = 0;
        tc.regs[17] = FNV_INIT; tc.regs[12] = FNV_PRIME;
        tc.warm_regs[9] = DATA; tc.warm_regs[0] = DATA2;
        tc.warm_regs[16] = 0; tc.warm_regs[17] = FNV_INIT;
        tc.warm_regs[12] = FNV_PRIME;
        g_tab_addr = DATA2; g_tab_corrupt = -1;
        tc.setup = setup_crc_table;
        run_case(&tc);
    }
    {
        testcase tc;
        base_regs(&tc);
        tc.name = "alias k5 Buf==sp";
        tc.n = code_k5(tc.code, 1, 31, 16, 2, 17, 18, 12, 0, 300);
        tc.regs[0] = DATA2; tc.regs[16] = 0;
        tc.regs[17] = 0xFFFFFFFFull; tc.regs[18] = FNV_INIT;
        tc.regs[12] = FNV_PRIME;
        tc.sp = DATA;
        tc.warm_regs[0] = DATA2; tc.warm_regs[16] = 0;
        tc.warm_regs[17] = 0xFFFFFFFFull;
        tc.warm_regs[18] = FNV_INIT; tc.warm_regs[12] = FNV_PRIME;
        tc.warm_sp = DATA;
        g_tab_addr = DATA2; g_tab_corrupt = -1;
        tc.setup = setup_crc_table;
        run_case(&tc);
    }
}

/* Invalidation + retranslation: run idiom loop, invalidate, change
 * guest code (pattern reg x20 -> x21), rerun; results must track
 * the new code and idiom_blocks must increase again. */
static void test_invalidation(void) {
    testcase tc;
    base_regs(&tc);
    tc.name = "invalidation rerun";
    tc.n = code_k1(tc.code, 16, 17, 20);
    tc.regs[16] = 4096; tc.regs[17] = DATA; tc.regs[20] = 0xAB;
    tc.regs[21] = 0xCD;
    tc.warm = false;
    run_case(&tc);
    dbt_stats before, after;
    dbt_get_stats(ctx, &before);
    /* host-side code change + invalidate (no flush) */
    tc.n = code_k1(tc.code, 16, 17, 21);
    fill_pattern(mem_dbt);
    place_code(mem_dbt, &tc);
    dbt_invalidate_range(ctx, CODE, 64);
    dbt_state *st = dbt_get_state(ctx);
    init_state(st, &tc, false);
    dbt_trap_kind trap = dbt_run(ctx, 0);
    dbt_get_stats(ctx, &after);
    bool ok = trap == DBT_TRAP_BRK && mem_dbt[0x40000] == 0xCD &&
              mem_dbt[0x40000 + 4095] == 0xCD &&
              after.idiom_blocks > before.idiom_blocks;
    g_cases++;
    if (ok) {
        g_pass++;
    } else {
        print_str("FAIL invalidation rerun byte=");
        print_hex(mem_dbt[0x40000]);
        print_str(" idiom_blocks ");
        print_u64(before.idiom_blocks);
        print_str("->");
        print_u64(after.idiom_blocks);
        print_str("\n");
        g_fail++;
    }
    /* SMC self-overwrite: fill-stp pattern = nop;nop over loop head.
     * Scalar SMC exit must invalidate and execute the nops. */
    {
        testcase tc2;
        base_regs(&tc2);
        tc2.name = "smc overwrite own loop with nops";
        tc2.n = code_k3(tc2.code, 1, 9, 0, 14, 18);
        tc2.regs[9] = CODE; /* B = code addr, C=0 */
        tc2.regs[0] = 0;
        tc2.regs[14] = 64;
        tc2.regs[18] = 0xD503201FD503201Full;
        tc2.warm_regs[9] = DATA; tc2.warm_regs[0] = 0;
        tc2.warm_regs[14] = 512;
        tc2.warm_regs[18] = 0xD503201FD503201Full;
        run_case(&tc2);
    }
}

void _start(void) {
    long cc = sys6(222, 0, 4 << 20, 7, 0x22, -1, 0);
    if (cc < 0 && cc > -4096) {
        print_str("mmap code cache failed\n");
        sys3(93, 2, 0, 0);
    }
    dbt_config cfg = {0};
    cfg.guest_mem = mem_dbt;
    cfg.guest_base = BASE;
    cfg.guest_size = GSIZE;
    cfg.code_cache = (uint8_t *)cc;
    cfg.code_cache_size = 4 << 20;
    ctx = dbt_create(&cfg);
    if (!ctx) {
        print_str("dbt_create failed\n");
        sys3(93, 2, 0, 0);
    }
    test_k1();
    test_k3();
    test_k2();
    test_k4();
    test_k5();
    test_alias();
    test_invalidation();
    print_str("idiom_diff: ");
    print_u64(g_cases);
    print_str(" cases, ");
    print_u64(g_pass);
    print_str(" passed, ");
    print_u64(g_fail);
    print_str(" failed, ");
    print_u64(g_skip);
    print_str(" skipped-known\n");
    sys3(93, g_fail ? 1 : 0, 0, 0);
}
