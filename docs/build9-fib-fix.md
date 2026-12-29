# LazyDBT build 9: fib_iter regression fix (2026-12-22)

## Device evidence (build 8, ingested)

Build 8 geomean-8 **1.236x** vs frozen build 7 **1.2171x** (+1.6%)
despite coremark -29.1%, qsort -19.7% (pic 3/9/0 as predicted),
crc -7.3%, vm -5.7%, sieve -3.9% (dbt median ms). Cause:
fib_iter 49.73 -> 93.66 ms (+88.3%, 0.88x -> 1.65x), tight
variance, blocks 6 -> 5, static host/guest 6.107 -> 4.987
(better static, worse dynamic). Results verbatim in
bench/results-build8-2026-12-22.txt, ingested into HISTORY.md.

## Root cause (generated-code evidence)

Guest loop (bench_run_fib_iter 0x1f8, 10 insns): x8-x13 pinned,
x14 unpinned (csel dest, eor source), b.ne backedge, ret
fallthrough.

Build 8 fallthrough merging extends the loop block through the
b.ne into the exit/ret code. x14 lives in intra-block cache slot
x12 and is dirty at the merged branch; the commit was deferred
to the taken exit stub, which sets `cache_dirty_mask` on the
exit. `emit_exit_stub` only marks an exit direct-chain eligible
when `!cache_dirty_mask`, so the body b.ne could not be patched
straight to the loop head even in infinite-budget mode.

Steady-state tier-2 loop, build 8 (dump_cache, cache 0x540):
10 host body insns ending `b.ne stub`, then stub
`str x12,[x19,#112]` (x14 commit), `cbz x8,chain` (budget),
`b loop_head`. = 13 host insns and 3 taken branches per
iteration. Build 7's unmerged terminal b.ne direct-chained to
the loop head: ~11 host, 1 branch. +2 host insns and +2 taken
branches x 100M iterations = +43.9 ms (+1.3 cycles/iter at
~3 GHz), matching the device delta. Tier-2 retranslation had
the same merged shape, so it never recovered. Budget accounting
and cache commit were both correct; the cost was purely the
stub hop on the hot taken path. Merging optimizes the
fallthrough (loop exit, cold) at the expense of the taken
backedge (hot) whenever a cache slot is dirty.

## Fix

Merged conditional branches (b.cond/cbz/tbz) whose target is a
backedge (`target <= pc`) now commit dirty cache slots inline
before the branch instead of in the taken stub
(src/dbt_emit.c K_BCOND/K_CBZ/K_TBZ). The exit's
cache_dirty_mask is then 0 and direct chaining is restored.
Fallthrough pays the same stores once at loop exit; forward
merged branches keep stub commit (fallthrough-hot shape).
Precise state unchanged: commit happens before the branch on
both paths; finite-budget runs still route through the budget
stub (runtime only patches direct in infinite mode).

After fix (dump): tier-2 loop `... mov x4,x6; str x12,[x19,#112];
b.ne loop_head` direct-patched. 11 host insns, 1 branch per
iteration. Host emitted fib 490 -> 488; all other benches'
blocks/dispatcher/checksums unchanged, host emitted equal or
slightly lower (stub commits removed where backedge-merged).

Regression test (src/dbt_unit_test.c): fib-shaped loop
(add/eor x14, cmp, b.ne backedge, ret merged fallthrough)
asserts guest=5, one backedge exit, direct_word_off >= 0, and
cache commit store inline before the branch word. Fails on
build-8 code (direct=-1), passes after fix.

## memcpy +6.4% check

15.32 -> 16.30 ms median, ratio 0.83x -> 0.86x. NEON idiom fast
loops unchanged in dump (ld1/st1 64B copy, st1 64B fill, same
guard shape); merging only affects scalar setup/tail blocks
executed ~200 times against 800 MiB copied. Native median also
rose 18.54 -> 18.90 ms and both native and dbt reps rise
monotonically across the session (thermal/session drift).
Verdict: session noise, no codegen change to the hot path.
Code footprint growth (cache_used 16.7K vs build 7 8.5K) does
not touch the idiom loop. No change made; watch next rerun.

## Gate (real qemu-aarch64)

- unit 594/594 (592 + 2 regression checks), smoke 36/36
- harness ALL EXECUTED SUITES PASS (64/64 + fuzz 1000/1000)
- idiom_diff 210/210, 0 skipped
- kernels 15/15 interp+DBT UART-identical (sysrun rebuilt)
- bench metrics 9/9 checksums PASS
- ingest parser tests 9/9

## Device expectation (estimate, not a claim)

fib_iter back to ~build 7 level (~50 ms, ~0.88x) if the stub
hop was the whole delta; other benches hold build 8 gains.
Combined geomean-8 estimate ~1.10x. Falsify with n=5 rerun vs
build 7 frozen baseline (1.2171x) and build 8 (1.236x).
