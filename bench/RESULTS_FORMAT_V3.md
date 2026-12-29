# DBTBench results format v3 (build 7+)

Spec for the bench app's Copy Results output and
`bench/ingest_results.py`. Parser support landed ahead of the app
emitting it; v1 (build 4) and v2 (build 6) text still parses
unchanged and their baselines are permanent.

App-side note: this lane did not edit `ios/DBTBench` Swift sources
(main builder owns the build 7 IPA; parallel edits risk conflicts).
Implement emission per this spec in the app formatter; the parser,
history, and tests below are already in place and verified.

## Multi-run timing

Header (once, before bench sections; per-bench override allowed):

```
runs: n=5 order=interleaved seed=42
```

- `n`: repetitions per mode per bench. Recommended 5 for
  native/cold/warm/dbt; interp may stay n=1 (minutes-long) — say so
  with a per-bench `runs:` line if it differs.
- `order`: `interleaved` (native,dbt,native,dbt,… per rep — preferred,
  cancels thermal drift), `blocked` (all native, then all dbt), or
  `randomized`. Record the actual order used, never aspirational.
- `seed`: RNG seed if order/workload uses one.

Per bench, one timing line per sample, index optional but preferred:

```
fib_iter (100M iterations)
  native[1]: 57.10 ms checksum OK (31c0f1e2450bd120)
  native[2]: 56.80 ms checksum OK (31c0f1e2450bd120)
  dbt cold[1]: 52.40 ms checksum OK (...)  translation: 0.61 ms
  dbt warm[1]: 49.90 ms checksum OK (...)
  dbt[1]: 49.60 ms checksum OK (...)
  interp: 13255.25 ms checksum OK (...)
```

Rules:

- Modes: `native`, `dbt cold` (fresh ctx, translation included),
  `translation:` (core-measured emission time, on the cold line or
  standalone), `dbt warm` (cached blocks, execution only), `dbt`
  (headline: 2nd-fresh-ctx run, build-4 comparable), `interp`,
  `qemu` (reserved for the post-build-7 TCG comparison).
- Identical workload and compiler settings every rep and every mode;
  checksum on every sample. Any FAILED sample fails the bench in the
  parser (`checksum_ok=false`, `checksum_failures` counted) — failed
  samples are never averaged away.
- Parser computes per mode: samples list, headline `*_ms` = **median**,
  `*_n`, `*_min_ms`, `*_variance_ms2` (population), `*_stdev_ms`,
  `*_mean_ms`. Ratios and geomeans use medians. Single-sample
  v1/v2 benches get n=1, variance 0 — labeled as such, never
  presented as multi-run.
- Optional app summary lines are parsed and stored under
  `summaries` for cross-checking, but parser-computed stats from
  samples are authoritative:

```
  native summary: n=5 median=56.99 min=56.10 variance=0.42
```

- Warmup runs, if any, are `dbt warmup` (v1 name) and excluded from
  headline stats. State warmup count in the timing header notes.

## Real counters (profile: line)

Emit on the existing `profile:` line as `name=value` integers.
Parser already preserves and int-types all of these; definitions and
overhead rules in `bench/PROFILING.md`.

| counter | meaning |
|---|---|
| `chain_hits` | Successful chained block→block transfers actually executed (direct-chain branch taken into a patched target). Real count, not 0-placeholder. |
| `chain_transfers` | Subset/total chained transfers if distinguished from hits (e.g. indirect-cache hits included); emit both only if they differ, define the difference in run notes. |
| `chain_misses` | Direct exits that could not chain (target untranslated/invalidated) and fell back. |
| `dispatcher_fallbacks` | Dispatcher entries caused by chain/indirect misses (vs translation, budget, trap entries). |
| `host_insns_generated` | Host instructions emitted for this bench (all blocks incl. stubs; static). |
| `host_insns_executed` | Host instructions executed, if measurable without taxing the hot path (block exec-count × static block size, or profiling build). Label estimation method in notes; omit rather than fabricate. |
| `guest_insns_executed` | Guest instructions executed (same estimation rules). Enables executed host/guest ratio, the honest dynamic overhead. |
| `helper_calls` | Slow-path helper exits (existing). |
| `spills` / `spill_loads` / `spill_stores` | Register spill traffic (existing). |
| `memory_checks` / `bounds_checks` / `smc_checks` | Check sites / executed checks (existing; state which). |
| `mem_proven` / `mem_slow` | Proven accesses elided / slow-path replays (existing). |
| `retranslations` | Tier-2 re-optimizations (existing). |
| `invalidations` / `blocks_invalidated` | SMC/TLBI invalidation events / blocks dropped. |

Counting rule (unchanged): counters that would tax chained hot code
(chain hits above all) must be sampled, block-exec-count-derived, or
profiling-build-only, and the run notes must say which. A profiling
build's wall-clock is never a speed result.

## Verification

`python3 bench/test_ingest_results.py` — 9 tests: build 4/6 baseline
parse + locked geomeans, v3 synthetic multi-run (median/min/variance,
translation samples, runs header, summary lines, real counters as
ints, checksum-failure handling, coremark excluded from geomean-8).
