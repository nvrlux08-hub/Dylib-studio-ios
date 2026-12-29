/* LazyDBT execution smoke test: AArch64, nostdlib, static.
 * Build: clang --target=aarch64-linux-gnu -nostdlib -static
 * Run:   qemu-aarch64-static ./dbt_smoke   (or natively on ARM64)
 *
 * Guest routines (self-contained asm below) are copied into guest RAM,
 * translated by LazyDBT, executed from the code cache, and checked.
 * Return is via RET to a BRK sentinel, so a clean run traps DBT_TRAP_BRK
 * with the result in guest x0. */
#include "dbt.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ---- minimal libc ---- */
static uint8_t heap[8 << 20];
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
/* libdbt default icache flush calls __clear_cache (compiler-rt/libc);
 * nostdlib harness provides it. QEMU is coherent; barriers suffice
 * here, real hardware embedders use sys_icache_invalidate via config. */
void __clear_cache(void *begin, void *end) {
    (void)begin; (void)end;
    __asm__ volatile("dsb ish\n isb" ::: "memory");
}

/* ---- syscalls ---- */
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
    sys3(64, 1, (long)s, (long)n); /* write */
}
static void print_u64(uint64_t v) {
    char buf[24];
    int i = 0;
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

/* ---- guest routines (copied into guest RAM; self-contained) ---- */
__asm__(
".text\n"
".globl guest_sum, guest_sum_end\n"
"guest_sum:\n"
" mov x1, #0\n mov x2, #1\n"
"1: cmp x2, x0\n b.gt 2f\n add x1, x1, x2\n add x2, x2, #1\n b 1b\n"
"2: mov x0, x1\n ret\n"
"guest_sum_end:\n"

".globl guest_fib, guest_fib_end\n"
"guest_fib:\n" /* fib(n) iterative */
" mov x1, #0\n mov x2, #1\n"
"1: cbz x0, 2f\n add x3, x1, x2\n mov x1, x2\n mov x2, x3\n sub x0, x0, #1\n b 1b\n"
"2: mov x0, x1\n ret\n"
"guest_fib_end:\n"

".globl guest_memtest, guest_memtest_end\n"
"guest_memtest:\n" /* x0 = guest addr of scratch; returns checksum */
" mov x1, #0x1234\n movk x1, #0x5678, lsl #16\n"
" str x1, [x0]\n ldr x2, [x0]\n"
" stp x1, x2, [x0, #16]\n ldp x3, x4, [x0, #16]\n add x2, x3, x4\n"
" mov w5, #0x80\n strb w5, [x0, #32]\n ldrsb x6, [x0, #32]\n add x2, x2, x6\n"
" mov x7, x0\n ldr x8, [x7, #8]!\n add x2, x2, x7\n sub x2, x2, x0\n" /* +8 from writeback */
" ldr x9, [x0, #40]\n add x2, x2, x9\n" /* zero */
" mov x0, x2\n ret\n"
"guest_memtest_end:\n"

".globl guest_fp, guest_fp_end\n"
"guest_fp:\n"
" fmov d0, #1.5\n fmov d1, #2.0\n fadd d0, d0, d1\n"
" fmul d0, d0, d1\n fcvtzs x0, d0\n ret\n" /* (1.5+2)*2=7 */
"guest_fp_end:\n"

".globl guest_simd, guest_simd_end\n"
"guest_simd:\n"
" movi v0.4s, #3\n movi v1.4s, #4\n add v0.4s, v0.4s, v1.4s\n"
" addv s0, v0.4s\n fmov w0, s0\n ret\n" /* 4*7=28 */
"guest_simd_end:\n"

".globl guest_simd2, guest_simd2_end\n"
"guest_simd2:\n" /* dup/ins/umov + fmla vector */
" mov w1, #5\n dup v0.4s, w1\n mov w2, #7\n ins v0.s[2], w2\n"
" umov w0, v0.s[2]\n ret\n" /* 7 */
"guest_simd2_end:\n"

".globl guest_call, guest_call_end\n"
"guest_call:\n"
" stp x29, x30, [sp, #-16]!\n bl 1f\n add x0, x0, #1\n"
" ldp x29, x30, [sp], #16\n ret\n"
"1: add x0, x0, #41\n ret\n"
"guest_call_end:\n"

".globl guest_nzcv, guest_nzcv_end\n"
"guest_nzcv:\n" /* cmp; load (clobbers host flags in DBT); b.eq */
" cmp x0, #5\n ldr x1, [x2]\n b.eq 1f\n mov x0, #0\n ret\n"
"1: mov x0, #1\n ret\n"
"guest_nzcv_end:\n"

".globl guest_cond, guest_cond_end\n"
"guest_cond:\n" /* adc carry chain + csel + ccmp */
" mov x0, #-1\n adds x0, x0, #1\n adc x0, x0, x0\n" /* x0=1 */
" cmp x0, #1\n mov x1, #10\n mov x2, #20\n csel x0, x1, x2, eq\n" /* 10 */
" ccmp x0, #10, #0, eq\n cinc x0, x0, eq\n ret\n" /* 11 */
"guest_cond_end:\n"

".globl guest_atomic, guest_atomic_end\n"
"guest_atomic:\n" /* x0 = addr (zeroed); ldadd + cas + ldxr/stxr */
" mov x1, #5\n ldadd x1, x2, [x0]\n" /* mem=5, x2=0 */
" mov x3, #5\n mov x4, #9\n cas x3, x4, [x0]\n" /* mem=9, x3=5 */
"1: ldxr x5, [x0]\n add x5, x5, #1\n stxr w6, x5, [x0]\n cbnz w6, 1b\n"
" ldr x0, [x0]\n ret\n" /* 10 */
"guest_atomic_end:\n"

".globl guest_indirect, guest_indirect_end\n"
"guest_indirect:\n"
" adr x1, 1f\n br x1\n mov x0, #0\n ret\n"
"1: mov x0, #9\n ret\n"
"guest_indirect_end:\n"

".globl guest_smc, guest_smc_end\n"
"guest_smc:\n" /* overwrite upcoming insn, then execute it */
" adr x1, 1f\n"
" movz w2, #0x00e0\n movk w2, #0xd280, lsl #16\n" /* mov x0,#7 */
" str w2, [x1]\n"
"1: mov x0, #1\n ret\n"
"guest_smc_end:\n"

".globl guest_divmul, guest_divmul_end\n"
"guest_divmul:\n"
" mov x0, #10\n mov x1, #0\n sdiv x0, x0, x1\n" /* 0 */
" mov x1, #-1\n mov x2, #-1\n umulh x3, x1, x2\n" /* 0xffff...fe */
" add x0, x0, x3\n ret\n"
"guest_divmul_end:\n"

".globl guest_bitfield, guest_bitfield_end\n"
"guest_bitfield:\n"
" mov x0, #0xabcd\n ubfx x0, x0, #4, #8\n" /* 0xbc */
" mov x1, #0xff\n bfi x0, x1, #8, #8\n" /* 0xffbc */
" extr x0, x0, x0, #8\n ret\n" /* ror8: 0xbcff... compute in C */
"guest_bitfield_end:\n"

".globl guest_literal, guest_literal_end\n"
"guest_literal:\n"
" ldr x0, 1f\n ret\n"
"1: .quad 0x1122334455667788\n"
"guest_literal_end:\n"

".globl guest_stack, guest_stack_end\n"
"guest_stack:\n" /* push/pop via sp, pair writeback */
" stp x29, x30, [sp, #-16]!\n mov x29, sp\n"
" mov x0, #42\n ldp x29, x30, [sp], #16\n ret\n"
"guest_stack_end:\n"

".globl guest_inf, guest_inf_end\n"
"guest_inf:\n b .\n"
"guest_inf_end:\n"

".globl guest_fault, guest_fault_end\n"
"guest_fault:\n ldr x0, [x1]\n ret\n"
"guest_fault_end:\n"

".globl guest_wb_fault, guest_wb_fault_end\n"
"guest_wb_fault:\n ldr x0, [x1, #16]!\n ret\n"
"guest_wb_fault_end:\n"

".globl guest_unimpl, guest_unimpl_end\n"
"guest_unimpl:\n .word 0xcec08420\n ret\n" /* sm4e: traps (not on A15) */
"guest_unimpl_end:\n"

".globl guest_icache_loop, guest_icache_loop_end\n"
"guest_icache_loop:\n" /* loop closed by br (indirect back-edge) */
" mov x0, #0\n adr x1, 1f\n mov x2, #10000\n"
"1: add x0, x0, #1\n cmp x0, x2\n b.eq 2f\n br x1\n"
"2: ret\n"
"guest_icache_loop_end:\n"

".globl guest_chain_owner, guest_chain_owner_end\n"
"guest_chain_owner:\n" /* sieve shape: B's back-edge exit owner != entry */
" mov x0, #0\n mov x2, #10000\n mov x3, #5000\n"
"1: add x0, x0, #1\n cmp x0, x2\n b.eq 3f\n"
" cmp x0, x3\n b.ne 1b\n b 1b\n"
"3: ret\n"
"guest_chain_owner_end:\n"

".globl guest_combine, guest_combine_end\n"
"guest_combine:\n" /* adjacent singles -> combined ldp/stp */
" ldr x0, [x1]\n ldr x2, [x1, #8]\n add x0, x0, x2\n"
" str x0, [x1, #16]\n str x2, [x1, #24]\n ret\n"
"guest_combine_end:\n"

".globl guest_combine_fault, guest_combine_fault_end\n"
"guest_combine_fault:\n"
" ldr x0, [x1]\n ldr x2, [x1, #8]\n ret\n"
"guest_combine_fault_end:\n"

".globl guest_ins_elem, guest_ins_elem_end\n"
"guest_ins_elem:\n" /* B6: ins element src lane 0 preserves other lane */
" fmov v0.2d, #1.5\n fmov d3, #2.25\n ins v0.d[1], v3.d[0]\n"
" umov x0, v0.d[0]\n umov x1, v0.d[1]\n"
" movz x2, #0x3ff8, lsl #48\n" /* 1.5 bits */
" cmp x0, x2\n b.ne 1f\n"
" movz x2, #0x4002, lsl #48\n" /* 2.25 bits */
" cmp x1, x2\n b.ne 1f\n mov x0, #7\n ret\n"
"1: mov x0, #0\n ret\n"
"guest_ins_elem_end:\n"

".globl guest_crypto, guest_crypto_end\n"
"guest_crypto:\n" /* AESE zero state -> sbox(0)=0x63; EOR3 0x11^0x22^0x44=0x77 */
" movi v0.16b, #0\n movi v1.16b, #0\n"
" .word 0x4e284820\n" /* aese v0.16b, v1.16b */
" umov w2, v0.b[0]\n"
" mov w1, #0x11\n dup v1.16b, w1\n"
" mov w1, #0x22\n dup v2.16b, w1\n"
" mov w1, #0x44\n dup v3.16b, w1\n"
" .word 0xce020c20\n" /* eor3 v0.16b, v1.16b, v2.16b, v3.16b */
" umov w0, v0.b[0]\n eor w0, w0, w2\n ret\n" /* 0x77^0x63=0x14 */
"guest_crypto_end:\n"

".globl guest_pic_bimorphic, guest_pic_bimorphic_end\n"
"guest_pic_bimorphic:\n" /* qsort shape: leaf ret to 2 call sites
                             alternating + 1 rare third site */
" mov x19, x30\n mov x0, #0\n mov x2, #1000\n"
"1: bl 3f\n"          /* call site A */
" bl 3f\n"            /* call site B */
" subs x2, x2, #1\n b.ne 1b\n"
" bl 3f\n"            /* rare third call site */
" mov x30, x19\n ret\n"
"3: add x0, x0, #1\n ret\n"
"guest_pic_bimorphic_end:\n"
".globl guest_pic_poly, guest_pic_poly_end\n"
"guest_pic_poly:\n" /* 3 call sites round-robin: must demote, stay exact */
" mov x19, x30\n mov x0, #0\n mov x2, #3000\n"
"1: bl 3f\n bl 3f\n bl 3f\n"
" subs x2, x2, #1\n b.ne 1b\n"
" mov x30, x19\n ret\n"
"3: add x0, x0, #1\n ret\n"
"guest_pic_poly_end:\n"
".globl guest_svc, guest_svc_end\n"
"guest_svc:\n svc #0x42\n ret\n"
"guest_svc_end:\n"
);

extern const uint8_t guest_sum[], guest_sum_end[];
extern const uint8_t guest_fib[], guest_fib_end[];
extern const uint8_t guest_memtest[], guest_memtest_end[];
extern const uint8_t guest_fp[], guest_fp_end[];
extern const uint8_t guest_simd[], guest_simd_end[];
extern const uint8_t guest_simd2[], guest_simd2_end[];
extern const uint8_t guest_call[], guest_call_end[];
extern const uint8_t guest_nzcv[], guest_nzcv_end[];
extern const uint8_t guest_cond[], guest_cond_end[];
extern const uint8_t guest_atomic[], guest_atomic_end[];
extern const uint8_t guest_indirect[], guest_indirect_end[];
extern const uint8_t guest_smc[], guest_smc_end[];
extern const uint8_t guest_divmul[], guest_divmul_end[];
extern const uint8_t guest_bitfield[], guest_bitfield_end[];
extern const uint8_t guest_literal[], guest_literal_end[];
extern const uint8_t guest_stack[], guest_stack_end[];
extern const uint8_t guest_inf[], guest_inf_end[];
extern const uint8_t guest_fault[], guest_fault_end[];
extern const uint8_t guest_wb_fault[], guest_wb_fault_end[];
extern const uint8_t guest_unimpl[], guest_unimpl_end[];
extern const uint8_t guest_svc[], guest_svc_end[];
extern const uint8_t guest_pic_bimorphic[], guest_pic_bimorphic_end[];
extern const uint8_t guest_pic_poly[], guest_pic_poly_end[];
extern const uint8_t guest_ins_elem[], guest_ins_elem_end[];
extern const uint8_t guest_crypto[], guest_crypto_end[];
extern const uint8_t guest_combine[], guest_combine_end[];
extern const uint8_t guest_combine_fault[], guest_combine_fault_end[];
extern const uint8_t guest_icache_loop[], guest_icache_loop_end[];
extern const uint8_t guest_chain_owner[], guest_chain_owner_end[];

#include "guest_blob.h"
#define GUEST_BASE 0x10000000ull
#define GUEST_SIZE (1u << 20)
#define SENTINEL (GUEST_BASE + 0x80000)
static uint8_t guest_mem[GUEST_SIZE] __attribute__((aligned(4096)));

static dbt_ctx *ctx;
static int g_pass, g_fail;
static void check(bool cond, const char *name, uint64_t got, uint64_t want) {
    if (cond) { g_pass++; print_str("ok   "); print_str(name); print_str("\n"); }
    else {
        g_fail++;
        print_str("FAIL "); print_str(name);
        print_str(" got="); print_hex(got);
        print_str(" want="); print_hex(want); print_str("\n");
    }
}

/* Copy routine to guest base, run it, expect BRK sentinel + x0 == want. */
static void run_routine(const char *name, const uint8_t *code,
                        const uint8_t *end, uint64_t arg0, uint64_t arg2,
                        uint64_t want) {
    dbt_flush_all(ctx);
    memset(guest_mem, 0, GUEST_SIZE);
    memcpy(guest_mem, code, end - code);
    uint32_t brk = 0xD4200000u;
    memcpy(guest_mem + (SENTINEL - GUEST_BASE), &brk, 4);
    dbt_state *st = dbt_get_state(ctx);
    memset(st, 0, sizeof *st);
    st->pc = GUEST_BASE;
    st->sp = GUEST_BASE + 0x90000;
    st->x[30] = SENTINEL;
    st->x[0] = arg0;
    st->x[2] = arg2;
    dbt_trap_kind trap = dbt_run(ctx, 0);
    check(trap == DBT_TRAP_BRK && st->x[0] == want, name, st->x[0], want);
    if (trap != DBT_TRAP_BRK) {
        print_str("     trap="); print_u64(trap);
        print_str(" pc="); print_hex(st->pc); print_str("\n");
    }
}

void _start(void) {
    /* Code cache: RWX mmap (qemu user-mode supports this). */
    long cc = sys6(222, 0, 1 << 20, 7 /*RWX*/, 0x22 /*PRIVATE|ANON*/, -1, 0);
    if (cc < 0 && cc > -4096) {
        print_str("mmap code cache failed\n");
        sys3(93, 2, 0, 0);
    }
    dbt_config cfg = {0};
    cfg.guest_mem = guest_mem;
    cfg.guest_base = GUEST_BASE;
    cfg.guest_size = GUEST_SIZE;
    cfg.code_cache = (uint8_t *)cc;
    cfg.code_cache_size = 1 << 20;
    ctx = dbt_create(&cfg);
    if (!ctx) { print_str("dbt_create failed\n"); sys3(93, 2, 0, 0); }

    run_routine("sum(100)=5050", guest_sum, guest_sum_end, 100, 0, 5050);
    run_routine("fib(20)=6765", guest_fib, guest_fib_end, 20, 0, 6765);
    run_routine("fp (1.5+2)*2=7", guest_fp, guest_fp_end, 0, 0, 7);
    run_routine("simd add/addv=28", guest_simd, guest_simd_end, 0, 0, 28);
    run_routine("simd dup/ins/umov=7", guest_simd2, guest_simd2_end, 0, 0, 7);
    run_routine("ins elem lane preserve (B6)=7", guest_ins_elem,
                guest_ins_elem_end, 0, 0, 7);
    run_routine("crypto aese/eor3=0x14", guest_crypto,
                guest_crypto_end, 0, 0, 0x14);
    run_routine("call/ret=42", guest_call, guest_call_end, 0, 0, 42);
    /* Bimorphic PIC (build 8): two alternating callers + rare third
     * must not demote (build 7 mono demoted qsort_rec at ret 242);
     * three round-robin callers must demote and stay exact. */
    {
        dbt_stats s0, s1;
        dbt_get_stats(ctx, &s0);
        run_routine("pic bimorphic 2-caller+rare=2001",
                    guest_pic_bimorphic, guest_pic_bimorphic_end,
                    0, 0, 2001);
        dbt_get_stats(ctx, &s1);
        check(s1.pic_demotions == s0.pic_demotions &&
              s1.pic_misses - s0.pic_misses <= 8,
              "pic bimorphic no demote, misses<=8",
              s1.pic_misses - s0.pic_misses, 8);
        dbt_get_stats(ctx, &s0);
        run_routine("pic polymorphic 3-caller=9000",
                    guest_pic_poly, guest_pic_poly_end, 0, 0, 9000);
        dbt_get_stats(ctx, &s1);
        check(s1.pic_demotions > s0.pic_demotions &&
              s1.pic_misses - s0.pic_misses < 400,
              "pic polymorphic demotes, bounded misses",
              s1.pic_misses - s0.pic_misses, 400);
    }
    run_routine("cond adc/csel/ccmp=11", guest_cond, guest_cond_end, 0, 0, 11);
    run_routine("indirect br=9", guest_indirect, guest_indirect_end, 0, 0, 9);
    run_routine("div0/umulh", guest_divmul, guest_divmul_end, 0, 0,
                0xFFFFFFFFFFFFFFFEull);
    uint64_t bf = 0xFFBC;
    bf = (bf >> 8) | (bf << 56); /* extr ror 8 of 0xffbc */
    run_routine("bitfield/extr", guest_bitfield, guest_bitfield_end, 0, 0, bf);
    run_routine("literal load", guest_literal, guest_literal_end, 0, 0,
                0x1122334455667788ull);
    run_routine("stack pair wb=42", guest_stack, guest_stack_end, 0, 0, 42);
    /* mem routine: x0 = scratch guest addr */
    run_routine("mem ld/st/pair/sign-ext/wb", guest_memtest, guest_memtest_end,
                GUEST_BASE + 0x40000, 0,
                0x56781234ull * 2 + (uint64_t)-128 + 8);
    run_routine("nzcv across load (eq)", guest_nzcv, guest_nzcv_end,
                5, GUEST_BASE + 0x40000, 1);
    run_routine("nzcv across load (ne)", guest_nzcv, guest_nzcv_end,
                6, GUEST_BASE + 0x40000, 0);
    run_routine("atomics ldadd/cas/ldxr=10", guest_atomic, guest_atomic_end,
                GUEST_BASE + 0x40000, 0, 10);
    run_routine("guest SMC self-modify=7", guest_smc, guest_smc_end, 0, 0, 7);

    run_routine("compiled C guest_c_main(100)", guest_c_blob,
                guest_c_blob + sizeof guest_c_blob, 100, 0, 51460);

    /* Chaining: run sum twice without flush; second run reuses blocks. */
    {
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, guest_sum, guest_sum_end - guest_sum);
        uint32_t brk = 0xD4200000u;
        memcpy(guest_mem + (SENTINEL - GUEST_BASE), &brk, 4);
        dbt_state *st = dbt_get_state(ctx);
        for (int i = 0; i < 2; i++) {
            memset(st, 0, sizeof *st);
            st->pc = GUEST_BASE;
            st->sp = GUEST_BASE + 0x90000;
            st->x[30] = SENTINEL;
            st->x[0] = 1000;
            dbt_run(ctx, 0);
        }
        dbt_stats stats;
        dbt_get_stats(ctx, &stats);
        check(st->x[0] == 500500 && stats.chain_patches > 0,
              "chaining patches>0, sum(1000)", st->x[0], 500500);
        print_str("     stats: blocks="); print_u64(stats.blocks_translated);
        print_str(" guest_insns="); print_u64(stats.guest_insns_translated);
        print_str(" host_insns="); print_u64(stats.host_insns_emitted);
        print_str(" dispatcher="); print_u64(stats.dispatcher_entries);
        print_str(" chain_patches="); print_u64(stats.chain_patches);
        print_str(" indirect="); print_u64(stats.indirect_exits);
        print_str("\n");
    }

    /* Load/store combining: values + precise edge fault. */
    {
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, guest_combine,
               guest_combine_end - guest_combine);
        uint32_t brk = 0xD4200000u;
        memcpy(guest_mem + (SENTINEL - GUEST_BASE), &brk, 4);
        uint64_t *data = (uint64_t *)(guest_mem + 0x40000);
        data[0] = 30; data[1] = 12;
        dbt_state *st = dbt_get_state(ctx);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE; st->sp = GUEST_BASE + 0x90000;
        st->x[30] = SENTINEL; st->x[1] = GUEST_BASE + 0x40000;
        dbt_trap_kind trap = dbt_run(ctx, 0);
        check(trap == DBT_TRAP_BRK && st->x[0] == 42 &&
              data[2] == 42 && data[3] == 12,
              "ld/st combining ldp/stp", st->x[0], 42);
        /* Edge: first load in-window, second past end. Combined
         * check fails; stub must load x0, fault at second pc,
         * leave x2 untouched. */
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, guest_combine_fault,
               guest_combine_fault_end - guest_combine_fault);
        uint64_t *last = (uint64_t *)(guest_mem + GUEST_SIZE - 8);
        *last = 0x1122;
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE; st->sp = GUEST_BASE + 0x90000;
        st->x[0] = 0xDEAD; st->x[2] = 0xBEEF;
        st->x[1] = GUEST_BASE + GUEST_SIZE - 8;
        trap = dbt_run(ctx, 0);
        check(trap == DBT_TRAP_MEM_FAULT && st->pc == GUEST_BASE + 4 &&
              st->fault_addr == GUEST_BASE + GUEST_SIZE &&
              st->x[0] == 0x1122 && st->x[2] == 0xBEEF,
              "combine fault precise (first load done)", st->x[0], 0x1122);
    }
    /* Budget: infinite loop must exit with BUDGET at loop pc. */
    {
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, guest_inf, guest_inf_end - guest_inf);
        dbt_state *st = dbt_get_state(ctx);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE;
        st->sp = GUEST_BASE + 0x90000;
        dbt_trap_kind trap = dbt_run(ctx, 1000);
        check(trap == DBT_TRAP_BUDGET && st->pc == GUEST_BASE,
              "budget exits inf loop", trap, DBT_TRAP_BUDGET);
    }
    /* Mem fault precise: pc + fault_addr, no dest write. */
    {
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, guest_fault, guest_fault_end - guest_fault);
        dbt_state *st = dbt_get_state(ctx);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE;
        st->sp = GUEST_BASE + 0x90000;
        st->x[0] = 0xDEAD;
        st->x[1] = 0xDEAD0000ull;
        dbt_trap_kind trap = dbt_run(ctx, 0);
        check(trap == DBT_TRAP_MEM_FAULT && st->pc == GUEST_BASE &&
              st->fault_addr == 0xDEAD0000ull && st->x[0] == 0xDEAD,
              "mem fault precise", st->fault_addr, 0xDEAD0000ull);
    }
    /* Writeback fault: base register unchanged. */
    {
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, guest_wb_fault, guest_wb_fault_end - guest_wb_fault);
        dbt_state *st = dbt_get_state(ctx);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE;
        st->sp = GUEST_BASE + 0x90000;
        st->x[1] = 0xDEAD0000ull;
        dbt_trap_kind trap = dbt_run(ctx, 0);
        check(trap == DBT_TRAP_MEM_FAULT && st->x[1] == 0xDEAD0000ull,
              "writeback not applied on fault", st->x[1], 0xDEAD0000ull);
    }
    /* Unimplemented precise: pc + raw encoding. */
    {
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, guest_unimpl, guest_unimpl_end - guest_unimpl);
        dbt_state *st = dbt_get_state(ctx);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE;
        st->sp = GUEST_BASE + 0x90000;
        dbt_trap_kind trap = dbt_run(ctx, 0);
        check(trap == DBT_TRAP_UNIMPLEMENTED && st->pc == GUEST_BASE &&
              st->trap_insn == 0xCEC08420u,
              "unimplemented precise", st->trap_insn, 0xCEC08420u);
    }
    /* SVC trap. */
    {
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, guest_svc, guest_svc_end - guest_svc);
        dbt_state *st = dbt_get_state(ctx);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE;
        st->sp = GUEST_BASE + 0x90000;
        dbt_trap_kind trap = dbt_run(ctx, 0);
        check(trap == DBT_TRAP_SVC && st->pc == GUEST_BASE,
              "svc trap", trap, DBT_TRAP_SVC);
    }
    /* Host-side SMC: modify guest code + invalidate, rerun. */
    {
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, guest_call, guest_call_end - guest_call);
        uint32_t brk = 0xD4200000u;
        memcpy(guest_mem + (SENTINEL - GUEST_BASE), &brk, 4);
        dbt_state *st = dbt_get_state(ctx);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE; st->sp = GUEST_BASE + 0x90000;
        st->x[30] = SENTINEL;
        dbt_run(ctx, 0);
        uint64_t first = st->x[0];
        /* Patch inner add #41 -> add #100 (0x91019100? add x0,x0,#100) */
        uint32_t *words = (uint32_t *)guest_mem;
        for (int i = 0; i < 16; i++)
            if (words[i] == 0x9100A400u) words[i] = 0x91019000u;
        dbt_invalidate_range(ctx, GUEST_BASE, 64);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE; st->sp = GUEST_BASE + 0x90000;
        st->x[30] = SENTINEL;
        dbt_run(ctx, 0);
        check(first == 42 && st->x[0] == 101,
              "host SMC invalidate rerun", st->x[0], 101);
    }

    /* Inline indirect cache: 10000-iteration br-closed loop must stay
     * out of the dispatcher after warmup (misses only). */
    {
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, guest_icache_loop,
               guest_icache_loop_end - guest_icache_loop);
        uint32_t brk = 0xD4200000u;
        memcpy(guest_mem + (SENTINEL - GUEST_BASE), &brk, 4);
        dbt_state *st = dbt_get_state(ctx);
        dbt_stats before, after;
        dbt_get_stats(ctx, &before);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE; st->sp = GUEST_BASE + 0x90000;
        st->x[30] = SENTINEL;
        dbt_trap_kind trap = dbt_run(ctx, 0);
        dbt_get_stats(ctx, &after);
        uint64_t disp = after.dispatcher_entries - before.dispatcher_entries;
        uint64_t ind = after.indirect_exits - before.indirect_exits;
        check(trap == DBT_TRAP_BRK && st->x[0] == 10000 && disp <= 8 &&
              ind <= 4, "icache br loop stays in code", disp, 8);
        print_str("     icache loop dispatcher="); print_u64(disp);
        print_str(" indirect_misses="); print_u64(ind);
        print_str(" fills=");
        print_u64(after.indirect_cache_fills -
                  before.indirect_cache_fills);
        print_str("\n");
        /* Budget still bounds a cache-hit indirect loop. */
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE; st->sp = GUEST_BASE + 0x90000;
        st->x[30] = SENTINEL;
        trap = dbt_run(ctx, 100);
        check(trap == DBT_TRAP_BUDGET && st->x[0] >= 90 &&
              st->x[0] <= 110 && st->pc == GUEST_BASE + 12,
              "budget bounds icache-hit loop", st->x[0], 100);
    }
    /* Chain-owner regression (sieve shape): the hot back-edge exit
     * belongs to a block the dispatcher did not enter; it must still
     * chain, so dispatcher entries stay tiny over 10000 iterations. */
    {
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, guest_chain_owner,
               guest_chain_owner_end - guest_chain_owner);
        uint32_t brk = 0xD4200000u;
        memcpy(guest_mem + (SENTINEL - GUEST_BASE), &brk, 4);
        dbt_state *st = dbt_get_state(ctx);
        dbt_stats before, after;
        dbt_get_stats(ctx, &before);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE; st->sp = GUEST_BASE + 0x90000;
        st->x[30] = SENTINEL;
        dbt_trap_kind trap = dbt_run(ctx, 0);
        dbt_get_stats(ctx, &after);
        uint64_t disp = after.dispatcher_entries - before.dispatcher_entries;
        check(trap == DBT_TRAP_BRK && st->x[0] == 10000 && disp <= 10,
              "chain owner exit patches (sieve shape)", disp, 10);
        print_str("     chain-owner dispatcher="); print_u64(disp);
        print_str("\n");
    }

    /* Build 12 leaf template + dep_end SMC + R4 budget modes:
     * fib shape verbatim; warm run engages tier-2 leaf, result
     * exact; rewriting only the exit add (peeked insn) must
     * invalidate the entry block via dep_end. */
    {
        static const uint32_t fib12[] = {
            0xA9BE7BFD,0xA9014FF4,0xAA0003F3,0xF100081F,0x910003FD,
            0x54000062,0xAA1F03F4,0x14000008,0xAA1F03F4,0xD1000660,
            0x97FFFFF6,0xD1000A73,0x8B140014,0xF100067F,0x54FFFF68,
            0x8B140260,0xA9414FF4,0xA8C27BFD,0xD65F03C0};
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, fib12, sizeof fib12);
        uint32_t brk = 0xD4200000u;
        memcpy(guest_mem + (SENTINEL - GUEST_BASE), &brk, 4);
        dbt_state *st = dbt_get_state(ctx);
        dbt_stats before, after;
        dbt_get_stats(ctx, &before);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE; st->sp = GUEST_BASE + 0x90000;
        st->x[0] = 12; st->x[30] = SENTINEL;
        st->x[19] = 0x1111; st->x[20] = 0x2222;
        dbt_trap_kind trap = dbt_run(ctx, 0);
        dbt_get_stats(ctx, &after);
        check(trap == DBT_TRAP_BRK && st->x[0] == 144,
              "leaf fib(12)=144", st->x[0], 144);
        check(st->x[19] == 0x1111 && st->x[20] == 0x2222 &&
              st->sp == GUEST_BASE + 0x90000,
              "leaf regs/sp restored", st->x[19], 0x1111);
        /* leaf engagement itself is proven in tests/leaf_diff.c
         * (smoke links no interpreter, leaf gate requires it). */
        (void)before; (void)after;
        /* Finite budget across leaf/internal + br-free path. */
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE; st->sp = GUEST_BASE + 0x90000;
        st->x[0] = 12; st->x[30] = SENTINEL;
        trap = dbt_run(ctx, 5);
        check(trap == DBT_TRAP_BUDGET,
              "leaf finite budget exits", trap, DBT_TRAP_BUDGET);
        /* SMC rewrite exit add -> add x0,x19,x19; invalidate only
         * that word. dep_end must drop the leaf entry block. */
        uint32_t newadd = 0x8B130260u;
        memcpy(guest_mem + 0x3C, &newadd, 4);
        dbt_invalidate_range(ctx, GUEST_BASE + 0x3C, 4);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE; st->sp = GUEST_BASE + 0x90000;
        st->x[0] = 12; st->x[30] = SENTINEL;
        trap = dbt_run(ctx, 0);
        /* Exit add now ignores x20: F(12) loop ends x19=0 -> 0.
         * A stale leaf entry would still return 144. */
        check(trap == DBT_TRAP_BRK && st->x[0] == 0,
              "leaf dep_end SMC exit rewrite re-executes",
              st->x[0], 0);
    }

    /* Build 16 win 3 SMC: code page at +0x10000, span
     * [+0x10000,+0x11000). Store below the span (false-positive
     * SMC exit, resume), then into upcoming code: invalidation
     * must make the overwritten insn execute (mov x0,#7). */
    {
        static const uint32_t prog[] = {
            0xB9000022, /* str w2,[x1]        ; x1=+0xf000 below span */
            0xB9100822, /* str w2,[x1,#0x1008]; -> mov at +0x10008 */
            0xD2800020, /* mov x0,#1 (overwritten with mov x0,#7) */
            0xD65F03C0};
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem + 0x10000, prog, sizeof prog);
        uint32_t brk = 0xD4200000u;
        memcpy(guest_mem + (SENTINEL - GUEST_BASE), &brk, 4);
        dbt_state *st = dbt_get_state(ctx);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE + 0x10000; st->sp = GUEST_BASE + 0x90000;
        st->x[30] = SENTINEL;
        st->x[1] = GUEST_BASE + 0xF000;
        st->x[2] = 0xD28000E0u; /* mov x0,#7 */
        dbt_trap_kind trap = dbt_run(ctx, 0);
        check(trap == DBT_TRAP_BRK && st->x[0] == 7,
              "win3 smc below-span then into code invalidates",
              st->x[0], 7);
    }
    /* Proven at span_end, then span_end-8: the inf proof lo=0
     * must not cover -8; the store triggers SMC invalidation. */
    {
        static const uint32_t prog[] = {
            0xF9000022, /* str x2,[x1]      ; x1=span_end, passes */
            0xB81F8022, /* stur w2,[x1,#-8] ; overwrites mov below */
            0xD2800020, /* mov x0,#1 (overwritten with mov x0,#9) */
            0xD65F03C0};
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem + 0x10FF0, prog, sizeof prog);
        uint32_t brk = 0xD4200000u;
        memcpy(guest_mem + (SENTINEL - GUEST_BASE), &brk, 4);
        dbt_state *st = dbt_get_state(ctx);
        dbt_stats before, after;
        dbt_get_stats(ctx, &before);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE + 0x10FF0; st->sp = GUEST_BASE + 0x90000;
        st->x[30] = SENTINEL;
        st->x[1] = GUEST_BASE + 0x11000; /* span_end */
        st->x[2] = 0xD2800120u; /* mov x0,#9 */
        dbt_trap_kind trap = dbt_run(ctx, 0);
        dbt_get_stats(ctx, &after);
        uint32_t tail;
        memcpy(&tail, guest_mem + 0x10FF8, 4);
        check(trap == DBT_TRAP_BRK && st->x[0] == 9 &&
              after.invalidations > before.invalidations &&
              tail == 0xD2800120u,
              "win3 smc span_end proven, span_end-8 triggers",
              after.invalidations - before.invalidations, 1);
    }
    /* Near-top cliff: widened window (lookahead +80) fails the
     * conservative check at top-16; first load still completes
     * precisely (slow replay where interp is linked; exact check
     * in this smoke link), second load faults precise. */
    {
        static const uint32_t prog[] = {
            0xF9400020, /* ldr x0,[x1]     ; x1=top-16, in bounds */
            0xF9402823, /* ldr x3,[x1,#80] ; past top, faults */
            0xD65F03C0};
        dbt_flush_all(ctx);
        memset(guest_mem, 0, GUEST_SIZE);
        memcpy(guest_mem, prog, sizeof prog);
        uint64_t *slot = (uint64_t *)(guest_mem + GUEST_SIZE - 16);
        *slot = 0x1122334455667788ull;
        dbt_state *st = dbt_get_state(ctx);
        memset(st, 0, sizeof *st);
        st->pc = GUEST_BASE; st->sp = GUEST_BASE + 0x90000;
        st->x[0] = 0xDEAD; st->x[3] = 0xBEEF;
        st->x[1] = GUEST_BASE + GUEST_SIZE - 16;
        dbt_trap_kind trap = dbt_run(ctx, 0);
        check(trap == DBT_TRAP_MEM_FAULT && st->pc == GUEST_BASE + 4 &&
              st->fault_addr == GUEST_BASE + GUEST_SIZE + 64 &&
              st->x[0] == 0x1122334455667788ull && st->x[3] == 0xBEEF,
              "win3 near-top cliff precise fault", st->x[0],
              0x1122334455667788ull);
    }

    print_str("dbt_smoke: ");
    print_u64(g_pass); print_str(" passed, ");
    print_u64(g_fail); print_str(" failed\n");
    sys3(93, g_fail ? 1 : 0, 0, 0);
}
