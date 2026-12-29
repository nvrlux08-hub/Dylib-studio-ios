# LazyDBT profiling counters

Definitions for the counters reported by DBTBench (results format v2
`profile:` line) and the existing `dbt stats:` line. The parser
(`bench/ingest_results.py`) preserves any `key=value` counter verbatim,
so new counters only need a definition here — no parser change.

Rule from the user (2026-12-22): **every optimization backed by
measurements.** A counter exists to prove an optimization moved the
thing it claimed to move, and that nothing else regressed. Counters
that tax the hot path must be compile-time optional or sampled; a
profiling build's wall-clock is never quoted as a speed result.

## Timing split (cold / warm / translation)

| field | definition | measured where |
|---|---|---|
| `dbt_cold_ms` | First run in a fresh `dbt_ctx`: translation + execution + code-cache effects. This is what a short-lived guest pays. | App: `mach_absolute_time` around first `bench_run_guest` |
| `translation_ms` | Time inside the translator only (decode/emit/patch), summed over blocks translated during the cold run. Excludes execution. | Core: accumulate around block translation in the dispatcher; expose via stats. If core timing is unavailable, app reports `dbt_cold_ms - dbt_warm_ms` labeled as an estimate, never as translation time. |
| `dbt_warm_ms` | Re-run with blocks already translated (same ctx, or fresh ctx with warm cache if that is the design): execution only. This is the steady-state number long-running guests amortize to. | App: timed run after cold run, no ctx reset |
| `dbt_ms` | Headline number kept for comparability with the build 4 baseline: 2nd run, fresh ctx, translation included. | App (existing behavior) |

Reading them: `dbt_cold - translation ≈ dbt_warm` should roughly hold;
a big gap means code-cache/icache warmth or first-touch page costs,
not translation. If `translation_ms` is a large share of cold time on
realistic workloads, adaptive tiering (translate cheap first,
re-optimize hot blocks) is justified; if it is noise, it is not.

## Profile counters (`profile:` line)

All counts are per benchmark run (the timed DBT run they are printed
with), reset per fresh ctx.

| counter | definition | measured where | overhead concern |
|---|---|---|---|
| `helper_calls` | Slow-path exits from translated code: indirect-branch cache misses + precise memory slow-replays (`indirect_exits + mem_slow_exits`). Excludes dispatcher entries for translation (see dispatcher_exits). | Increment in each helper entry (C code, off hot path). Cheap. | None on fast path. |
| `spills` | Pinned guest registers stored to `dbt_state` (spill events × registers, or events — pick one and keep it; events preferred, with `spill_loads`/`spill_stores` if split). Occur on dispatcher exit, helper call, budget expiry. | Increment in exit trampoline / spill stub (already off hot path). | None if counted in trampoline; never count inline in chained code. |
| `dispatcher_exits` | Times translated code returned to the dispatcher for any reason (direct-exit miss, indirect miss, budget, trap, SMC). Superset of `dispatcher` entries in stats; keep both only if they differ, else drop one. | Dispatcher entry (C code). Cheap. | None. |
| `memory_checks` | Emitted inline check sites in live+cumulative translated code (`bounds_checks + smc_checks`), a static density proxy. Executed-check counting inline would tax the hot path; `mem_proven` counts accesses whose check was elided by range proofs. | **Static estimate preferred**: translator counts emitted check sites per block × block execution count if available; otherwise sampled. Inline per-access counter increments in translated code are forbidden in speed builds (they would dwarf the check being measured). | High if dynamic-inline; use static×exec-count or a profiling-only build. |
| `bounds_checks` | Subset: accesses paying the flat-window bounds compare (`sub/cmp/b.hs` or TLB tag check in system mode). | Same as above. | Same. |
| `smc_checks` | Subset: stores paying the SMC span/page check. | Same as above. | Same. |
| `tlb_hits` / `tlb_misses` | System mode only: software-TLB fast-path hits vs slow-path walks. | Miss: slow path (cheap). Hit: static×exec estimate or profiling build only. | Hit counting inline is hot-path tax. |
| `retranslations` | Blocks retranslated by adaptive hot-block tiering (tier-1 → tier-2), plus `hot_blocks` = blocks promoted. | Translator (C code). Cheap. | None. |
| `flushes` | Code-cache full flushes during the run. | Runtime (C code). Cheap. | None. |

## Existing stats (`dbt stats:` line, format v1)

| counter | definition | caveat |
|---|---|---|
| `blocks` | Guest blocks translated during the run. | Static count, not executions. |
| `dispatcher` | Dispatcher entries. O(blocks) means chaining + indirect cache work; millions means exits are not chaining. | Best chaining proxy available. |
| `chain_patches` | Direct exits patched to branch block→block. | — |
| `chain_hits` | **Not counted** (would tax the chained hot path); prints 0. Do not read as "chaining unused" — use `dispatcher`. If ever implemented, sampling or profiling-build only. | Known misleading; see METHODOLOGY.md. |
| `indirect_misses` | Indirect-branch cache misses (br/blr/ret exits to dispatcher). | Hits are not counted, same reason. |
| `host_guest_insns` | Emitted host insns ÷ static translated guest insns, including exit/fault/SMC stubs. Codegen-shape metric, **not** executed overhead and not a slowdown prediction. | Tiny blocks ⇒ stub overhead dominates. |

## How to read a profile

1. Start from ratios: dbt/native per bench + geomean vs baseline in
   `bench/HISTORY.md`. A counter improvement with no ratio movement
   is not an optimization.
2. Memory-heavy benches (memcpy/matmul/sieve): watch
   `memory_checks` (and bounds/SMC split) per guest access. The
   optimization claim "hoisted checks out of loops" must show checks
   dropping toward O(pages) or O(block entries), not O(accesses).
3. Call-heavy benches (fib_rec/qsort/vm): watch `spills`,
   `dispatcher_exits`, `indirect_misses`, `helper_calls`. Call
   overhead work must move spills/exits, not just ms.
4. `helper_calls` > 0 in a micro-bench means a slow path is being hit
   in steady state — name it before optimizing anything else.
5. Cold/warm: translation share justifies (or kills) adaptive
   tiering work; `retranslations` + warm-ms delta proves tiering
   paid for itself.
6. Correctness gate, always: checksum OK on every row, plus the
   correctness suite green. A faster number with a wrong checksum
   or weakened SMC/fault precision is a regression, full stop.

## Adding a counter

1. Define it here (what, where measured, overhead).
2. Emit it on the `profile:` line as `name=value` (integers; the
   parser preserves unknown keys automatically).
3. If counting taxes translated code, gate it behind a profiling
   build flag and say so in the run notes; never mix profiling-build
   timings into HISTORY.md speed comparisons.

## Real counters (format v3, build 7+)

Parser support landed ahead of core emission; see
`bench/RESULTS_FORMAT_V3.md` for the full spec. New counters:
`chain_hits` (real executed chained transfers — replaces the
0-placeholder; sampled/derived/profiling-build counting only, method
stated in run notes), `chain_transfers`, `chain_misses`,
`dispatcher_fallbacks`, `host_insns_generated`,
`host_insns_executed`, `guest_insns_executed` (executed host/guest
ratio is the honest dynamic overhead; estimation method labeled,
never fabricated), `invalidations`, `blocks_invalidated`.
Existing counters keep their definitions above; if a counter's
meaning changes (e.g. memory_checks static→executed), rename it or
state the change in run notes — silent redefinition breaks history
comparisons exactly like a changed geomean formula.
