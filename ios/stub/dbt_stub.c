/* STUB DBT core — last-resort link fallback ONLY, used by
 * ios/build_ipa.sh when ../src/*.c (real core + interpreter) are not
 * present yet. Every run traps UNIMPLEMENTED so the app reports the
 * failure plainly instead of faking numbers. The app also displays
 * "STUB core" via cbench_core_status(). Never ship this as proof. */
#include "dbt.h"
#include <stdlib.h>
#include <string.h>

struct dbt_ctx { dbt_state state; dbt_config cfg; };

dbt_ctx *dbt_create(const dbt_config *cfg) {
    dbt_ctx *c = calloc(1, sizeof(*c));
    if (c && cfg) c->cfg = *cfg;
    return c;
}
void dbt_destroy(dbt_ctx *ctx) { free(ctx); }
dbt_state *dbt_get_state(dbt_ctx *ctx) { return &ctx->state; }
dbt_trap_kind dbt_run(dbt_ctx *ctx, uint64_t budget) {
    (void)budget;
    ctx->state.trap_kind = DBT_TRAP_UNIMPLEMENTED;
    return DBT_TRAP_UNIMPLEMENTED;
}
void dbt_invalidate_range(dbt_ctx *ctx, uint64_t a, uint64_t l) {
    (void)ctx; (void)a; (void)l;
}
void dbt_flush_all(dbt_ctx *ctx) { (void)ctx; }
void dbt_get_stats(dbt_ctx *ctx, dbt_stats *out) {
    (void)ctx; memset(out, 0, sizeof(*out));
}
/* === STUB ADAPTER (trim when real interpreter linked) === */
dbt_trap_kind dbt_interp_step(dbt_ctx *ctx) {
    ctx->state.trap_kind = DBT_TRAP_UNIMPLEMENTED;
    return DBT_TRAP_UNIMPLEMENTED;
}
dbt_trap_kind dbt_interp_run(dbt_ctx *ctx, uint64_t budget) {
    (void)budget;
    ctx->state.trap_kind = DBT_TRAP_UNIMPLEMENTED;
    return DBT_TRAP_UNIMPLEMENTED;
}

/* === STUB INTERP (trim when real interpreter linked) === */
#include "dbt_interp.h"
void interp_init(interp_ctx *c, uint8_t *mem, uint64_t base, uint64_t size) {
    memset(c, 0, sizeof(*c));
    c->mem = mem; c->base = base; c->size = size;
}
dbt_trap_kind interp_step(interp_ctx *c) {
    c->st.trap_kind = DBT_TRAP_UNIMPLEMENTED;
    return DBT_TRAP_UNIMPLEMENTED;
}
dbt_trap_kind interp_run(interp_ctx *c, uint64_t budget) {
    (void)budget;
    c->st.trap_kind = DBT_TRAP_UNIMPLEMENTED;
    return DBT_TRAP_UNIMPLEMENTED;
}
