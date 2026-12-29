# Build 15: FP register pinning (matvec 4.20x)

## Diagnosis (build 14 device)

Realistic geomean 2.1795x; matvec worst at 4.20x (496.82 vs
118.32 ms native). Guest and native both scalar
(`-fno-vectorize -ffp-contract=off`): hot loop 7 guest insns
(`ldr s1,[x1,x2]; ldr s2,[x9,x2]; add; cmp; fmul s1,s1,s2;
fadd s0,s0,s1; b.ne`) x 134.2M iterations, serial fadd
accumulator chain. Native 0.88 ns/iter is that chain's floor.

Build 14 had no FP pinning/cache: every FP/SIMD insn loaded
operands from `dbt_state.v[]` into host v16-v19 and stored the
result back, always full 128-bit `ldr q`/`str q`. Hot loop =
24 host insns/iter: 7 guest-equivalent + 8 state-q spill
accesses + 9 address/bounds/mrs overhead. Worse, the
accumulator chain ran through memory
(`str q v0 -> ldr q v0 -> fadd -> str q v0`, plus
`str q v1 -> ldr q v1` into fadd): store-to-load forwarding
hops serialized with FP latency. Static host/guest 8.064
hid this; dynamic hot ratio was 24/7.

## Fix: pin guest v0-v7 in host v0-v7

- Trampoline fills q0-q7 from state on entry, spills on every
  exit (`ldp/stp q` pairs, v offset 288). Host v0-v7 are
  caller-saved, so no host save; v8-v15 never touched
  (scratches v16-v21). State coherent at every dispatcher /
  interpreter / sys boundary because all exits funnel through
  the exit trampoline. Sys mode included (kernel sees same
  pinned regs; CPACR FP trap stub is emitted before any FP
  insn, trampoline q fill/spill is host code).
- Direct rename in FP1/FP2/FP3/FP_CMP/FP_IMM/FP_CONVERT,
  SIMD rename (3-same/3-diff/ext/extra/2misc/shiftimm/across/
  permute), SIMD modimm, by-element, crypto, copy, and FP
  load/store single/pair/literal: pinned operands rename in
  place, zero state traffic. Preload-dest forms: pinned dest
  already holds old value.
- Scratch paths (structure LD/ST, TBL/TBX) keep v16-v21
  scratches; `load_v`/`store_v` for a pinned reg emit a
  register `mov q` instead of state access.
- By-element 4-bit Rm (host Rm <= v15): pinned rm renames in
  place; unpinned rm 8-15 borrows a pinned host reg
  k not in {rd,rn}, guest vk synced to state before and
  restored after. (Build 14 used host v7 as free scratch;
  that would now clobber guest v7.)
- Pair load rt==rt2 keeps scratch path (`ldp q0,q0` is
  UNPREDICTABLE; scratch+store gives rt2-wins semantics).
- FPCR/FPSR unchanged host pass-through; no contraction,
  reassociation, or width change anywhere. A lane
  dot-product idiom / fmul+fadd->fmadd contraction was
  rejected: inexact for general inputs (rounding, NaN,
  FPSR flags) under the exact-semantics contract.

## Ablation (local qemu, code quality only, no wall-clock)

- matvec metrics: host_emitted 4910 -> 4744, spill_ld
  117 -> 36, spill_st 149 -> 68, checksum OK both.
- Hot loop dump: 24 -> 16 host insns/iter (-33%), zero
  state-q traffic; remaining 9/16 is address/bounds/mrs
  overhead (range proofs die on `add x2` and don't carry
  across block re-entry).
- sha256 metrics identical (9486 host, spills unchanged);
  json host_emitted 26920 -> 26908. Integer benches
  unaffected by construction (no FP regs touched).
- Device estimate only, to falsify: matvec 497 ms ->
  roughly 160-360 ms; floor is native fadd chain ~118 ms.
  If it lands well above ~200 ms, next step is a
  guard-hoisted exact-order idiom (vector fmul + scalar-order
  fadd reduction, ~3.25 host/elt, chain-floored), not
  reassociation.

## Gate

Unit 674 (new pinning/byelem-borrow/ld1-lane checks),
smoke 40/40, harness 72/72 + fuzz 1000/1000, idiom 210/210,
leaf 13/13. App-sequence full + kernels + IPA verification
recorded in BUILD-NOTES build 15 section.
