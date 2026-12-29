/* LazyDBT execution smoke test: AArch64, nostdlib, static.
 * Build: clang --target=aarch64-linux-gnu -nostdlib -static
 * Run:   qemu-aarch64-static ./dbt_smoke   (or natively on ARM64)
 *
 * Guest routines (self-contained asm below) are copied into guest RAM,
 * translated by LazyDBT, executed from the code cache, and checked.
 * Return is via RET to a BRK sentinel, so a clean run traps DBT_TRAP_BRK
 * with the result in guest x0. */
#include "dbt.h"
#include "dbt_interp.h"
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


/* Build 12 leaf template differential suite: DBT (leaf engaged
 * via warmup) vs interpreter oracle, full state + memory. */
#define GUEST_BASE 0x10000000ull
#define GUEST_SIZE (1u << 20)
#define SENTINEL (GUEST_BASE + 0x8000)
static uint8_t mem_dbt[GUEST_SIZE], mem_int[GUEST_SIZE];
static uint8_t *code_cache;
static int g_pass, g_fail;
static const uint32_t fib12[] = {
    0xA9BE7BFD,0xA9014FF4,0xAA0003F3,0xF100081F,0x910003FD,
    0x54000062,0xAA1F03F4,0x14000008,0xAA1F03F4,0xD1000660,
    0x97FFFFF6,0xD1000A73,0x8B140014,0xF100067F,0x54FFFF68,
    0x8B140260,0xA9414FF4,0xA8C27BFD,0xD65F03C0};

static dbt_ctx *make(uint8_t *mem, int with_cache) {
    memset(mem, 0, GUEST_SIZE);
    memcpy(mem, fib12, sizeof fib12);
    uint32_t brk = 0xD4200000u;
    memcpy(mem + (SENTINEL - GUEST_BASE), &brk, 4);
    dbt_config cfg = {0};
    cfg.guest_mem = mem; cfg.guest_base = GUEST_BASE;
    cfg.guest_size = GUEST_SIZE;
    cfg.code_cache = code_cache;
    cfg.code_cache_size = 1 << 20;
    (void)with_cache;
    return dbt_create(&cfg);
}
static void setup(dbt_state *st, uint64_t n, uint64_t sp,
                  uint64_t nzcv) {
    memset(st, 0, sizeof *st);
    st->pc = GUEST_BASE; st->sp = sp;
    st->x[0] = n; st->x[30] = SENTINEL;
    st->x[19] = 0x1111; st->x[20] = 0x2222; st->x[29] = 0x3333;
    st->nzcv = nzcv;
}
static void check(const char *name, bool ok, uint64_t got,
                  uint64_t want) {
    if (ok) { g_pass++; print_str("ok   "); }
    else { g_fail++; print_str("FAIL "); }
    print_str(name);
    if (!ok) {
        print_str(" got="); print_hex(got);
        print_str(" want="); print_hex(want);
    }
    print_str("\n");
}
static bool state_eq(dbt_state *a, dbt_state *b) {
    for (int i = 0; i < 31; i++) if (a->x[i] != b->x[i]) return false;
    return a->sp == b->sp && a->pc == b->pc && a->nzcv == b->nzcv;
}

int main(void) {
    long cc = sys6(222, 0, 1 << 20, 7, 0x22, -1, 0);
    if (cc < 0 && cc > -4096) { print_str("mmap fail\n"); return 2; }
    code_cache = (uint8_t *)cc;
    dbt_ctx *dctx = make(mem_dbt, 1);
    dbt_ctx *ictx = make(mem_int, 0);
    dbt_state *dst = dbt_get_state(dctx);
    dbt_state *ist = dbt_get_state(ictx);
    /* Warmup: engage tier-2 leaf. */
    setup(dst, 12, GUEST_BASE + 0x90000, 0);
    dbt_run(dctx, 0);
    dbt_stats stats; dbt_get_stats(dctx, &stats);
    check("leaf engaged", stats.leaf_blocks >= 1,
          stats.leaf_blocks, 1);

    struct { uint64_t n, sp, nzcv; const char *name; } cases[] = {
        {0, GUEST_BASE + 0x90000, 0xA0000000ull, "n=0 nzcv poison"},
        {1, GUEST_BASE + 0x90000, 0x50000000ull, "n=1 nzcv poison"},
        {2, GUEST_BASE + 0x90000, 0, "n=2 boundary"},
        {3, GUEST_BASE + 0x90000, 0, "n=3"},
        {12, GUEST_BASE + 0x90000, 0, "n=12"},
        {1, GUEST_BASE + GUEST_SIZE - 16, 0, "leaf sp window top"},
        {1, GUEST_BASE + 0x90001, 0, "leaf unaligned sp"},
        {1, GUEST_BASE + 16, 0, "leaf sp below base fault"},
        {12, GUEST_BASE + 0x400, 0, "frame near code smc span"},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        /* Reset memory images (stack writes from prior case). */
        memcpy(mem_int, mem_dbt, GUEST_SIZE);
        setup(dst, cases[i].n, cases[i].sp, cases[i].nzcv);
        dbt_trap_kind dt = dbt_run(dctx, 0);
        dbt_state dcopy = *dst;
        setup(ist, cases[i].n, cases[i].sp, cases[i].nzcv);
        dbt_trap_kind it = dbt_interp_run(ictx, 1000000);
        bool mem_eq = true;
        for (uint32_t j = 0; j < GUEST_SIZE; j++)
            if (mem_dbt[j] != mem_int[j]) { mem_eq = false; break; }
        check(cases[i].name,
              dt == it && state_eq(&dcopy, ist) && mem_eq,
              dcopy.x[0], ist->x[0]);
    }
    /* Finite budget: must exit BUDGET, then infinite completes. */
    setup(dst, 12, GUEST_BASE + 0x90000, 0);
    dbt_trap_kind t = dbt_run(dctx, 5);
    check("leaf finite budget", t == DBT_TRAP_BUDGET, t,
          DBT_TRAP_BUDGET);
    setup(dst, 12, GUEST_BASE + 0x90000, 0);
    t = dbt_run(dctx, 0);
    check("leaf after finite completes",
          t == DBT_TRAP_BRK && dst->x[0] == 144, dst->x[0], 144);
    /* dep_end SMC: rewrite exit add only, invalidate that word. */
    uint32_t newadd = 0x8B130260u; /* add x0,x19,x19 */
    memcpy(mem_dbt + 0x3C, &newadd, 4);
    dbt_invalidate_range(dctx, GUEST_BASE + 0x3C, 4);
    setup(dst, 12, GUEST_BASE + 0x90000, 0);
    t = dbt_run(dctx, 0);
    check("leaf dep_end smc rewrite",
          t == DBT_TRAP_BRK && dst->x[0] == 0, dst->x[0], 0);

    print_str("leaf_diff: "); print_u64(g_pass);
    print_str(" passed, "); print_u64(g_fail);
    print_str(" failed\n");
    return g_fail ? 1 : 0;
}
void _start(void) {
    long rc = main();
    sys3(93, rc, 0, 0);
    __builtin_unreachable();
}
