# Build 16 coremark regression bisect

2026-12-23. Build 16 device (iPhone iOS 27.2.1, n=5 medians,
all checksums OK): geomean-8 **1.1234x** (best yet, vs frozen
build 14 1.1269x), realistic 1.7136x (vs build 15 1.7023x),
matvec 127.97 ms, sha256 88.75, json 48.92 — but coremark
**182.66 ms vs 129.62 build 15 / 129.71 build 14 (+41%)**,
native stable 112.83. All reps tight (181.02-183.80, cold/warm/
headline all ~182): deterministic codegen effect, not thermal.
Ingested verbatim `bench/results-build16-2026-12-23.txt`
(v1.12/16, sha256 003b2c52...), transcription validated by
median/min/population-variance consistency + parser geomeans
matching app-reported exactly. **Not frozen** (unexplained
regression, per contract).

## Static delta (coremark)

host_insns_generated 10226 -> 7754 (-24%), mem_checks
238 -> 115, mem_proven 27 -> 150 (win 3 lookahead),
spill_loads 415 -> 327 (win 4 alias forwarding), spills
757 -> 669. Blocks 39, dispatcher 42, chain_patches 40,
indirect_misses 1: unchanged.

## Ruled out

- **Slow-path replay**: profile `mem_slow` is the *dynamic*
  `mem_slow_exits` counter (src/dbt.h, cbench.c:485) and is 0.
  The widened-window near-top cliff (smoke test) never fires
  dynamically. Layout confirms: scratch at guest+0x10000,
  12 MiB, in 16 MiB guest — hot data ~4 MiB from top; stack
  accesses via x29/sp are lookahead-excluded.
- **Extra dispatcher/indirect exits**: counters identical.
- **Thermal/session**: native stable, reps tight, other
  benches normal-to-better in same session.
- **Correctness**: checksums OK all reps.

## Remaining hypotheses (ranked)

1. **Branch-predictor / layout aliasing (most likely).**
   Win 3 removed ~123 static cmp+b.hi check branches and
   shrank hot blocks; win 4 removed 88 state loads. Coremark
   is the most branch-heavy bench (data-dependent list
   insertion ~78M while-iters, text state machine 4.9M).
   Removing branches shifts BTB/TAGE indexing and block
   layout (blocks 16B-aligned in code cache,
   dbt_runtime.c:781) for the remaining hot conditional
   branches. Deterministic +41% with tight reps fits
   predictor aliasing / hot-loop fetch alignment, the same
   class as the build-7 crc32 lesson (fewer/better static
   insns, worse device time via dependency/layout).
2. **Dependency-chain change from win 4 alias forwarding.**
   preload mov-from-alias / duplicate-operand reuse replaces
   L1 state loads with reg-reg movs on the alias producer's
   chain. Renamed on A15, expected neutral, but coremark's
   pointer-chasing list loop is latency-bound; a serializing
   mov in the cur=nodes[cur].next chain would hurt exactly
   here and nowhere else much. Sha/json also got win 4 and
   were neutral/slightly worse (88.75 vs 87.20 cool build 14;
   48.92 vs 46.96), consistent with small real cost.
3. **NZCV save/restore removal changing flag-dependency
   scheduling** in proven accesses. Expected win, listed for
   completeness; bisect variant (a) covers it.

## Bisect matrix (device A/B, one variable each)

Build variants from build-16 tree, coremark + sha + json only
if app allows subset, else full Run All cool+unplugged:

- (a) `DBT_PROOF_LOOKAHEAD=0 DBT_PROOF_SMC_INF=0` (win 4 only).
  Flags-off already reproduces win4 baseline statically
  (build16 doc). If coremark back to ~130: win 3 layout/
  predictor effect. If still ~182: win 4.
- (b) lookahead on, cap 512 -> 128 -> 64. Cap 64 = no widening
  beyond default window (proofs only from default window);
  isolates widening vs proof-recording.
- (c) win 3+4 on, code-cache block alignment 16 -> 64
  (dbt_runtime.c:781). If coremark recovers: fetch/BTB
  alignment; keep 64B align if code-cache cost acceptable
  (39 blocks coremark; worst bench json 178 blocks, +~4KB).
- (d) if (a) indicts win 4: alias forwarding off for
  preload_dst only, then src_reg install only.

## Fix plan (prepare, tier-2 lane integrates — emit owned there)

Do not clobber `src/dbt_emit.c` while tier-2 loop regalloc
lands. Recommended integration order after tier-2 gate:

1. Land variant (c) 64B block alignment first if (a)/(b)
   show layout sensitivity — cheap, general, also de-risks
   tier-2 loop-entry alignment.
2. Tune lookahead cap to smallest cap retaining sha/json/
   vm static wins (try 128); coremark proven count will
   drop but device time is the metric.
3. If win 4 indicted: gate alias forwarding by profitability
   (only when alias producer is not on a load-use chain),
   or drop preload mov (keep duplicate-operand reuse).
4. Add dynamic `mem_slow_exits` + executed-check estimate
   to BUILD-NOTES watch list; static host_insns alone
   mispredicted this build — record in METHODOLOGY.

Until bisect lands: build 14 remains frozen baseline
(geomean-8 1.1269x); build 16 headline 1.1234x must always
be quoted with the coremark +41% regression attached.
