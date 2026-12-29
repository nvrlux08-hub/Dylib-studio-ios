# Build 19: loop-carried mem proofs (invariant-base entry guard)

2026-12-23. Baseline build 18 device (cool): geomean-8 1.1181x,
realistic 1.5519x, json 43.24 ms (2.12x, worst realistic), vm
179.09 ms (1.90x), sha256 56.83, coremark 123.48. Tier-2 loop
regalloc (build 17) fixed residency; the next tax in json's char
loops is per-iteration memory checks on a base that never moves:

```asm
; parse_string char loop (merged block, head 0x1a2c)
1a50: add x14, x13, #1
1a54: str x14, [x0]        ; parser pos store: bounds 3 + SMC 3
1a58: ldrb w15, [x13]      ; char load: bounds 3 (x13 advances)
...
1a44: mov x13, x14         ; ptr advance; x0 invariant all loop
```

## Mechanism

In a tier-2 loop version (same eligibility/exclusions as P0/P1:
EL0, self-loop merged block, no BL/indirect/trap/system/CASP/
exclusive/LSE/CAS/MRS-MSR), imm-offset single/pair accesses
without writeback whose **base register is never written in the
body** (`insn_writes_reg`, the `apply_writes` mirror) get their
checks hoisted:

- Per base (max 2, ranked by saved estimate), the guard covers
  the union range of all accesses and the store sub-range
  (width cap 4096).
- **Entry guard** at the normal entry only, before the shuffle,
  canonical residency: bounds-check `[base+lo, base+hi)` against
  the guest window and, for stores, exact two-sided disjointness
  of `[base+slo, base+shi)` from the SMC span. Pow2 guest size:
  fully flag-free (mask test + sign tests, ~9 host insns/entry,
  NZCV untouched). Otherwise cmp form with mrs/msr NZCV save.
- **Seeded proofs**: guarded ranges are installed in the body
  range/SMC proof tables in slots reserved against round-robin
  eviction, so every backedge iteration emits the access proven
  (single: no sub/cmp/b.hi, no SMC ldur/sub/tbnz; pair: same
  checks gone, host-add remains). Saved estimate 3/host-check:
  bounds once per base per iteration + SMC once per storing
  base (later same-base accesses were already in-body proven).
- **Demotion**: guard failure branches to an out-of-line stub
  exiting `DBT_KIND_LOOP_GUARD` with pc = loop head and precise
  canonical state, before any guest effect. The dispatcher
  records the pc in a sticky demoted set (64-entry ring, cleared
  on flush) and retranslates tier-2 with proofs suppressed.
  A faulting access then faults at its own pc, a near-end access
  slow-replays, an SMC store invalidates, and a never-reached
  access (zero-trip re-entry) does nothing — all exactly as
  unproven code / the interpreter oracle. No budget is charged
  for the guard (entry code, not a backedge).
- Profitability: proofs ride along on remap/carry-accepted
  versions; a proof-only version requires saved >= 6/iter (one
  invariant store or two bases; guard ~9/entry breaks even in
  ~2 iterations). A lone invariant load (saved 3) never justifies
  a version alone.
- Ablation flag `DBT_LOOP_PROOF` (default on). Off reproduces
  build-18 static stats on all 15 benches exactly (below).

Exactness argument: base value is loop-invariant (no body write,
no call-out shapes, side/fallthrough/foreign/icache/PIC/dispatcher
arrivals all take the normal entry and re-guard; only the own
chained backedge skips it). SMC span cannot change while chained
in the loop (translation happens only in the dispatcher, which
requires an exit; re-entry re-guards against current span slots).
Stores in the body to the proven range are disjoint from the
span by the guard; stores elsewhere keep their SMC checks and
invalidate as today. Finite budget: backedge stub unchanged,
budget-exhaust canonicalizes and resumes via normal entry.
Wrap-mask and sys modes never form proofs (loop versions are
already EL0 non-wrap only).

## Ablation (static, qemu stats harness, one run per bench)

Flags-off (`-DDBT_LOOP_PROOF=0`) identical to pre-change baseline
on every pre-existing field, all 15 benches. Flags-on deltas
(cumulative emitted counts incl. tier-1 + tier-2 retranslations;
spill_ld/st unchanged everywhere; demotions 0 everywhere):

| bench | host | mem_checks | mem_proven | smc | proofs | guard words |
|---|---|---|---|---|---|---|
| json | 27394 -> 27318 (-76) | 332 -> 329 | 112 -> 115 | 171 -> 168 | 3 | 76 |
| vm | 3772 -> 3740 (-32) | 61 -> 60 | 38 -> 39 | 26 -> 25 | 1 | 27 |
| sha256 | 9766 -> 9552 (-214) | 178 -> 169 | 77 -> 86 | 72 -> 67 | 6 | 142 |
| graph | 9152 -> 9140 (-12) | 152 -> 151 | 46 -> 47 | 91 -> 90 | 1 | 26 |
| other 11 | identical | identical | identical | identical | 0 | 0 |

Static counts understate the dynamic effect: each proof site
removes 3 (load) or 6 (store) host insns **per iteration**.
Json's 3 sites are its invariant-`[x0]` parser-pos stores in the
char/whitespace-class loops (est. 6 host/char saved in the string
loop; device rerun falsifies — no time claim from static counts).
Vm gains one site; its dispatch+handler shape is multi-block, so
the remaining vm tax is still dispatch/icache (docs/vm-analysis.md
V8 territory), not loop proofs.

Not done (next candidates, in order): incrementing-pointer window
proof for the `ldrb [x13]` half of the json loop (guard + margin
counter/cmp in a reserved pin saves only ~1/access over the
current sub/cmp/b.hi — poor ratio); multi-block/superblock
dispatch fusion for vm.

## Correctness

New differential cases (tests/harness.c loop suite, interp oracle,
full state + memory): invariant store/load, re-entry with changed
valid base, guard-demote precise fault, guard-demote
never-reached zero-trip, guard-demote SMC overlap (store over own
body, same value), near-end base (last 8B, no mem-slow), SP base,
non-pow2 guest size (cmp guard), budget exhaustion mid-proof-loop
+ resume. The pre-existing `fault_in_loop_dirty_remapped` case now
also exercises demotion (proofs=1 demote=1, exact fault state).
Unit: proof formation, suppressed-shape check-count deltas,
written-base/reg-offset/tier-1/wrap-mask rejection, pow2 flag-free
vs non-pow2 mrs guard heads.

Gate: see PROGRESS.md build-19 entry.
