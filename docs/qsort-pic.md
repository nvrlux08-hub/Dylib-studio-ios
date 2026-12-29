# qsort + PIC investigation (build 8 lane)

Baseline: build 7 frozen, geomean-8 1.2171x. Question: qsort median
dbt 113.27 ms vs build 6 97.80 (+15.8%) — real PIC regression or
session noise? Profile: pic_installs=17, pic_demotions=1,
pic_misses=131, dispatcher=195 (build 6: 68).

## Verdict

**The qsort median regression is session noise; the PIC policy flaw
behind the counters is real but bounded to ~0.1-0.2 ms.** Both
halves matter: do not chase the median, do fix the policy.

Evidence for noise:
- Build 7 qsort cold median 98.59 ms, warm median 97.75 ms — both
  match build 6's 97.80 ms. Only the headline dbt[] median moved.
- dbt[] reps: 101.77, 92.67, 116.46, 114.29, 113.27. Native reps in
  the same interleaved session spiked to 111.34 ms (rep 4) vs
  71.04-73.80 clean reps. The slow segment hit reps 3-5.
- PIC cost bound: 131 dispatcher exits + demoted-path icache checks
  on ~112k returns is ~0.5M extra host insns worst case vs the
  bimorphic ideal — three orders below the +15.5 ms median gap.

## Root cause of the counters (real flaw)

`qsort_rec` has **two** recursive call sites (bench_qsort.c:31-32)
plus the top-level caller, so its single `ret` site is bimorphic:
return targets A/B alternate ~50/50 (transitions 55,986 of 112,688
returns in exact simulation of the bench workload, LCG + algorithm
replicated). Build 7's monomorphic sticky policy counted a "streak"
only on misses — but hits never exit to the dispatcher, so hits
cannot reset the streak. With A installed, every miss is B, the
streak reaches 8 after 8 B-returns regardless of interleaved A hits,
the PIC replaces to B, then A misses streak to 8, replaces back,
and after 16 replacements it demotes permanently.

Exact simulation vs device (single fresh-ctx run, 6 reps inside):
misses 129 vs 131, installs 16 vs 17, demotions 1 vs 1 (delta =
isort/bench_run ret sites). Demotion at ret #242 of 112,688: the
remaining 99.8% of returns ran the demoted icache path. Still
faster per-return than build 6 (9-11 vs 12 host insns), which is
why cold/warm medians held — but the PIC win was forfeited.

fib_rec was unaffected (one recursive call site + rare top-level:
effectively monomorphic, 0 demotions, -19.9%).

## Fix: bimorphic PIC (implemented, build 8)

- Emitter: two slots inline after the budget words. Slot 0 hit =
  5 host insns (cbz+ldr/eor/cbnz/b, unchanged), slot 1 hit = 8
  (slot-0 cbnz falls to slot-1 check). Demoted icache stub unchanged.
- Runtime: `pic_exit[2]`/`pic_lit_site[2]`/`pic_target_pc[2]`;
  slot 0 = first-seen (dominant, never evicted by sightings),
  slot 1 = second distinct. Third distinct target = sighting:
  same third target 8 misses in a row replaces slot 1; 16
  replacements or 256 sightings demotes. SMC unpatch clears one
  slot's tag, retains its pc for rearm; other slot untouched.
- qsort pattern under new policy (simulation): installs 2,
  misses 8 (A, B, top x6 sightings below streak), demotions 0,
  ~112,680 hits at avg ~6.5 host insns vs demoted ~9-11.
- A/B/C round-robin still demotes (bounded misses), then icache.

Expected device delta (estimate): qsort dbt -0.1 to -0.3 ms
(~0.1-0.3%, inside session noise); the value is general-purpose:
any two-caller ret/blr site (common in real code) now hits instead
of demoting. pic_installs/pic_misses/pic_demotions in the next
results should read ~3 / ~10 / 0 for qsort if the fix is live.

## Tests

- Unit: bimorphic slot emission, tag literals, slot-0 cbnz target.
- Smoke guests: `guest_pic_bimorphic` (2 alternating callers +
  rare third, 2001 calls: exact, 0 demotions, misses <= 8) and
  `guest_pic_poly` (3 round-robin callers, 9000 calls: exact,
  demotes, bounded misses). Smoke 36/36.
- Note: unit suite currently shows 2 cmp-form failures from the
  scalar lane's in-flight window-check change (cmp x15,x16 for
  window<64 vs test's cmp x15,x21), unrelated to PIC.
