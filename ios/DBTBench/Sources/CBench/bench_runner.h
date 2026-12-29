/* Portable guest-benchmark runner shared by the qemu metrics harness
 * and the iOS benchmark app. Embedder supplies guest RAM + code cache
 * (iOS: MAP_JIT region + write-protect callbacks; Linux/qemu: RWX mmap).
 */
#ifndef BENCH_RUNNER_H
#define BENCH_RUNNER_H

#include "bench_common.h"
#include "dbt.h"

typedef struct {
    uint64_t  checksum;   /* from result block, valid if trap==DBT_TRAP_SVC */
    uint64_t  status;     /* guest status word (0 = ok) */
    int       trap;       /* final dbt_trap_kind */
    uint64_t  trap_pc;    /* state->pc at exit */
    uint32_t  trap_insn;  /* raw encoding on unimplemented/system trap */
    dbt_stats stats;      /* DBT stats after run (zeros for interpreter) */
    uint64_t  insns_executed; /* interpreter guest insns (0 for DBT) */
    int       ok;         /* trap==SVC && status==0 */
} bench_guest_result;

/* Run one guest blob. guest_mem must be BENCH_GUEST_SIZE bytes;
 * code_cache is the executable region (may be small/dummy for interp);
 * code_write_cache is its writable alias when dual-mapped, else NULL.
 * use_interp=0 -> dbt_run, 1 -> dbt_interp_run. Returns 0 on setup
 * success (check out->ok / out->trap for guest outcome), -1 on setup
 * failure (dbt_create returned NULL). */
/* Persistent DBT session for cold/warm measurement: create once,
 * run repeatedly. First run is cold (fresh ctx, translation incl.);
 * later runs are warm (cached blocks, execution only; guest RAM and
 * state reset each run, code region verified unchanged or blocks
 * invalidated). Stats in each result are cumulative for the
 * session; callers diff successive results for per-run counters. */
typedef struct {
    void *ctx;                  /* dbt_ctx* */
    const uint8_t *blob;
    size_t blob_len;
    uint8_t *guest_mem;
    int runs;
} bench_dbt_session;

int bench_dbt_session_create(const uint8_t *blob, size_t blob_len,
                             uint8_t *guest_mem,
                             uint8_t *code_cache,
                             uint8_t *code_write_cache,
                             size_t code_cache_size,
                             void (*icache_flush)(void *p, size_t n),
                             void (*code_writable)(bool writable),
                             uint64_t (*now_ns)(void *opaque),
                             void *now_opaque,
                             bench_dbt_session *session);
int bench_dbt_session_run(bench_dbt_session *session,
                          bench_guest_result *out);
void bench_dbt_session_destroy(bench_dbt_session *session);

int bench_run_guest(const uint8_t *blob, size_t blob_len, int use_interp,
                    uint8_t *guest_mem,
                    uint8_t *code_cache, uint8_t *code_write_cache,
                    size_t code_cache_size,
                    void (*icache_flush)(void *p, size_t n),
                    void (*code_writable)(bool writable),
                    bench_guest_result *out);

#endif
