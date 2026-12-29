/* LazyDBT iOS JIT harness — standalone, not packaged.
 *
 * Exercises the dbt_config embedder contract end to end on an
 * iOS-target build: MAP_JIT code-cache alloc, code_writable toggle
 * (pthread_jit_write_protect_np via dlsym, as in DBTBench cbench.c —
 * the iOS SDK header gates the declaration as macOS-only),
 * icache_flush (sys_icache_invalidate), create/run/trap,
 * invalidate + rerun, flush-all + rerun, destroy.
 *
 * Guest: mov x0,#42; svc #0  at guest_base. Expect DBT_TRAP_SVC,
 * x0=42, pc at the svc. Then the guest word is patched to
 * mov x0,#7 (host write to guest code), dbt_invalidate_range called,
 * rerun must observe x0=7 (SMC/host-write invalidation path).
 * Then dbt_flush_all + rerun must still give x0=7.
 *
 * Compile-check verified 2026-12-22 (no iPhoneOS SDK headers on the
 * dev VM — Xcode_27.1.xip is present but SDK not extracted; Apple
 * APIs declared below matching SDK signatures, freestanding shims
 * for libc headers):
 *   clang --target=arm64-apple-ios17.0 -ffreestanding -nostdinc \
 *     -I/usr/lib/llvm-23/lib/clang/23/include -Itests/freestanding \
 *     -Isrc -Wall -Wextra -c ios/jit_harness.c -o /tmp/jit_harness.o
 * On a Mac with Xcode, build against the real iPhoneOS SDK and link
 * src/dbt_*.c + trampoline; run inside an app with JIT enabled
 * (StikDebug/StikJIT attach or TrollStore — see INTEGRATION.md).
 * This file is a prototype of the embedder side only; it does not
 * prove on-device JIT availability.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

#include "dbt.h"

/* --- Apple/POSIX APIs (SDK signatures; declared here so the file
 * compile-checks without SDK headers) --- */
#define PROT_READ  0x1
#define PROT_WRITE 0x2
#define PROT_EXEC  0x4
#define MAP_PRIVATE 0x0002
#define MAP_ANON    0x1000
#define MAP_JIT     0x0800
#define MAP_FAILED  ((void *)-1)
extern void *mmap(void *, size_t, int, int, int, long long);
extern int munmap(void *, size_t);
extern void sys_icache_invalidate(void *, size_t);
extern void *dlsym(void *, const char *);
#define RTLD_DEFAULT ((void *)0)

static void (*g_jit_write_protect)(int);

static void cb_icache_flush(void *p, size_t n) {
    sys_icache_invalidate(p, n);
}
static void cb_code_writable(bool writable) {
    /* Per-thread toggle: only the vCPU thread that emits/patches may
     * call this, and it must flip back before executing guest code
     * on the same thread. See INTEGRATION.md threading section. */
    if (g_jit_write_protect) g_jit_write_protect(writable ? 0 : 1);
}

#define GUEST_BASE 0x10000000ull
#define GUEST_SIZE (1u << 20)
#define CODE_CACHE_SIZE (4u << 20)

static uint8_t g_guest_mem[GUEST_SIZE];

int lazydbt_ios_jit_harness(void) {
    g_jit_write_protect =
        (void (*)(int))dlsym(RTLD_DEFAULT, "pthread_jit_write_protect_np");

    /* Code cache: one MAP_JIT region, max size up front. On
     * TXM/SPTM devices (A15+ / iOS 26) each page may need debugger
     * authorisation before first execute — allocate once, never
     * grow. See INTEGRATION.md. */
    uint8_t *code = mmap(NULL, CODE_CACHE_SIZE,
                         PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (code == MAP_FAILED) return 1;

    /* Guest program: mov x0,#42 ; svc #0 */
    uint32_t *g = (uint32_t *)g_guest_mem;
    g[0] = 0xd2800540u; /* mov x0, #42 */
    g[1] = 0xd4000001u; /* svc #0 */

    dbt_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.guest_mem = g_guest_mem;
    cfg.guest_base = GUEST_BASE;
    cfg.guest_size = GUEST_SIZE;
    cfg.code_cache = code;
    cfg.code_cache_size = CODE_CACHE_SIZE;
    cfg.icache_flush = cb_icache_flush;
    cfg.code_writable = cb_code_writable;
    cfg.wrap_mask_memory = false;

    dbt_ctx *ctx = dbt_create(&cfg);
    if (!ctx) { munmap(code, CODE_CACHE_SIZE); return 2; }
    dbt_state *st = dbt_get_state(ctx);

    int rc = 0;
    st->pc = GUEST_BASE;
    st->sp = GUEST_BASE + GUEST_SIZE - 16;
    if (dbt_run(ctx, 0) != DBT_TRAP_SVC || st->x[0] != 42 ||
        st->pc != GUEST_BASE + 4) rc = 3;

    /* Host patches guest code; invalidate; rerun sees new code. */
    if (!rc) {
        g[0] = 0xd28000e0u; /* mov x0, #7 */
        dbt_invalidate_range(ctx, GUEST_BASE, 8);
        st->pc = GUEST_BASE;
        if (dbt_run(ctx, 0) != DBT_TRAP_SVC || st->x[0] != 7) rc = 4;
    }

    /* Full flush; rerun retranslates. */
    if (!rc) {
        dbt_flush_all(ctx);
        st->pc = GUEST_BASE;
        if (dbt_run(ctx, 0) != DBT_TRAP_SVC || st->x[0] != 7) rc = 5;
    }

    dbt_stats stats;
    dbt_get_stats(ctx, &stats);
    if (!rc && stats.blocks_translated == 0) rc = 6;

    dbt_destroy(ctx);
    munmap(code, CODE_CACHE_SIZE);
    return rc;
}
