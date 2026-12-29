# Emit-owned hardening patches (lane A prep, 2026-12-23)

Prepared by the sys lane; **applied 2026-12-23 in build 18**
(CSDB pass-through + EL0 DC UCI/CVAP inline gate, with csdb
decoder vector + emit-word unit checks; gate unit 774, smoke 43,
harness ALL PASS + fuzz 1000/1000, idiom 210/210, leaf 13/13,
ingest 12/12, app-sequence full 225/225, sys 94/39/78,
kernels 15/15 UART-identical). Coremark 64B alignment experiment
skipped: build 17 recovered coremark 182.66 -> 123.54 ms without
it, so changing block layout again is unjustified risk. Two exact snippets: (1) CSDB pass-through
(audit fix 4), (2) the companion EL0 DC UCI/CVAP inline gate needed
to complete audit fix 2 in the DBT path (the dispatcher/interpreter
side is already fixed in `src/dbt_sys.c`).

## 1. CSDB: emit host CSDB instead of NOP

Why: `ID_AA64PFR0.CSV2/CSV3=1` is advertised; a guest kernel's
Spectre mitigations emit CSDB (`hint #20`, `0xd503229f`,
assembler-verified) expecting a consumption-of-speculative-data
barrier in executed code. The emitter currently drops every hint
except YIELD to `NOP_WORD`, so translated code gets no barrier.
SSBB/PSSBB already pass through as `K_BARRIER`.

Where: `src/dbt_emit.c`, `case K_HINT:` in the main emit switch
(line ~2675 at prep time). The existing `imm` extraction
`(F(insn,11,8)<<3)|F(insn,7,5)` yields 20 for `0xd503229f`
(CRm=2, op2=4). One-line change:

```diff
-        ew(e, imm == 1 ? 0xD503203Fu : NOP_WORD); /* yield / nop */
+        ew(e, imm == 1 ? 0xD503203Fu            /* yield */
+              : imm == 20 ? 0xD503229Fu          /* csdb: CSV2/3
+                                                    barrier, must
+                                                    reach host */
+              : NOP_WORD);
```

Audited other `K_HINT` sites in `dbt_emit.c` — none need changes:
the `insn_writes_reg` / addr-validity / `apply_writes` predicates
(lines ~1210/2493/3717) and the idiom purity check (~5226) only
classify; the two `d->insn = NOP_WORD` rewrites (~5004/5100) are
branch-to-next merge artefacts, not guest hints. Interpreter:
CSDB stays a no-op in `dbt_sys.c` hint handling — correct, the
oracle does not speculate. Non-system (EL0 app) mode gets the host
CSDB too, which is also correct/desirable.

Tests to add with it (`src/dbt_unit_test.c`):

```c
    {0xD503229F, K_HINT, "csdb"},   /* beside nop/yield rows */
```
```c
    /* csdb; ret -> host csdb word present, not dropped to nop */
    uint32_t prog_csdb[] = {0xD503229F, 0xD65F03C0};
    put_insns(GUEST_BASE, prog_csdb, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0xD503229Fu), "csdb emitted to host");
```

No bench impact expected (hint density ~0 in EL0 benches; CSDB is
kernel-mitigation code).

## 2. EL0 DC inline: bake UCI gate, admit CVAP

Why: `dbt_sys.c handle_sys_op` now allows EL0 DC
CVAC/CVAU/**CVAP**/CIVAC + IC IVAU only when `SCTLR_EL1.UCI`
(bit 26) is set, and traps DC CVADP always (DPB=1, no DPB2).
But the emitter inlines EL0 DC CVAC/CVAU/CIVAC as `NOP_WORD`
unconditionally, bypassing the dispatcher — so in the DBT path
UCI=0 still does not trap for those three. (CVAP and IC IVAU
already exit to the dispatcher, so they are correct today, just
slow.) Baking UCI at translate time is sound for the same reason
the WFE/nTWE bake above it is: SCTLR_EL1 writes exit to the
dispatcher, which flushes blocks (`DBT_SYS_INV_ALL_LOCAL`) on any
change.

Where: `src/dbt_emit.c`, DC cache-maintenance inline in
`case K_MRS_MSR:` (line ~2853 at prep time):

```diff
                 /* DC cache maintenance (decoder excluded IC/AT/
                  * ZVA): no-op in this model (coherent host caches,
-                 * same as dbt_sys.c). EL0: only the user forms
-                 * Linux clear_cache uses; others exit to undef. */
+                 * same as dbt_sys.c). EL0: only the UCI-gated user
+                 * set (CVAC/CVAU/CVAP/CIVAC; CVAP via DPB=1,
+                 * CVADP traps -- no DPB2); UCI baked, SCTLR writes
+                 * flush blocks. Others exit to the dispatcher. */
                 unsigned op1 = (insn >> 16) & 7;
                 unsigned crm = (insn >> 8) & 0xF;
                 unsigned op2 = (insn >> 5) & 7;
                 if (e->el == 0 &&
                     !(op1 == 3 && op2 == 1 &&
-                      (crm == 10 || crm == 11 || crm == 14)))
+                      (crm == 10 || crm == 11 || crm == 12 ||
+                       crm == 14) &&
+                      (e->ctx->state->sys.sctlr_el1 & (1ull << 26))))
                     goto sys_insn_exit;
                 ew(e, NOP_WORD);
                 break;
```

Tests: sys-side matrix already landed in `sys/tests/test_dbt_sys.c`
(EL0 set × UCI on/off, CVADP trap, ZVA/DZE). Emit-side, add a
system-mode emit check if the harness supports EL0+UCI state
injection; otherwise kernel proof (Alpine/Arch boot, clear_cache
path) plus the sys matrix covers semantics, and this snippet only
moves the already-tested decision to translate time.
