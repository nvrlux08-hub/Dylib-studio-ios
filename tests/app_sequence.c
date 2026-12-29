/* App-sequence regression harness (build12 memcpy/coremark FAILED).
 * Replicates ios cbench_run + Swift runOne order exactly, minus timing
 * and interp: per bench native warmup, then 5x (native, DBT
 * cold+warm in one session, headline in fresh session), same guest
 * buffer, same 16MiB code cache, same scratch across all benches.
 * Build 14: synthetic nine then realistic six, same order as the
 * app (shared cache across suites is part of the sequence).
 * Run under qemu-aarch64-static. Exit 1 if any checksum mismatch. */
#define metrics_main metrics_main_unused
#define _start metrics_start_unused
#include "../bench/host/metrics.c"
#include "realistic_common.h"
#undef metrics_main
#undef _start
void app_main(long *sp);
void metrics_main(long *sp) { app_main(sp); } /* asm bl target in metrics _start */
__attribute__((naked)) void _start(void) {
    __asm__ volatile("mov x0, sp\n bl app_main\n");
}

static int app_fail;
static void report(const char *name, const char *what, int rep,
                   const bench_guest_result *r, uint64_t expected) {
    int ok = r->ok && r->checksum == expected;
    if (!ok) app_fail = 1;
    putstr(name); putstr(" "); putstr(what); putstr("[");
    putu64((uint64_t)rep); putstr("] checksum=");
    puthex64(r->checksum); putstr(ok ? " OK" : " FAILED");
    putstr(" trap="); putu64((uint64_t)r->trap);
    putstr(" pc=0x"); puthex64(r->trap_pc); putstr("\n");
}

void app_main(long *sp) {
    const char *only = 0;
    int do_native = 1, reps = 5;
    for (long i = 1; i < sp[0]; i++) {
        const char *a = ((char **)(sp + 1))[i];
        if (streq(a, "--no-native")) do_native = 0;
        else if (streq(a, "--reps1")) reps = 1;
        else only = a;
    }
    uint8_t *guest = (uint8_t *)sys6(SYS_mmap, 0, BENCH_GUEST_SIZE,
                                     1 | 2, 0x22, -1, 0);
    uint8_t *cache = (uint8_t *)sys6(SYS_mmap, 0, 16u << 20,
                                     1 | 2 | 4, 0x22, -1, 0);
    uint8_t *scratch = malloc(BENCH_SCRATCH_SIZE);
    if ((long)guest < 0 || (long)cache < 0 || !scratch) {
        putstr("mmap failed\n"); sys3(SYS_exit, 2, 0, 0);
    }
    for (int idx = 0; idx < bench_count + realistic_count; idx++) {
        int i = idx < bench_count ? idx : idx - bench_count;
        const bench_desc *b = idx < bench_count
            ? &bench_registry[i] : &realistic_registry[i];
        if (only && !streq(only, b->name) && !streq(only, "upto-memcpy")) continue;
        if (only && streq(only, "upto-memcpy") && idx > 3) continue;
        const guest_blob_desc *blob = 0;
        for (int j = 0; j < guest_blob_count; j++)
            if (streq(guest_blobs[j].name, b->name)) blob = &guest_blobs[j];
        if (!blob) { putstr(b->name); putstr(": no blob\n"); app_fail = 1; continue; }
        if (do_native) { memset(scratch, 0, BENCH_SCRATCH_SIZE); (void)b->native_fn(scratch, BENCH_SCRATCH_SIZE); }
        for (int rep = 1; rep <= reps; rep++) {
            if (do_native) {
                memset(scratch, 0, BENCH_SCRATCH_SIZE);
                uint64_t nat = b->native_fn(scratch, BENCH_SCRATCH_SIZE);
                if (nat != b->expected) {
                    putstr(b->name); putstr(" native FAILED\n"); app_fail = 1;
                }
            }
            bench_dbt_session s; bench_guest_result r;
            if (bench_dbt_session_create(blob->data, blob->len, guest,
                    cache, 0, 16u << 20, icache_flush, 0, 0, 0, &s) != 0) {
                putstr(b->name); putstr(" session create failed\n");
                app_fail = 1; continue;
            }
            bench_dbt_session_run(&s, &r);
            report(b->name, "cold", rep, &r, b->expected);
            if (r.ok && r.checksum == b->expected) {
                bench_dbt_session_run(&s, &r);
                report(b->name, "warm", rep, &r, b->expected);
            }
            bench_dbt_session_destroy(&s);
            if (bench_dbt_session_create(blob->data, blob->len, guest,
                    cache, 0, 16u << 20, icache_flush, 0, 0, 0, &s) != 0) {
                app_fail = 1; continue;
            }
            bench_dbt_session_run(&s, &r);
            report(b->name, "headline", rep, &r, b->expected);
            bench_dbt_session_destroy(&s);
        }
    }
    putstr(app_fail ? "APP-SEQUENCE: FAIL\n" : "APP-SEQUENCE: PASS\n");
    sys3(SYS_exit, app_fail, 0, 0);
}
