# LazyDBT NEON loop idioms — implementable design (build 7 lane)

Scope: design only, read-only on `src/`. Companion prototype:
`docs/neon-idioms-proto.c` (standalone, verified under qemu, §9).
Inputs: `docs/opt-analysis.md` D-A (dynamic hot-loop costs, current
tree) and `bench/HISTORY.md` build 6 on-device (iOS 27.2.1):
memcpy 2.84× native, matmul 3.58×, sieve 2.23×, crc32 2.09×
(regressed from 1.53× build 4 — root cause is the CRC lane's, this
doc only designs the idiom side). All savings below are **estimates
to falsify on device**, derived from dynamic host-insn counts, not
wall-clock claims.

## 0. Common framework (all idioms)

### 0.1 Where matching happens

Tier-2 only (`opt_level >= 2`, hot block re-optimization), EL0 only
(`!e->sys`), never `wrap_mask_memory`. System mode is excluded:
alignment faults, TLB, IRQ latency and device memory make whole-range
guards unsound there. Match in `dbt_emit_block` before the peephole
loop, on a block that is exactly *loop body + terminal backedge to
`block_pc`* (the shape every bench loop below already has). The
matcher is a template over decoded insns (`dbt_decoded[]`), not over
guest PCs: register roles are extracted, constants (stride, element
size, limit form) must match exactly, anything unrecognized →
normal emission, zero behavior change.

Emission shape per matched loop (from opt-analysis D-A):

```
  [guards]              ; flag-free, zero partial effects
  b.ne/ne fallback      ; any guard fail -> scalar copy
  [fast loop]           ; NEON, host scratches only
  [state fixup]         ; counter/offset/pointer regs := last-iter values
  cmp <exact>           ; restore exact guest NZCV (see 0.4)
tail:  [original body]  ; runs final partial iteration(s), backedge
       ...exit stub...
fallback: [original body, self-backedge]
```

Body is emitted twice (tail copy + fallback copy) so an inapplicable
loop does not re-run guards per iteration. This needs `exit_info`
to patch two branch sites to one stub (both copies' backedges and
fallthroughs) — the only emitter-infrastructure change. Code-cache
growth: +1 body copy + ~40–80 guard/fast words per matched loop;
acceptable tier-2-only, counted in retranslation stats.

### 0.2 Guard rules (exactness contract)

Guards run **before any guest-visible effect** and are flag-free
(`sub/add/orr/and/cbnz`-style, same discipline as the build-6
bounds check; NZCV saved to x17 first if host NZCV is live, per the
existing invariant `host_valid || x17_valid`). Guard failure =
fall into the scalar fallback copy with guest state bit-identical
to loop entry: exact fault PC/address, NZCV, SMC exit and budget
behavior are then whatever scalar emission already guarantees.
That is the whole exactness argument; every idiom below is just
"prove the fast loop is observationally identical, else replay".

Mandatory guards, every idiom:

1. **Budget**: `cbnz x8, fallback` — idiom only under infinite
   budget (x8==0). Finite budget must count backedges exactly;
   charging N iterations at once would break budget-exhaustion PC
   precision. (Same rule as direct backedge chaining.)
2. **Whole-range bounds**: for each accessed range `[base, base+total)`
   prove `base-guest_base` and `total` fit the flat window with
   overflow-safe arithmetic: `off = base - x22` (guest base),
   require `off <= guest_size` and `total <= guest_size - off`,
   computed flag-free into scratches; any wrap → fallback. This is
   strictly stronger than the per-access conservative 64B-window
   check, so no `DBT_KIND_MEM_SLOW` replay is ever needed inside
   the fast loop, and no access can fault. Note the fast loop must
   therefore also never touch the last-64B conservative zone
   differently from scalar: it doesn't — range is proven inside
   the exact window or we don't enter.
3. **SMC disjointness (stores)**: destination range must be exactly
   disjoint from the flagged code span `[smc_lo, smc_lo+smc_span)`
   (runtime slots at `[x19,#-16]`, span-end offset at `[x19,#-88]`).
   Exact interval-disjoint test, not the per-access span check:
   `dst_end <= smc_lo || dst >= smc_lo+span`, overflow-safe.
   If the store range overlaps code at all → fallback, scalar
   emission raises the precise SMC exit at the exact store insn.
   Loads need no SMC guard.
4. **Overlap (copy/matmul)**: per-idiom, §1/§4. Whole-range,
   unsigned interval test; identical-range is allowed only where
   stated.
5. **Trip count**: derived total must be ≥ one fast chunk
   (else fallback — guard overhead never pays) and the derivation
   must be exact: counter form, stride and limit are template
   constants, so `total` is computed from entry register values
   with the same arithmetic the guest loop would do, including
   32-bit counter wrap cases → fallback if the loop would wrap
   or exit on a condition the template doesn't model.
6. **Alignment**: NEON `ld1/st1`/`ldp q` on AArch64 EL0 tolerate
   unaligned addresses in this flat-memory model (guest RAM is a
   normal host mapping; prototype verified offsets 0–15, §9).
   No alignment guard needed for correctness; an alignment
   *preference* (fast loop still wins unaligned on A15-class
   cores for streaming widths) is a tuning knob, not a guard.
   Exception: if a future embedder maps guest RAM with
   alignment-faulting attributes, idioms must be disabled —
   config-gate it next to `wrap_mask_memory`.
7. **Invariant registers**: every register the template treats as
   loop-invariant (bases, pattern, scalar multiplier, table base)
   must not be written by the loop body (template write-set check),
   and pinned/unpinned state traffic for them happens once in the
   guard prologue, not per iteration.

### 0.3 Host register budget

Fast loops use host x9–x16 scratches + v24–v27 data + v16 pattern
(existing FP scratch). Guest v0–v31 live in `dbt_state`, host
v16–v19 are already scratches, v24–v27 are caller-saved and unused
by translated code today — reserving them for idioms is compatible
with opt-analysis D-E (SIMD pinning v0–v23, scratches v24–v27).
No guest GP register is written by the fast loop itself; fixup
(0.4) writes final values through the normal pinned/state paths.
x8 (budget), x17 (saved NZCV), x19–x22 (runtime), x23–x28/x0–x7/
x29/x30 (pinned guest) are read-only inputs to guards.

### 0.4 State fixup + NZCV

The fast loop consumes `floor(total/chunk)*chunk` elements. Fixup
then sets every guest register the scalar loop would have updated
(counter, pointer, offset, accumulator temps that are live-out)
to the value it holds at the start of the final partial iteration,
and branches into the tail copy of the original body, which runs
the remaining `< chunk` elements with full scalar checks and the
original terminal branch. Consequences:

- Live-out register values, memory contents: identical by
  construction (tail executes the real guest insns).
- NZCV: guards/fast loop are flag-free or flags are dead; the tail
  body's own `cmp/subs` re-derives exact NZCV before the terminal
  branch, exactly as scalar. If a template's tail can be empty
  (total is an exact chunk multiple), fixup must instead emit the
  loop's terminal compare once with final counter values
  (`cmp counter, limit`) so NZCV at loop exit equals scalar's.
  Never exit the idiom with NZCV from a guard compare.
- Faults: impossible inside fast loop (guard 2); tail faults are
  scalar-precise. SMC: impossible inside fast loop (guard 3);
  tail stores check as usual.
- Budget: infinite-only (guard 1), so no accounting inside;
  retranslations/invalidations counters increment once per idiom
  install, profile counters (§8) count idiom entries + elements.

### 0.5 What idioms must never do

No partial effects before guards pass; no widening a store beyond
the guest-proven range (no "store 64B, tail overwrites" tricks —
that breaks fault/SMC/overlap exactness); no reordering across a
guest barrier/atomic in the body (templates containing them don't
match); no matching when any body insn is a load/store with
writeback to a base the template also uses as invariant, unless
the template models that writeback exactly in fixup.

## 1. memcpy copy

Guest shapes (bench `bench_mem.c` copy loop, guest 0x268; libc
`memcpy` word loop, guest 0x54; decrement memmove form 0xe4):

```asm
; bench: 4x ldr/str X, counter x17 stride 4 words, limit x14
loop: add x0,x11,x18 / add x2,x9,x18 / add x17,x17,#4
      ldur x1,[x0,#-16] / cmp x17,x14 / add x18,x18,#32
      stur x1,[x2,#-16] / ldur x1,[x0,#-8] / stur x1,[x2,#-8]
      ldr x1,[x0] / str x1,[x2] / ldr x0,[x0,#8] / str x0,[x2,#8]
      b.lo loop
; libc: ldr x9,[x1] / sub x2,x2,#32 / cmp x2,#31 / str x9,[x8] ...
      add x1,x1,#32 / add x8,x8,#32 / b.hi loop   ; x2 = bytes left
```

Templates: (a) indexed 4×X load/store, counter+limit; (b) pointer
bump 4×X, remaining-bytes counter; (c) byte copy `ldrb/strb`
post-inc (libc tail / memmove forward); (d) decrement byte copy
only if direction proven non-overlapping-forward-safe — simpler:
decrement form matches only under the disjoint guard below, then
forward NEON copy is observationally identical.

Recognition: 4 loads X from `src+{0,8,16,24}` (any order, ldur
negative-offset forms normalized), 4 stores X to `dst+{0,8,16,24}`,
one counter add, one cmp, terminal b.lo/b.hi/b.ne to block_pc;
temp regs written only by loads; src/dst base regs invariant or
bumped by exactly the stride. Total bytes derived: bench form
`(limit-counter)*8` at entry (counter in words), libc form
`remaining+32` adjusted for the pre-decrement — derivation is
template-specific and unit-tested per template (§8).

Guards: common (§0.2) + overlap whole-range:
`dst <= src || dst >= src+total` (forward copy exactness; identical
range passes the first arm and is a no-op copy — still correct).
Note scalar forward copy with `src < dst < src+total` smears;
NEON chunk copy would produce different bytes, hence guard, not
direction switching. Total ≥ 64.

Fast loop (64 B/iter, host src/dst pointers in x13/x14 after
`+delta` once in prologue):

```asm
1: ld1 {v24.2d,v25.2d,v26.2d,v27.2d},[x13],#64
   st1 {v24.2d,v25.2d,v26.2d,v27.2d},[x14],#64
   subs x15,x15,#64        ; remaining fast bytes (flag use is
   b.hi 1b                 ; internal; NZCV restored by fixup/tail)
```

2 host insns per 32 B steady-state (4 per 64 B incl. loop control;
opt-analysis quoted 2/32 B for ld1/st1 alone). Fixup: counter/
pointers advanced by fast bytes in guest units; tail = original
body. Savings estimate: dynamic copy loop ~51 host/32 B →
~4/32 B incl. control, i.e. ~47 host insns saved per 32 B.
Bench volume: 4 MiB × 100 reps = 13.1M 32B-chunks copy →
~620M host insns saved (estimate). Device expectation from
opt-analysis (build-4 basis): memcpy 4.51×→~1.2×; on build-6
basis (2.84×, memory opts already landed) expect roughly
2.84×→1.1–1.4×, bandwidth-floored. Falsify on device.

## 2. Fill / memset / zero

Guest shapes: bench fill (2× `stp x18,x18`, guest 0x2b0), libc
memset word loop (0x19c), sieve zero (`subs x16,x16,#1;
strb wzr,[x17],#1; b.ne`, guest 0x284), matmul C-zero
(`str wzr,[x12,x18]; add x18,#4; cmp; b.ne`, guest 0x2a4).

Templates: (a) X-pattern fill 2×STP/4×STR same Rt; (b) byte fill
post-inc strb (pattern reg or wzr); (c) W/X zero indexed stride =
element size. Pattern value read once in prologue (guest reg →
host scratch → `dup v16.2d, x9`); for byte fill the pattern is
the low byte replicated (`dup v16.16b, w9` after `and #0xff` —
match guest semantics: strb stores low byte only).

Guards: common; no overlap guard needed (single range, pattern
invariant — but if pattern reg is loaded from the destination
range inside the loop, template doesn't match). Total ≥ 64
(byte-zero: ≥ 64; sieve zero total is 4,000,000).

Fast loop:

```asm
   dup v16.2d, x9          ; once, prologue (pattern)
1: stp q16,q16,[x14],#32   ; or st1 {v16.2d}x4 for 64B/iter:
   stp q16,q16,[x14],#32   ;   st1 {v16.2d,v17.2d,v18.2d,v19.2d}
   subs x15,x15,#64        ;   with v17-v19 = copies of v16
   b.hi 1b
```

Fill ~18 host/32 B → ~2/32 B; sieve zero ~17 host/B →
4 host/64 B = 0.0625/B. Volumes: fill 13.1M chunks → ~210M host
insns saved; sieve zero 24M bytes (4M×6) → ~400M saved;
matmul C-zero 192²×4B×8 = 1.18MB, negligible alone but free via
same template. Device expectation: sieve 2.23×→~1.9–2.2× (zero is
only part of sieve; marking §3 dominates the rest), memcpy fill
half covered in §1 estimate. Estimates only.

## 3. Sieve marking — no NEON idiom (honest reject)

Mark loop (guest 0x2e4): `strb w12,[x0,x3]; add x3,x3,x2;
cmp x3,x9; b.lo` — strided byte store, stride = prime i, variable.
AArch64 NEON has no scatter store; `st1` lane forms store
contiguous/structured data only. Vectorizing would require
read-modify-write of 16B chunks with a stride mask — that changes
fault granularity (a chunk touching out-of-range bytes faults
where scalar wouldn't), SMC granularity, and bytes between marks
would be rewritten (observable under overlap with code/other
data, and under concurrent guest threads). **Rejected as an idiom.**

What is sound, and belongs to the memory lane rather than NEON:
whole-range proof hoisting for the mark loop (base+limit proven
once at loop entry under the same guard framework, per-store
check → range-membership of `x3` only, SMC disjointness of
`[x0, x0+N)` proven once). Estimated mark cost ~14 host/B →
~7–8 host/B (check 6 + SMC 3 mostly removed). If implemented,
it must reuse §0.2 guards 1–3 + fallback, and the differential
matrix (§8) rows for strided stores. Do not claim sieve gains
beyond zero-fill + this hoist: sieve floor with both ≈1.6–1.9×
(estimate), marking remains scalar.

## 4. Matmul inner loop (ikj madd)

Guest shape (0x2d0): `ldr w7,[x4,x6]; ldr w19,[x1,x6];
madd w7,w7,w5,w19; str w7,[x1,x6]; add x6,x6,#4; cmp x6,#0x300;
b.ne` — crow[j] += aik * brow[j], aik in w5 invariant, byte
offset counter x6, limit immediate.

Template: W load brow, W load crow, `madd` with invariant scalar,
W store crow, same index reg/offset for all three, counter add
#4, cmp imm/reg limit, b.ne/b.lo backedge. Variants: index in
elements with `lsl #2` addressing; separate pointer bumps.

Guards: common + overlap: brow and crow ranges **disjoint or
identical base** (identical = crow==brow elementwise, MLA reads
lane then writes same lane — exact; shifted overlap would smear
across lanes → fallback). aik invariant (write-set). Total
elements ≥ 8. Bounds on both rows (brow load range, crow
load+store range), SMC disjoint on crow.

Fast loop (8-wide, 1.0 host/MAC + control):

```asm
   dup v20.4s, w5host      ; aik broadcast, prologue
1: ld1 {v24.4s},[x13],#16  ; brow
   ld1 {v25.4s},[x14]      ; crow
   mla v25.4s,v24.4s,v20.4s
   st1 {v25.4s},[x14],#16
   ld1 {v26.4s},[x13],#16
   ld1 {v27.4s},[x14]
   mla v27.4s,v26.4s,v20.4s
   st1 {v27.4s},[x14],#16
   subs x15,x15,#8
   b.hi 1b
```

Integer MLA is lane-exact mod 2^32, identical to scalar madd
wrapping — no saturation/rounding concerns (prototype verified
with full-range random int32, §9). ~29 host/MAC → ~1.25/MAC
incl. control. Volume: 192³×8 = 56.6M MACs → ~1.57B host insns
saved (estimate). Device expectation: matmul 3.58×→0.4–0.8× —
**beats scalar native because the guest is `-fno-vectorize`**;
report explicitly as a vectorization win, not DBT overhead
reduction, and keep a native-NEON reference in methodology if
this ships. Tail: <8 elements via original body; n=192 is
8-divisible so bench tail is empty → fixup emits terminal cmp
(§0.4).

## 5. CRC32 (+FNV) — crc32b substitution, PMULL only for pure CRC

Bench loop (guest 0x350) is **not** a pure CRC loop:

```asm
loop: ldrb w1,[x9,x16] / add x16,#1 / cmp x16,#0x100000
      eor w2,w1,w17 / eor x18,x18,x1 / and x1,x2,#0xff
      mul x18,x18,x12            ; FNV-1a serial chain
      ldr w1,[x0,x1,lsl #2]      ; table load (checked, SMC-checked?)
      eor w17,w1,w17,lsr #8 / b.ne loop
```

Two separable wins:

### 5.1 Table-load → `crc32b` substitution (bench-applicable)

`crc = table[(crc^byte)&0xff] ^ (crc>>8)` with the canonical
reflected table (poly 0xEDB88320) is exactly host
`crc32b crc, crc, byte` (prototype: table == crc32b == crc32d
over 200 random cases, §9). But semantics depend on table
*contents*: substitution is only sound if the table is canonical
and cannot change during the loop. Guards, in addition to §0.2:

- Table range `[tbase, tbase+1024)` bounds-proven, **disjoint
  from buf range** (loop stores nothing, but buf==table overlap
  would make scalar read mutated entries — actually loop has no
  stores at all, so table is static during the loop regardless;
  disjointness is needed only vs. the *verification* pass below
  racing nothing — single-threaded block execution makes this
  moot; keep disjoint guard anyway for the FNV/buf variant where
  a future template might store).
- **Canonical-table verification at idiom entry**: 256 iterations
  comparing `table[i]` against `crc32b(0, i)` computed in host
  regs, flag-free, ~6 host insns/entry ≈ 1.5K insns per loop
  entry. Bench: 32 entries → ~49K insns vs. saving per byte
  (table load + bounds/SMC proof traffic + and/eor/lsr ≈ 6–9
  host) × 32M bytes ≈ 200–290M saved (estimate). Any mismatch →
  fallback scalar, exact semantics for non-canonical tables.
  Verification reads must themselves be bounds-proven first
  (guard order: bounds → verify → fast loop), and a faulting
  table range falls back before any read.
- Host CRC extension availability: A15/iOS target has it; gate
  on a config flag set from embedder feature detection, default
  off where unknown. Guest-visible semantics unchanged (this is
  host codegen, not guest ISA exposure).

Fast loop unrolled ×4 (FNV chain stays serial — it is the floor:
eor+mul per byte, mul latency-bound):

```asm
1: ldr w9,[x13],#4         ; 4 buf bytes (bounds proven whole-range)
   crc32b w17,w17,w9       ; byte0 (w9 low byte)
   eor x18,x18,x9,ubfx...  ; FNV byte0: and/eor/mul per byte,
   ... x4 bytes ...        ; crc32b chain + FNV chain interleaved
   subs x15,x15,#4 / b.hi 1b
```

Byte extraction: `ubfx x10,x9,#8,#8` etc., or `lsr`+`and`.
Per byte ≈ crc32b 1 + FNV 2–3 + extract 1 ≈ 4–5 host vs current
~11–14 dynamic (est.). Expected crc bench 2.09×→~1.2–1.5×
(estimate; FNV mul latency ~3cy/byte is the floor, native pays
it too — native 85ms/32M B ≈ 2.7ns/B). This also *removes* the
table-load memory path entirely, so whatever build-6 memory
change regressed crc (table accesses are the prime suspect:
random-access 1KiB table vs proof-cache behavior) is bypassed —
but root-causing that regression is still required separately;
idiom must not be used to paper over it.

### 5.2 PMULL folding — pure-CRC loops only, phase 2

For loops that are *only* CRC (guest `crc32b/crc32x` insns, or
table form without FNV), PMULL folding processes 16 B/iter:
`pmull`/`pmull2` with folding constants for poly 0x1EDC6F41,
final Barrett reduction. Semantics are exact GF(2) arithmetic —
no approximation — but constants and the init/final-xor
convention must be derived and differential-tested against
crc32d over all lengths 0..~300 + random (prototype §9 verified
crc32d chunking; PMULL constants were **not** prototyped here —
do not ship from memory of whitepaper constants; derive from
the polynomial in code review and test). Guard: whole-range
bounds, total ≥ 64, tail via crc32d/crc32b scalar. Expected:
~6 host/16 B vs crc32d ~2 host/8 B — only worth it where CRC is
the whole loop; **not applicable to the bench** (FNV serializes).
Rank last; revisit if a pure-CRC guest workload appears.

### 5.3 What not to do

No NEON parallel CRC lanes with recombination unless folding
math is proven — lane-parallel CRC without folding is wrong.
No FNV "vectorization": xor-then-multiply per byte is inherently
serial; chunked polynomial forms change intermediate overflow
semantics unless proven mod 2^64 with xor distribution — it
doesn't distribute. Reject.

## 6. Recognition templates summary

| idiom | body shape | stride/chunk | total derivation |
|---|---|---|---|
| copy-idx | 4×ldr X + 4×str X + add/cmp/b.lo | 32 B guest → 64 B fast | (limit−ctr)×8 |
| copy-ptr | 4×ldr/str X + ptr bumps + sub/cmp/b.hi | 32 B → 64 B | remaining+32 |
| copy-byte | ldrb/strb post-inc + subs/b.ne | 1 B → 64 B | remaining |
| fill-stp | 2×stp same Rt + add/cmp/b.lo | 32 B → 64 B | (limit−ctr)×8 |
| fill-byte/zero | strb post-inc + subs/b.ne | 1 B → 64 B | remaining |
| zero-idx | str wzr/strb wzr indexed + add/cmp/b.ne | 4/1 B → 64 B | (limit−ctr)×elt |
| matmul-madd | ldr w + ldr w + madd + str w + add/cmp/b.ne | 1 MAC → 8 MAC | (limit−ctr)/4 elts |
| crc-table | ldrb + eor/and + ldr table + eor/lsr (+FNV eor/mul) + cmp/b.ne | 1 B → 4 B unroll | limit−ctr |

Matcher rejects: any other insn in body, writeback bases not
modeled, invariant reg in write-set, counter written by anything
but the stride add, terminal branch not to block_pc, cond codes
other than template's, element size/stride mismatch. Rejection =
normal emission (always safe).

## 7. Ranked idioms (expected impact / risk)

| # | idiom | bench now | est. after | host saved (est.) | risk |
|---|---|---|---|---|---|
| 1 | fill/zero (§2) | sieve 2.23, memcpy 2.84 | sieve ~2.0, memcpy part | ~610M | low |
| 2 | copy (§1) | memcpy 2.84 | ~1.1–1.4 | ~620M | low-med (overlap) |
| 3 | matmul (§4) | 3.58 | 0.4–0.8* | ~1.57B | med (overlap, *vectorization) |
| 4 | crc32b subst (§5.1) | 2.09 | ~1.2–1.5 | ~200–290M | med (table verify) |
| 5 | sieve mark hoist (§3) | sieve 2.23 | ~1.6–1.9 comb. | ~150M | med (not NEON) |
| 6 | PMULL folding (§5.2) | — | pure-CRC only | — | med-high, defer |

Order: zero/fill first (simplest guards, sieve+memcpy+matmul-C),
then copy, then matmul, then crc substitution. Each behind its
own config toggle for A/B ablation on device, per build-7
measurement rules. Combined with PIC etc. is other lanes' math;
idioms alone plausibly move geomean 2.07×→~1.55–1.7× (estimate,
device decides).

## 8. Differential test matrix (per idiom, vs interpreter)

Full guest-state compare (regs, NZCV, SP, memory image, trap
kind/PC/fault addr), not checksum-only. Dimensions:

- Trip/total: 0, 1, chunk−1, chunk, chunk+1, 2·chunk±1,
  non-multiple tails, huge (≥1MiB), counter starting non-zero,
  limit < counter (zero-trip / wrap forms → fallback).
- Alignment: src/dst offsets 0..15 independently (copy/fill),
  brow/crow offsets 0,4,8,12.
- Overlap (copy): dst=src−64/−8/−1, dst=src, dst=src+1/+8/+32/
  +63/+64, disjoint both directions. (matmul): crow=brow,
  crow=brow±4/±16/±32, disjoint. (crc): buf overlapping table
  range, table non-canonical (1 entry flipped → must fallback
  and produce scalar result), table at range edge.
- Bounds: range ending exactly at guest_size, straddling by
  1/8/64 B (must fallback, scalar fault PC/addr exact, **no
  partial stores** from fast loop), base below guest_base,
  base+total wrapping 2^64.
- SMC: dst range overlapping code span start/middle/end,
  adjacent-before/after (must take fast path), dst = loop's own
  block pages.
- Budget: finite budget 1/2/10 backedges (idiom must not engage;
  budget trap PC exact), infinite (engages).
- NZCV: set each NZCV combo before loop; compare after, incl.
  exact-multiple trip (empty tail) and guard-failure paths.
- Pattern/scalar: fill pattern 0, 0xFF..FF, byte pattern with
  high bits set (strb semantics); matmul aik = 0, −1, INT32_MIN,
  brow/crow full-range random (wrapping MLA).
- CRC: init 0 / 0xFFFFFFFF / random, lengths 0..300 + 1MiB,
  FNV state compare, canonical + corrupted table.
- Invalidation: SMC-flush the loop block between entries,
  re-enter idiom after retranslation; guard-fail loop executed
  1000× (fallback copy must not re-guard per iteration —
  dispatcher/profile counter assertion).

## 9. Prototype evidence

`docs/neon-idioms-proto.c`: standalone AArch64 C + NEON
intrinsics, compiled `clang --target=aarch64-linux-gnu -O2
-march=armv8-a+crc -static`, run `qemu-aarch64-static`:

```
ALL PASS copy/fill tails 0..1024, unaligned, matmul 200,
crc table=crc32b=crc32x 200, crc+fnv 200
```

Covered: copy/fill every length 0..1024 (all tails) with
sentinel-filled buffers (no out-of-range writes), unaligned
copy offsets 0..15, matmul 8-wide MLA vs scalar 200 random
full-range cases n≤512, CRC table vs crc32b vs crc32d (8B
chunk) 200 cases, crc32b+FNV ×4-unroll vs scalar table+FNV
200 cases. Not covered by prototype: guard/fallback machinery,
SMC/budget/NZCV (emitter-level, §8 matrix), PMULL constants
(§5.2, deliberately not prototyped), on-device timing (A15
NEON throughput/bandwidth floors are device measurements).

## 10. Implementation checklist for main optimizer

1. `exit_info` two-branch-sites-to-one-stub; idiom config toggles
   per template; profile counters: idiom entries, elements,
   guard failures by reason.
2. Guard emitter helpers: flag-free range proof, SMC-disjoint,
   overlap test — shared, unit-tested encodings.
3. Templates in rank order (§7), each with §8 matrix rows added
   to harness before enabling by default.
4. v24–v27 reservation documented in dbt_internal.h register map
   (coordinate with D-E SIMD pinning lane).
5. Device A/B per idiom (toggle on/off, same IPA), history
   ingest vs build 6; report regressions per bench, crc first.
