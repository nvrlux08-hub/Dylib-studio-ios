#include "bench_runner.h"
#include "dbt_interp.h" /* standalone interpreter API */
#include <string.h>

int bench_dbt_session_create(const uint8_t *blob, size_t blob_len,
                             uint8_t *guest_mem,
                             uint8_t *code_cache,
                             uint8_t *code_write_cache,
                             size_t code_cache_size,
                             void (*icache_flush)(void *p, size_t n),
                             void (*code_writable)(bool writable),
                             uint64_t (*now_ns)(void *opaque),
                             void *now_opaque,
                             bench_dbt_session *session) {
    memset(session, 0, sizeof(*session));
    if (blob_len > BENCH_SCRATCH_OFF) return -1;
    dbt_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.guest_mem = guest_mem;
    cfg.guest_base = BENCH_GUEST_BASE;
    cfg.guest_size = BENCH_GUEST_SIZE;
    cfg.code_cache = code_cache;
    cfg.code_cache_size = code_cache_size;
    cfg.icache_flush = icache_flush;
    cfg.code_writable = code_writable;
    cfg.code_write_cache = code_write_cache;
    cfg.wrap_mask_memory = false;
    cfg.now_ns = now_ns;
    cfg.now_opaque = now_opaque;
    dbt_ctx *ctx = dbt_create(&cfg);
    if (!ctx) return -1;
    session->ctx = ctx;
    session->blob = blob;
    session->blob_len = blob_len;
    session->guest_mem = guest_mem;
    return 0;
}

int bench_dbt_session_run(bench_dbt_session *session,
                          bench_guest_result *out) {
    memset(out, 0, sizeof(*out));
    dbt_ctx *ctx = (dbt_ctx *)session->ctx;
    uint8_t *guest_mem = session->guest_mem;
    if (session->runs > 0 &&
        memcmp(guest_mem, session->blob, session->blob_len) != 0)
        dbt_invalidate_range(ctx, BENCH_GUEST_BASE, session->blob_len);
    memset(guest_mem, 0, BENCH_GUEST_SIZE);
    memcpy(guest_mem, session->blob, session->blob_len);
    dbt_state *st = dbt_get_state(ctx);
    memset(st, 0, sizeof(*st));
    st->pc = BENCH_GUEST_BASE;
    st->sp = BENCH_GUEST_BASE + BENCH_GUEST_SIZE - 16;
    st->x[0] = BENCH_GUEST_BASE + BENCH_SCRATCH_OFF;
    st->x[1] = BENCH_SCRATCH_SIZE;
    dbt_trap_kind trap = DBT_TRAP_BUDGET;
    for (int i = 0; i < 1024 && trap == DBT_TRAP_BUDGET; i++)
        trap = dbt_run(ctx, 0); /* 0 = infinite back-edge budget */
    session->runs++;
    out->trap = (int)trap;
    out->trap_pc = st->pc;
    out->trap_insn = st->trap_insn;
    dbt_get_stats(ctx, &out->stats);
    const uint64_t *result =
        (const uint64_t *)(guest_mem + BENCH_SCRATCH_OFF);
    out->checksum = result[0];
    out->status = result[1];
    out->ok = (trap == DBT_TRAP_SVC && out->status == 0);
    return 0;
}

void bench_dbt_session_destroy(bench_dbt_session *session) {
    if (session->ctx) dbt_destroy((dbt_ctx *)session->ctx);
    memset(session, 0, sizeof(*session));
}

int bench_run_guest(const uint8_t *blob, size_t blob_len, int use_interp,
                    uint8_t *guest_mem,
                    uint8_t *code_cache, uint8_t *code_write_cache,
                    size_t code_cache_size,
                    void (*icache_flush)(void *p, size_t n),
                    void (*code_writable)(bool writable),
                    bench_guest_result *out) {
    memset(out, 0, sizeof(*out));
    if (blob_len > BENCH_SCRATCH_OFF) return -1;
    if (!use_interp) {
        bench_dbt_session session;
        if (bench_dbt_session_create(blob, blob_len, guest_mem,
                                     code_cache, code_write_cache,
                                     code_cache_size, icache_flush,
                                     code_writable, NULL, NULL,
                                     &session) != 0)
            return -1;
        int rc = bench_dbt_session_run(&session, out);
        bench_dbt_session_destroy(&session);
        return rc;
    }
    memset(guest_mem, 0, BENCH_GUEST_SIZE);
    memcpy(guest_mem, blob, blob_len);
    interp_ctx ic;
    interp_init(&ic, guest_mem, BENCH_GUEST_BASE, BENCH_GUEST_SIZE);
    ic.st.pc = BENCH_GUEST_BASE;
    ic.st.sp = BENCH_GUEST_BASE + BENCH_GUEST_SIZE - 16;
    ic.st.x[0] = BENCH_GUEST_BASE + BENCH_SCRATCH_OFF;
    ic.st.x[1] = BENCH_SCRATCH_SIZE;
    dbt_trap_kind trap = DBT_TRAP_BUDGET;
    for (int i = 0; i < 64 && trap == DBT_TRAP_BUDGET; i++)
        trap = interp_run(&ic, 1ull << 32);
    out->trap = (int)trap;
    out->trap_pc = ic.st.pc;
    out->trap_insn = ic.st.trap_insn;
    out->insns_executed = ic.insns_executed;
    const uint64_t *result =
        (const uint64_t *)(guest_mem + BENCH_SCRATCH_OFF);
    out->checksum = result[0];
    out->status = result[1];
    out->ok = (trap == DBT_TRAP_SVC && out->status == 0);
    return 0;
}
