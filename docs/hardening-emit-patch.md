# Hardening lane C: pending emit patch (BFMLAL by-element rm4)

Status: **applied 2026-12-23** (build-17 gate fix): the `rm4`
clause below is in `src/dbt_emit.c`, with emit-word regressions in
`src/dbt_unit_test.c` (prog12f/g/h). Full gate after applying:
unit 770/770, smoke 43/43, harness guests-interp 38/38,
guests-native 31/31, guests-dbt+adapter 38/38 (gap_bfmlal_elem
pass), random 24000/24000, fuzz 1000/1000, loop 14/14,
app_sequence full PASS (225 OK). Everything else from fixes 1+3
(decoder whitelist, interpreter oracle, unit rows, guests) was
already integrated.

## Why only this hunk is needed

Emit inspection (read-only, 2026-12-23) of the three new families:

- **BFMLALB/T vector** (`K_SIMD_EXTRA`, opc31/U1/size3): generic
  `emit_simd_rename` path is correct as-is. `simd_preload_dest`
  returns true for EXTRA opc31 (accumulating), full-Q load/store,
  Q/size/opc preserved in the renamed host word; Q selects
  even/odd BF16 lanes, dest is always 4S, so no Q=0 truncation
  issue. No emit change.
- **Scalar SQDMLAL/SQDMLSL/SQDMULL** (`K_SIMD_3DIFF`, opc9/11/13):
  generic rename path is correct as-is. Preload true for opc9/11,
  false for opc13; host scalar op writes S/D dest and zeroes the
  upper bits architecturally; full-Q commit stores the zeroed
  upper half. No emit change. Same for scalar by-element
  SQDMLAL/SL/MULL H->S (`K_SIMD_BYELEM` size1 opc3/7/11, found by
  the fuzz re-run): size1 is already in the `rm4` predicate and
  preload is correct for opc3/7. No emit change.
- **BFMLALB/T by-element** (`K_SIMD_BYELEM`, size3/opc15/U0):
  **broken without the patch below.** The encoding is a 4-bit-Rm
  form (Rm = bits[19:16], BF16 index = M/L/H = bits 20/21/11),
  but the `rm4` predicate in `case K_SIMD_BYELEM` only covers
  size0/size1/size2 forms. Size3 falls into the 5-bit path:
  guest Rm is read as `(bit20 << 4) | Rm4` (wrong register for
  odd indices) and bit20 is rewritten from the host register
  number (corrupting the index). Even-index forms with pinned
  Rm <= v7 happen to work by accident; odd indices and unpinned
  Rm (v8-v15 borrow path) silently misexecute. Dest preload is
  already correct (`opc == 15` returns true).

## Exact patch for `src/dbt_emit.c`

In `case K_SIMD_BYELEM:` (the `rm4` predicate, ~line 3530 in the
2026-12-23 tree; anchor on the predicate text, not the line
number — tier-2 is actively moving this file):

```diff
         /* 4-bit Rm forms (M is an index bit): H int (size1, except
          * FCMLA which is 5-bit), FP16 elem (size0 opc1/5/9),
-         * FMLAL family (size2 opc0/4 U0, opc8/12 U1, Q=1).
+         * FMLAL family (size2 opc0/4 U0, opc8/12 U1, Q=1),
+         * BFMLALB/T by-element (size3 opc15 U0).
          * Host Rm must be <= v15. Build 15: v0-v7 are pinned guest
          * regs, so an unpinned rm (8-15) borrows a pinned host reg
          * k not in {rd,rn} with guest vk saved to / restored from
          * its state slot around the insn; pinned rm renames in
          * place. 5-bit forms rename like SIMD (M/Rm4 = host reg). */
         bool rm4 = (size == 1 && !(opc == 15 && !BIT(insn, 29)) &&
                     !((opc == 1 || opc == 3 || opc == 5 || opc == 7) &&
                       BIT(insn, 29))) ||
+                   (size == 3 && opc == 15 && !BIT(insn, 29)) ||
                    (size == 0 && opc != 15) ||
                    (size == 2 && BIT(insn, 30) &&
                     ((opc == 0 && !BIT(insn, 29)) ||
                      (opc == 4 && !BIT(insn, 29)) ||
                      (opc == 8 && BIT(insn, 29)) ||
                      (opc == 12 && BIT(insn, 29))));
```

That is the whole patch. No other emit site distinguishes these
encodings: `simd_preload_dest` (opc15 -> true), `insn_writes_reg`
/ `apply_writes` (BYELEM = no GP write), addr-CSE and FP-trap
kind lists already include `K_SIMD_BYELEM`/`K_SIMD_EXTRA`/
`K_SIMD_3DIFF` generically.

## Proof / gate after applying

- Guest `gap_bfmlal_elem` (manifest, native=1) is the differential
  proof: index sweep 0-7 bottom, top forms, acc preload, unpinned
  Rm v10 + unpinned rd/rn, inf broadcast + IOC. Interp and native
  legs pass pre-patch; the DBT leg fails pre-patch and must pass
  post-patch. Guest `gap_bfmlal_sqd` (vector BFMLAL + scalar SQD)
  passes all legs pre- and post-patch.
- Lane C verified the patch by applying it to a scratch copy of
  `dbt_emit.c` in /tmp (real file untouched by lane C) and running
  the DBT guest leg under qemu -cpu max: `gap_bfmlal_elem`
  DBT+adapter pass with the patch, fail check 1 without it;
  `gap_bfmlal_sqd` and `fp16_dot` DBT+adapter pass both ways.
- After applying for real: full gate incl. app_sequence before
  any IPA, per the hardening doc.
