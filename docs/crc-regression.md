# CRC32 regression analysis (build 4 → build 6)

Read-only analysis lane, 2026-12-22. No `src/` edits, no IPA.
Dumps in `docs/crc-dumps/` (guest disasm, build-6 host cache dump via
`dump_cache.c` harness under qemu-aarch64-static, cmp-form variant
dump, loop extracts). Build-6 dump was captured from the exact
`ios/DBTBench/Sources/CBench/dbt_emit.c` codegen shipped in build 6
(flag-free check); the cmp variant was built minutes later from the
main builder's in-flight `flagfree = false` edit, so it is an A/B
candidate, not a shipped build. There is no git history in this
tree; build-4 codegen is reconstructed from DESIGN.md/PROGRESS.md
(register contract + Phase 2 NZCV/proof descriptions) and labeled
as reconstruction wherever used.

## Facts

- On device (iPhone, iOS 27.2.1): crc32 dbt 129.37 ms (build 4) →
  177.62 ms (build 6), +37.3%; ratio 1.53× → 2.09×. Native stable
  (84.36 → 85.00 ms), interp +4.9%, so this is DBT codegen, not
  thermal/methodology drift. Translation 0.034 ms, cold ≈ warm.
- Workload: 1 MiB × 32 reps = 33,554,432 iterations of a 10-insn
  guest loop (`bench/src/bench_crc.c`, guest 0x350–0x374):
  `ldrb` buf sequential, `add` counter, `cmp`, `eor` crc^byte,
  `eor` fnv, `and` index, `mul` fnv, `ldr` table[(crc^byte)&0xFF],
  `eor` crc, `b.ne`. Two reg-offset loads/iter; second load is on
  the serial crc dependency chain (crc → index → table load → crc).
- +48.25 ms over 33.55M iters = **+1.44 ns/iter ≈ +4–5 cycles/iter**
  at A15 clocks. Any root cause must account for ~4–5 cycles, not
  just 1–2 instructions of throughput.
- Static host/guest improved 7.429 → 6.612 while dynamic time got
  worse: the regression is latency/layout, not instruction count.
- Build-6 profile: memory_checks=36, bounds=23, smc=13,
  mem_proven=7, spills=109 (static sites, whole bench).

## Generated hot loop, build 6 (steady-state copy, cache+0x13b0)

35 host insns/iter (`docs/crc-dumps/host-loop-build6.txt`):

- Per load (×2): `add` guest addr, `sub x15,addr,x22` offset,
  `add x16,x15,#0x3f`, `orr x16,x16,x15`,
  `and x16,x16,#~0xffffff`, `cbnz` slow, `add x14,addr,x20` host
  addr, load. = 8 host insns around each guest load, of which the
  bounds check is a 4-deep serial ALU chain
  (sub→add→orr→and) feeding the `cbnz`.
- Unpinned guest x16 (counter), x17 (crc), x18 (fnv): **11 state
  accesses/iter** (`ldr/str [x19,#128/136/144]`, all in one 64B
  line). crc and fnv each store→load forward every iteration;
  counter is loaded 3×, stored 1×.
- No mrs/msr (flag-free checks preserve guest NZCV from the guest
  `cmp` to the terminal `b.ne`), direct back-edge, no budget stub,
  no SMC check (loads), mem_slow=0. Proof cache does not fire in
  the loop: proofs are intra-block and each (base,index) pair
  occurs once per block; the `and #0xff` index bound is not
  analyzed, so the table load is never proven.
- Loop head at cache offset 0x13b0, body 136 B, crosses the
  0x1400 boundary; 3 branches/iter (2× cbnz + b.ne). Tier-2
  retranslated copies exist (reopt=4); steady copy is instruction-
  identical to the first copy.

## Cmp-form A/B candidate (main builder's in-flight fix)

34 host insns/iter (`docs/crc-dumps/host-loop-cmp.txt`): per load
`add, sub, mrs x17,nzcv, cmp x15,x21, b.hi, add, load` (7), plus
one `msr nzcv,x17` before `b.ne`. Note mrs appears **twice** per
iter, not once: the guest `cmp` between the loads revalidates
NZCV, so each mem run saves again. Net vs build 6: −1 dynamic
insn, check chain 2-deep (sub→cmp) instead of 4-deep, but +3
flag-register ops whose latency on A15 is not free (msr nzcv sits
immediately before the loop branch).

## Build-4 reconstruction

Register contract then: x20 = host RAM base, x21 = guest size,
x22 = guest base (DESIGN.md). Per load, reconstructed:
`add` guest addr, `sub x15,addr,x22`, `mrs`, `cmp x15,limit`,
`b.hi`, `add x14,x20,x15`, load = 7, same mrs×2 + msr×1 flag
pattern as cmp form, plus back-edge stub hop (budget check,
2–4 insns) that build 6 removed. Estimated dynamic loop
≈ 35–37 host insns — **similar count to build 6's 35**. So a pure
instruction-count story cannot explain +4–5 cycles/iter; the
difference must be dependency latency and/or layout.

## Root cause, ranked

1. **Flag-free bounds check lengthens the serial chain into the
   table load's branch (most likely primary).** CRC is the only
   bench whose hot loop has a dependent load chain through the
   check: crc (state load, store-forwarded) → eor → and → add
   addr → sub→add→orr→and → cbnz resolve. Build 4/cmp form is
   sub→cmp→b.hi. Sieve/memcpy/matmul improved under the same
   check because their loads are streaming/independent and OOO
   hides check latency; crc's next iteration cannot start its
   table load until this chain + L1 load + eor + store-forward
   completes. +2 serial ALU levels × 2 loads, on the critical
   cycle, is the right order of magnitude when combined with
   branch-resolution gating of fetch/retire in a 35-insn loop.
   Evidence: only crc regressed; static ratio improved; mem_slow
   = 0 (not slow-path exits); dispatcher = 16 (not exits).
2. **Loop layout/alignment change (plausible contributor).**
   Build-6 steady loop head 0x13b0, 136 B body crossing a 128 B
   boundary, 3 branches/iter; build-4 layout unknown (no dump
   survives). Tight-loop fetch/branch-target alignment on A15 can
   swing several cycles/iter. Cannot be confirmed from surviving
   artifacts; testable by padding/alignment A/B (below).
3. **State-traffic amplification (pre-existing, not the delta).**
   11 state accesses/iter with two store→load forwards on the
   critical chain existed in build 4 too (same pin map). It sets
   the floor (~12 cycles/iter build 4) and makes the loop
   latency-bound, which is why check-chain lengthening hurts here
   and not in streaming benches. Fixing it (pin x16–x18 or
   intra-block caching of unpinned regs with fault-stub commit)
   would likely beat build 4, not just restore it.
4. **Ruled out:** proof-cache eviction (proofs never fire in this
   loop in either build; mem_proven=7 is elsewhere), tier-2
   retranslation (steady copy identical, translation 0.034 ms),
   SMC checks (none in loop), dispatcher/budget exits
   (dispatcher=16 total), delta-register pressure (guest loop
   doesn't use x20–x22), methodology/thermal (native flat,
   cold≈warm, other benches improved same run).

## Proposed fix + verification

- Ship cmp-form check (already in flight) **only as an A/B**:
  if crc recovers to ≲135 ms with other benches holding, cause 1
  confirmed. If crc stays ~170 ms, cause is layout (2) — then
  A/B loop-head alignment padding (16/32/64 B) before more
  codegen changes. Do not stack both changes in one build or the
  attribution is lost.
- Better long-term: keep flag-free check where NZCV is dead or
  loads are independent, cmp form where NZCV is live across a
  dependent load; or elide the table-load check entirely via
  `and #0xff` range analysis + const table base (index provably
  0–255, base in-window ⇒ proven). Same for buf load via
  counter-range proof. Either removes the check from the chain
  instead of shortening it.
- Pin/cache x16–x18 (analysis lane item 3) attacks the floor.

## Regression test design

- Static: dump-cache harness assertion for crc32 — hot-loop host
  insn count and check form (no `orr/and/cbnz` flag-free sequence
  in the crc loop if cmp form is chosen; or proven-load marker if
  elision lands), recorded in bench history.
- Dynamic (device): crc32 dbt ms must be ≤ build-4 129.37 ms
  × 1.05 in the same run where memcpy/sieve hold their build-6
  gains; median of ≥3 runs per P4 integrity rules.
- Correctness: existing memfault/SMC/near_end guests + a new
  guest with NZCV live across two reg-offset loads and a
  dependent table load at window edge (fault address + NZCV
  precise on slow path), differential vs interpreter.
