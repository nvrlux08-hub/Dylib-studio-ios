/* Local metrics harness: aarch64 Linux, nostdlib, run under
 * qemu-aarch64-static. Runs each guest benchmark through the DBT core
 * and reports CODE-QUALITY metrics from dbt_get_stats: host insns per
 * guest insn (translated), blocks, dispatcher entries, chain
 * patches/hits, indirect exits. Verifies checksums vs pinned values.
 *
 * NO wall-clock claims: qemu emulation speed says nothing about
 * on-device DBT speed. The speed proof is the iOS IPA.
 *
 * Usage (under qemu): metrics [--interp] [bench_name]
 *   --interp also runs the reference interpreter (VERY slow under
 *   qemu: emulating an interpreter; opt-in only).
 */
#include "bench_common.h"
#include "bench_runner.h"
#include "guest_blobs.h"
#include <stdint.h>

/* ---- raw syscalls (aarch64 Linux) ---- */
static long sys3(long n, long a, long b, long c) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
static long sys6(long n, long a, long b, long c, long d, long e, long f) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
}
#define SYS_write 64
#define SYS_mmap  222
#define SYS_exit  93

static size_t xstrlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static void putstr(const char *s) { sys3(SYS_write, 1, (long)s, (long)xstrlen(s)); }
static void putu64(uint64_t v) {
    char buf[24]; int i = 23; buf[i] = 0;
    if (!v) { putstr("0"); return; }
    while (v) { buf[--i] = (char)('0' + v % 10); v /= 10; }
    putstr(buf + i);
}
static void puthex64(uint64_t v) {
    char buf[17]; const char *h = "0123456789abcdef";
    for (int i = 15; i >= 0; i--) { buf[i] = h[v & 15]; v >>= 4; }
    buf[16] = 0; putstr(buf);
}
/* ratio with 3 decimals, integer math */
static void putratio(uint64_t num, uint64_t den) {
    if (!den) { putstr("n/a"); return; }
    putu64(num / den); putstr(".");
    uint64_t frac = (num % den) * 1000 / den;
    if (frac < 100) putstr("0");
    if (frac < 10) putstr("0");
    putu64(frac);
}

/* libc bits the runner/core may reference (nostdlib) */
void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *dd = d; const uint8_t *ss = s;
    while (n--) *dd++ = *ss++;
    return d;
}
void *memmove(void *d, const void *s, size_t n) {
    uint8_t *dd = d; const uint8_t *ss = s;
    if (dd < ss) while (n--) *dd++ = *ss++;
    else while (n--) dd[n] = ss[n];
    return d;
}
void *memset(void *d, int c, size_t n) {
    uint8_t *dd = d;
    while (n--) *dd++ = (uint8_t)c;
    return d;
}
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = a, *y = b;
    while (n--) { if (*x != *y) return *x - *y; x++; y++; }
    return 0;
}
size_t strlen(const char *s) { return xstrlen(s); }

static void icache_flush(void *p, size_t n) {
    __builtin___clear_cache((char *)p, (char *)p + n);
}

static int streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

__attribute__((naked)) void _start(void) {
    __asm__ volatile("mov x0, sp\n bl metrics_main\n");
}
void metrics_main(long *sp) {
    long argc = sp[0];
    char **argv = (char **)(sp + 1);
    int do_interp = 0;
    const char *only = 0;
    for (long i = 1; i < argc; i++) {
        if (streq(argv[i], "--interp")) do_interp = 1;
        else only = argv[i];
    }

    /* guest RAM RW, code cache RWX (qemu-user allows; iOS uses MAP_JIT) */
    uint8_t *guest = (uint8_t *)sys6(SYS_mmap, 0, BENCH_GUEST_SIZE,
                                     1 | 2, 0x22, -1, 0); /* PROT_RW, MAP_PRIVATE|ANON */
    uint8_t *cache = (uint8_t *)sys6(SYS_mmap, 0, 8u << 20,
                                     1 | 2 | 4, 0x22, -1, 0); /* PROT_RWX */
    if ((long)guest < 0 || (long)cache < 0) {
        putstr("mmap failed\n");
        sys3(SYS_exit, 2, 0, 0);
    }

    putstr("LazyDBT local metrics (qemu-aarch64; code quality only, NO wall-clock)\n");
    int fail = 0;
    for (int i = 0; i < bench_count; i++) {
        const bench_desc *b = &bench_registry[i];
        if (only && !streq(only, b->name)) continue;
        const guest_blob_desc *blob = 0;
        for (int j = 0; j < guest_blob_count; j++)
            if (streq(guest_blobs[j].name, b->name)) blob = &guest_blobs[j];
        if (!blob) { putstr(b->name); putstr(": no blob\n"); fail = 1; continue; }

        bench_guest_result r;
        int rc = bench_run_guest(blob->data, blob->len, 0, guest,
                                 cache, 0, 8u << 20, icache_flush, 0, &r);
        putstr(b->name); putstr(" dbt: ");
        if (rc != 0) { putstr("setup failed (dbt_create NULL)\n"); fail = 1; continue; }
        if (!r.ok) {
            putstr("TRAP kind="); putu64((uint64_t)r.trap);
            putstr(" pc=0x"); puthex64(r.trap_pc);
            putstr(" insn=0x"); puthex64(r.trap_insn);
            putstr("\n"); fail = 1;
            if (!do_interp) continue;
            goto interp_part;
        }
        int sum_ok = (r.checksum == b->expected);
        if (!sum_ok) fail = 1;
        putstr("checksum="); puthex64(r.checksum);
        putstr(sum_ok ? " OK" : " MISMATCH");
        putstr(" blocks="); putu64(r.stats.blocks_translated);
        putstr(" guest_insns_xlated="); putu64(r.stats.guest_insns_translated);
        putstr(" host_insns_emitted="); putu64(r.stats.host_insns_emitted);
        putstr(" host/guest_live="); putratio(r.stats.host_insns_live,
                                         r.stats.guest_insns_live);
        putstr(" host/guest_cum="); putratio(r.stats.host_insns_emitted,
                                         r.stats.guest_insns_translated);
        putstr(" dispatcher="); putu64(r.stats.dispatcher_entries);
        putstr(" chain_patches="); putu64(r.stats.chain_patches);
        putstr(" indirect="); putu64(r.stats.indirect_exits);
        putstr(" mem_slow="); putu64(r.stats.mem_slow_exits);
        putstr(" mem_checks="); putu64(r.stats.mem_checks_emitted);
        putstr(" mem_proven="); putu64(r.stats.mem_proven_emitted);
        putstr(" smc_checks="); putu64(r.stats.smc_checks_emitted);
        putstr(" spill_ld="); putu64(r.stats.spill_loads_emitted);
        putstr(" spill_st="); putu64(r.stats.spill_stores_emitted);
        putstr(" helper_calls=");
        putu64(r.stats.dispatcher_entries + r.stats.indirect_exits +
               r.stats.mem_slow_exits);
        putstr(" invalidations="); putu64(r.stats.invalidations);
        putstr(" reopt="); putu64(r.stats.reopt_blocks);
        putstr(" traps="); putu64(r.stats.traps);
        putstr(" cache_used="); putu64(r.stats.code_cache_used);
        putstr("\n");

        if (do_interp) {
        interp_part:;
            bench_guest_result ri;
            rc = bench_run_guest(blob->data, blob->len, 1, guest,
                                 cache, 0, 8u << 20, icache_flush, 0, &ri);
            putstr(b->name); putstr(" interp: ");
            if (rc != 0 || !ri.ok) {
                putstr("TRAP kind="); putu64((uint64_t)ri.trap);
                putstr(" pc=0x"); puthex64(ri.trap_pc);
                putstr(" insn=0x"); puthex64(ri.trap_insn);
                putstr("\n"); fail = 1;
            } else {
                int ok2 = (ri.checksum == b->expected);
                if (!ok2) fail = 1;
                putstr("checksum="); puthex64(ri.checksum);
                putstr(ok2 ? " OK\n" : " MISMATCH\n");
            }
        }
    }
    putstr(fail ? "RESULT: FAIL\n" : "RESULT: PASS\n");
    sys3(SYS_exit, fail, 0, 0);
}

/* ---- libc shims for core/interpreter (nostdlib under qemu) ---- */
int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (uint8_t)*a - (uint8_t)*b;
}
void abort(void) { putstr("abort()\n"); sys3(SYS_exit, 134, 0, 0); __builtin_unreachable(); }

/* bump allocator over a 64 MiB mmap arena (free is a no-op) */
static uint8_t *g_arena, *g_arena_ptr, *g_arena_end;
void *malloc(size_t n) {
    if (!g_arena) {
        g_arena = (uint8_t *)sys6(SYS_mmap, 0, 64u << 20, 1 | 2, 0x22, -1, 0);
        g_arena_ptr = g_arena;
        g_arena_end = g_arena + (64u << 20);
    }
    n = (n + 15) & ~(size_t)15;
    if (g_arena_ptr + n > g_arena_end) return 0;
    void *p = g_arena_ptr;
    g_arena_ptr += n;
    return p;
}
void *calloc(size_t a, size_t b) {
    void *p = malloc(a * b);
    if (p) memset(p, 0, a * b);
    return p;
}
void *realloc(void *old, size_t n) {
    void *p = malloc(n);
    if (p && old) memcpy(p, old, n);
    return p;
}
void free(void *p) { (void)p; }

/* fenv via FPCR/FPSR (aarch64) */
int fegetround(void) {
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    return (int)(fpcr & 0xc00000ull);
}
int fesetround(int mode) {
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    fpcr = (fpcr & ~0xc00000ull) | (uint64_t)(mode & 0xc00000);
    __asm__ volatile("msr fpcr, %0" ::"r"(fpcr));
    return 0;
}
int feclearexcept(int mask) {
    uint64_t fpsr;
    __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
    fpsr &= ~(uint64_t)(mask & 0x1f);
    __asm__ volatile("msr fpsr, %0" ::"r"(fpsr));
    return 0;
}
int fetestexcept(int mask) {
    uint64_t fpsr;
    __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
    return (int)(fpsr & (uint64_t)(mask & 0x1f));
}
int feraiseexcept(int mask) {
    uint64_t fpsr;
    __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
    fpsr |= (uint64_t)(mask & 0x1f);
    __asm__ volatile("msr fpsr, %0" ::"r"(fpsr));
    return 0;
}

/* libm via single instructions */
double sqrt(double x) { return __builtin_sqrt(x); }
float sqrtf(float x) { return __builtin_sqrtf(x); }
double fabs(double x) { return __builtin_fabs(x); }
float fabsf(float x) { return __builtin_fabsf(x); }
double fma(double a, double b, double c) { return __builtin_fma(a, b, c); }
float fmaf(float a, float b, float c) { return __builtin_fmaf(a, b, c); }
double nearbyint(double x) { return __builtin_nearbyint(x); }
float nearbyintf(float x) { return __builtin_nearbyintf(x); }
double rint(double x) { return __builtin_rint(x); }
float rintf(float x) { return __builtin_rintf(x); }

double ceil(double x) { return __builtin_ceil(x); }
float ceilf(float x) { return __builtin_ceilf(x); }
double floor(double x) { return __builtin_floor(x); }
float floorf(float x) { return __builtin_floorf(x); }
double trunc(double x) { return __builtin_trunc(x); }
float truncf(float x) { return __builtin_truncf(x); }

/* __float128 (long double) helpers via bit manipulation — no compiler-rt
 * for aarch64 here. Only the interpreter's FP fixed-point paths use
 * these; integer benchmarks never touch them. */
typedef union { long double f; __uint128_t u; } q128;
long double fabsl(long double x) { q128 q = {x}; q.u &= ~((__uint128_t)1 << 127); return q.f; }
long double ldexpl(long double x, int n) {
    q128 q = {x};
    int exp = (int)((q.u >> 112) & 0x7fff);
    if (exp == 0 || exp == 0x7fff) return x; /* zero/subnormal/nan/inf */
    exp += n;
    if (exp >= 0x7fff) { q.u = (q.u & ((__uint128_t)1 << 127)) | ((__uint128_t)0x7fff << 112); return q.f; }
    if (exp <= 0) { q.u &= (__uint128_t)1 << 127; return q.f; }
    q.u = (q.u & ~((__uint128_t)0x7fff << 112)) | ((__uint128_t)exp << 112);
    return q.f;
}
static long double quad_round(long double x, int mode) {
    /* mode: 0 trunc, 1 ceil, 2 floor, 3 nearbyint (ties to even) */
    q128 q = {x};
    int sign = (int)(q.u >> 127);
    int exp = (int)((q.u >> 112) & 0x7fff);
    __uint128_t mant = q.u & (((__uint128_t)1 << 112) - 1);
    if (exp == 0x7fff) return x;                 /* nan/inf */
    int e = exp - 16383;
    if (e >= 112) return x;                      /* already integral */
    q128 one = {1.0L}, zero = {0.0L};
    if (sign) { one.u |= (__uint128_t)1 << 127; zero.u |= (__uint128_t)1 << 127; }
    if (exp == 0 && mant == 0) return x;         /* zero */
    if (e < 0) {
        if (mode == 0) return zero.f;
        if (mode == 1) return sign ? zero.f : one.f;
        if (mode == 2) return sign ? one.f : zero.f;
        /* nearbyint: |x| vs 0.5 */
        q128 half = {0.5L};
        __uint128_t ax = q.u & ~((__uint128_t)1 << 127);
        return ax > half.u ? one.f : zero.f;
    }
    int frac_bits = 112 - e;
    __uint128_t frac_mask = (((__uint128_t)1 << frac_bits) - 1);
    __uint128_t frac = mant & frac_mask;
    if (!frac) return x;
    q.u &= ~frac_mask;                           /* truncated value */
    int up = 0;                                  /* away from zero */
    if (mode == 1) up = !sign;
    else if (mode == 2) up = sign;
    else if (mode == 3) {
        __uint128_t half = (__uint128_t)1 << (frac_bits - 1);
        if (frac > half) up = 1;
        else if (frac == half && (mant & ((__uint128_t)1 << frac_bits))) up = 1;
    }
    if (up) {
        /* add one ulp of the integer part: increment mantissa field,
         * carrying into exponent naturally via the packed layout */
        q.u += (__uint128_t)1 << frac_bits;
    }
    return q.f;
}
long double truncl(long double x) { return quad_round(x, 0); }
long double ceill(long double x) { return quad_round(x, 1); }
long double floorl(long double x) { return quad_round(x, 2); }
long double nearbyintl(long double x) { return quad_round(x, 3); }
double copysign(double x, double y) { return __builtin_copysign(x, y); }
float copysignf(float x, float y) { return __builtin_copysignf(x, y); }

/* ---- compiler-rt __float128 subset (interpreter FP paths) ----
 * Correct RNE add/mul via __uint128_t mantissa arithmetic; conversions
 * and comparisons exact. Integer benchmarks never call these. */
void __clear_cache(void *start, void *end) {
    uintptr_t s = (uintptr_t)start & ~63ull, e = (uintptr_t)end;
    for (uintptr_t p = s; p < e; p += 64)
        __asm__ volatile("dc cvau, %0" ::"r"(p));
    __asm__ volatile("dsb ish");
    for (uintptr_t p = s; p < e; p += 64)
        __asm__ volatile("ic ivau, %0" ::"r"(p));
    __asm__ volatile("dsb ish; isb");
}
typedef struct { int sign; int exp; __uint128_t mant; } qparts; /* mant: 113 bits incl implicit, or 0 */
static qparts q_unpack(long double x) {
    q128 q = {x};
    qparts p;
    p.sign = (int)(q.u >> 127);
    p.exp = (int)((q.u >> 112) & 0x7fff);
    __uint128_t frac = q.u & (((__uint128_t)1 << 112) - 1);
    if (p.exp == 0) { p.mant = frac; if (frac) p.exp = 1; }
    else p.mant = frac | ((__uint128_t)1 << 112);
    return p;
}
static long double q_pack(int sign, int exp, __uint128_t mant) {
    /* mant normalized: bit112 set (or zero); exp biased */
    q128 q;
    if (!mant) { q.u = (__uint128_t)sign << 127; return q.f; }
    if (exp >= 0x7fff) { q.u = ((__uint128_t)sign << 127) | ((__uint128_t)0x7fff << 112); return q.f; }
    if (exp <= 0) { /* flush to zero (subnormal quad: not hit by interp paths) */
        q.u = (__uint128_t)sign << 127; return q.f; }
    q.u = ((__uint128_t)sign << 127) | ((__uint128_t)exp << 112) |
          (mant & (((__uint128_t)1 << 112) - 1));
    return q.f;
}
static int q_isnan(qparts p) { return p.exp == 0x7fff && (p.mant & (((__uint128_t)1 << 112) - 1)); }
static int q_isinf(qparts p) { return p.exp == 0x7fff && !(p.mant & (((__uint128_t)1 << 112) - 1)); }

long double __extenddftf2(double x) {
    union { double d; uint64_t u; } v = {x};
    int sign = (int)(v.u >> 63);
    int exp = (int)((v.u >> 52) & 0x7ff);
    uint64_t frac = v.u & ((1ull << 52) - 1);
    if (exp == 0x7ff) {
        q128 q; q.u = ((__uint128_t)sign << 127) | ((__uint128_t)0x7fff << 112) |
                       ((__uint128_t)frac << 60);
        return q.f;
    }
    if (exp == 0) {
        if (!frac) return q_pack(sign, 0, 0);
        int e = -1022;
        __uint128_t m = frac;
        while (!(m & (1ull << 52))) { m <<= 1; e--; }
        return q_pack(sign, e + 16383, m << 60);
    }
    return q_pack(sign, exp - 1023 + 16383, ((__uint128_t)(frac | (1ull << 52))) << 60);
}
double __trunctfdf2(long double x) {
    qparts p = q_unpack(x);
    union { double d; uint64_t u; } v;
    if (q_isnan(p)) { v.u = ((uint64_t)p.sign << 63) | (0x7ffull << 52) | (1ull << 51); return v.d; }
    if (q_isinf(p)) { v.u = ((uint64_t)p.sign << 63) | (0x7ffull << 52); return v.d; }
    if (!p.mant) { v.u = (uint64_t)p.sign << 63; return v.d; }
    int e = p.exp - 16383;
    if (e > 1023) { v.u = ((uint64_t)p.sign << 63) | (0x7ffull << 52); return v.d; }
    if (e < -1075) { v.u = (uint64_t)p.sign << 63; return v.d; }
    /* round mantissa 113 -> 53 bits RNE (subnormal handled by shift) */
    int shift = 60;
    if (e < -1022) shift += (-1022 - e);
    __uint128_t m = p.mant;
    __uint128_t keep = m >> shift;
    __uint128_t rem = m & (((__uint128_t)1 << shift) - 1);
    __uint128_t half = (__uint128_t)1 << (shift - 1);
    if (rem > half || (rem == half && (keep & 1))) keep++;
    if (e < -1022) { v.u = ((uint64_t)p.sign << 63) | (uint64_t)keep; return v.d; }
    if (keep >> 53) { keep >>= 1; e++; if (e > 1023) { v.u = ((uint64_t)p.sign << 63) | (0x7ffull << 52); return v.d; } }
    v.u = ((uint64_t)p.sign << 63) | ((uint64_t)(e + 1023) << 52) |
          ((uint64_t)keep & ((1ull << 52) - 1));
    return v.d;
}
long double __floatunditf(uint64_t x) {
    if (!x) return 0.0L;
    int e = 63 - __builtin_clzll(x);
    __uint128_t m = (__uint128_t)x << (112 - e);
    return q_pack(0, e + 16383, m);
}
long double __floatditf(int64_t x) {
    if (x >= 0) return __floatunditf((uint64_t)x);
    q128 q = {__floatunditf((uint64_t)(-x))};
    q.u |= (__uint128_t)1 << 127;
    return q.f;
}
static int q_cmp(long double a, long double b) {
    qparts pa = q_unpack(a), pb = q_unpack(b);
    if (q_isnan(pa) || q_isnan(pb)) return 2; /* unordered */
    if (!pa.mant && !pb.mant) return 0;
    if (pa.sign != pb.sign) return pa.sign ? -1 : 1;
    int c;
    if (pa.exp != pb.exp) c = pa.exp < pb.exp ? -1 : 1;
    else if (pa.mant != pb.mant) c = pa.mant < pb.mant ? -1 : 1;
    else c = 0;
    return pa.sign ? -c : c;
}
int __eqtf2(long double a, long double b) { int c = q_cmp(a, b); return c == 2 ? 1 : c; }
int __netf2(long double a, long double b) { int c = q_cmp(a, b); return c == 2 ? 1 : c; }
int __lttf2(long double a, long double b) { int c = q_cmp(a, b); return c == 2 ? 1 : c; }
int __letf2(long double a, long double b) { int c = q_cmp(a, b); return c == 2 ? 1 : c; }
int __gttf2(long double a, long double b) { int c = q_cmp(a, b); return c == 2 ? -1 : c; }
int __getf2(long double a, long double b) { int c = q_cmp(a, b); return c == 2 ? -1 : c; }
int __unordtf2(long double a, long double b) { return q_cmp(a, b) == 2; }

long double __addtf3(long double a, long double b) {
    qparts pa = q_unpack(a), pb = q_unpack(b);
    if (q_isnan(pa)) return a;
    if (q_isnan(pb)) return b;
    if (q_isinf(pa) || q_isinf(pb)) {
        if (q_isinf(pa) && q_isinf(pb) && pa.sign != pb.sign) {
            q128 q; q.u = ((__uint128_t)0x7fff << 112) | ((__uint128_t)1 << 111);
            return q.f;
        }
        return q_isinf(pa) ? a : b;
    }
    if (!pa.mant) return b;
    if (!pb.mant) return a;
    /* work with 3 extra bits (guard/round/sticky) in 128-bit mantissa:
     * shift mantissas left 3 (113->116 bits), align, add/sub, round. */
    if (pa.exp < pb.exp) { qparts t = pa; pa = pb; pb = t; }
    int diff = pa.exp - pb.exp;
    __uint128_t ma = pa.mant << 3;
    __uint128_t mb = pb.mant << 3;
    if (diff > 0) {
        if (diff >= 127) mb = 1; /* sticky only */
        else {
            __uint128_t lost = mb & (((__uint128_t)1 << diff) - 1);
            mb >>= diff;
            if (lost) mb |= 1;
        }
    }
    __uint128_t mr;
    int sign;
    if (pa.sign == pb.sign) { mr = ma + mb; sign = pa.sign; }
    else if (ma >= mb) { mr = ma - mb; sign = pa.sign; }
    else { mr = mb - ma; sign = pb.sign; }
    if (!mr) return 0.0L;
    int exp = pa.exp;
    while (mr >> 116) { /* carry: shift right, keep sticky */
        int sticky = (int)(mr & 1);
        mr = (mr >> 1) | sticky;
        exp++;
    }
    while (!(mr & ((__uint128_t)1 << 115))) { mr <<= 1; exp--; }
    /* round 116 -> 113 bits RNE */
    __uint128_t keep = mr >> 3;
    int rem = (int)(mr & 7);
    if (rem > 4 || (rem == 4 && (keep & 1))) {
        keep++;
        if (keep >> 113) { keep >>= 1; exp++; }
    }
    return q_pack(sign, exp, keep);
}
long double __subtf3(long double a, long double b) {
    q128 q = {b}; q.u ^= (__uint128_t)1 << 127;
    return __addtf3(a, q.f);
}
long double __multf3(long double a, long double b) {
    qparts pa = q_unpack(a), pb = q_unpack(b);
    int sign = pa.sign ^ pb.sign;
    if (q_isnan(pa)) return a;
    if (q_isnan(pb)) return b;
    if (q_isinf(pa) || q_isinf(pb)) {
        if (!pa.mant || !pb.mant) {
            q128 q; q.u = ((__uint128_t)0x7fff << 112) | ((__uint128_t)1 << 111);
            return q.f;
        }
        return q_pack(sign, 0x7fff, (__uint128_t)1 << 112);
    }
    if (!pa.mant || !pb.mant) return q_pack(sign, 0, 0);
    /* 113x113 -> 226-bit product via 64-bit limbs into 4 words */
    uint64_t A[2] = {(uint64_t)pa.mant, (uint64_t)(pa.mant >> 64)};
    uint64_t B[2] = {(uint64_t)pb.mant, (uint64_t)(pb.mant >> 64)};
    __uint128_t P[4] = {0, 0, 0, 0};
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++)
            P[i + j] += (__uint128_t)A[i] * B[j];
    for (int i = 0; i < 3; i++) { P[i + 1] += P[i] >> 64; P[i] &= (uint64_t)-1; }
    /* product in P[3..0] (each <2^64), value = mant_a*mant_b, each
     * mant in [2^112, 2^113), product in [2^224, 2^226) */
    int exp = pa.exp + pb.exp - 16383;
    /* normalize: want top bit at position 225 (value/2^112 in [2^112,2^113))
     * i.e. if product >= 2^225, shift right 1 and exp++ */
    int shift; /* bits to drop to get 113-bit mantissa + 3 round bits = 116 */
    if (P[3] >> (225 - 192)) shift = 226 - 116; /* >=2^225 */
    else shift = 225 - 116;
    if (shift == 226 - 116) exp++;
    /* extract bits [shift, shift+116) and sticky below shift */
    __uint128_t mr = 0;
    int sticky = 0;
    for (int i = 0; i < 116; i++) {
        int bitpos = shift + i;
        int bit = (int)((P[bitpos / 64] >> (bitpos % 64)) & 1);
        if (bit) mr |= (__uint128_t)1 << i;
    }
    for (int i = 0; i < shift; i++)
        if ((P[i / 64] >> (i % 64)) & 1) { sticky = 1; break; }
    if (sticky) mr |= 1;
    __uint128_t keep = mr >> 3;
    int rem = (int)(mr & 7);
    if (rem > 4 || (rem == 4 && (keep & 1))) {
        keep++;
        if (keep >> 113) { keep >>= 1; exp++; }
    }
    return q_pack(sign, exp, keep);
}
uint64_t __fixunstfdi(long double x) {
    qparts p = q_unpack(x);
    if (q_isnan(p) || p.sign || !p.mant) return 0;
    int e = p.exp - 16383;
    if (e < 0) return 0;
    if (e >= 64) return (uint64_t)-1;
    if (e >= 112) return (uint64_t)(p.mant << (e - 112));
    return (uint64_t)(p.mant >> (112 - e));
}
int64_t __fixtfdi(long double x) {
    qparts p = q_unpack(x);
    if (q_isnan(p)) return 0;
    uint64_t mag = __fixunstfdi(fabsl(x));
    if (!p.sign) return mag > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)mag;
    return mag >= (uint64_t)1 << 63 ? INT64_MIN : -(int64_t)mag;
}
