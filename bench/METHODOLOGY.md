# LazyDBT benchmark methodology

The speed proof has two halves, and they must not be conflated:

1. **Local (dev VM, x86_64 + qemu-aarch64-static): correctness +
   code quality only.** Guest blobs run through the DBT core under
   qemu; checksums are verified and `dbt_get_stats` numbers reported
   (host insns per guest insn, dispatcher entries, chain patches/hits,
   indirect exits). **No wall-clock claims are made from emulated
   execution** — qemu's speed says nothing about on-device DBT speed.
2. **On-device (iPhone, DBT Bench IPA): the only honest wall-clock.**
   Native vs DBT vs interpreter, same work, `mach_absolute_time`,
   checksums verified in-app. This is the number that matters.

## Guest ABI

Guest programs are position-independent ARM64 blobs
(`clang --target=aarch64 -O2 -nostdlib -ffreestanding -fPIC
-fno-vectorize`, linked at VMA 0, `_start` at offset 0, no relocations):

- Loaded at `guest_base = 0x10000000`, guest RAM 16 MiB.
- Entry: `pc = guest_base`, `x0 = guest_base + 0x10000` (scratch,
  12 MiB), `x1 = scratch size`, `sp = guest_base + 16 MiB - 16`.
- Exit: checksum (u64) in `x0` and written to `[scratch]`, status 0
  to `[scratch+8]`, `x8 = 9999`, then `svc #0` (host sees
  `DBT_TRAP_SVC` with state synced). No other syscalls. This is the
  shared convention in `tests/GUEST_ABI.md`; the x8/ret fallthrough
  also lets the same blob run natively under qemu-aarch64 Linux.

## One source, three executions

Each benchmark is one C file (`bench/src/bench_*.c`) compiled three
ways: guest blob (above), native (identical C in the iOS app / host
harness, same `-O2 -fno-vectorize` so neither side gets NEON the other
doesn't), and interpreter (guest blob through `interp_run`, the
standalone API in `src/dbt_interp.h`). Inputs are generated in-place
from a fixed-seed LCG; every bench returns a 64-bit checksum
(splitmix64-mixed) that **must match** the pinned value in
`bench/src/bench_registry.c` in all three modes. A mismatch or trap is
reported as FAILED with trap kind/PC/insn — never silently timed.

Known compiler traps, handled: `fib(30)` is a pure constant call, so
the recursive bench reads `n` through a `volatile` (without it clang
folds the whole bench away — verified). The memcpy bench uses explicit
word loops, not libc `memcpy`, so the guest isn't penalized by a naive
runtime copy and native doesn't get NEON libc. CRC32 is software
table-driven, not the `crc32` instruction, so a coverage gap there
can't sink the bench (coverage is the correctness suite's job).

## Benchmarks and work amounts

Single source of truth: `bench/include/bench_common.h`.

| bench | work | what it stresses |
|---|---|---|
| fib_iter | 100M iterations | dependency chain; register pinning, NZCV, loop chaining — overhead shows immediately |
| fib_rec | fib(30) × 24 (~65M calls) | bl/ret, stack frames, return exits |
| sieve | N=4,000,000 × 6 | strided byte stores, inner-loop branches, 4 MiB traffic |
| memcpy | 4 MiB × (100 copy + 100 fill) | streaming load/store + bounds-check cost |
| matmul | 192×192 int32 × 8 | multiply-accumulate inner loop, strided access |
| vm | 2M iters × ~33 bytecode ops | switch-dispatch jump table = indirect branch per op; indirect-cache stress, representative of interpreters-as-guests |
| crc32 | 1 MiB × 32 (CRC32+FNV-1a) | table lookups, byte loads, dependent xor/shift chain |
| qsort | 200k keys × 6 | data-dependent branches, recursion, irregular access |

## Timing (on-device)

- `mach_absolute_time` around each run, converted with
  `mach_timebase_info`. Runs execute on one serial background thread
  (required: `pthread_jit_write_protect_np` is per-thread).
- Native: one untimed warmup, then timed run.
- DBT: two runs, first reported as "warmup", second as the headline
  number. `bench_run_guest` creates a fresh `dbt_ctx` per call, so
  **both runs include translation**; the pair absorbs cache-warmth
  effects, it does not exclude translation cost. That makes the DBT
  number conservative, which is the honest default for short
  benchmarks; a long-running guest amortizes translation away.
- Interpreter: single timed run (no translation to warm up). It is
  slow — seconds per bench. Total Run All is dominated by it.
- Ratios shown: DBT/native and interpreter/DBT, only when both sides
  checksum-OK.
- JIT: code cache is `MAP_JIT` + `pthread_jit_write_protect_np`
  toggling via `dbt_config` callbacks, `sys_icache_invalidate` after
  emit/patch. Before any DBT run the app probes JIT (alloc, write
  `ret`, execute, signal-guarded); if unavailable it says so in-app
  and still runs native + interpreter instead of crashing.

## Local metrics

`bench/metrics.py`: builds `bench/host/metrics.c` + core sources as a
static aarch64 binary, runs under `qemu-aarch64-static`, prints per
bench: checksum OK/FAIL, blocks translated, guest/host insns
translated/emitted and their ratio, dispatcher entries, chain
patches, chain hits, indirect exits, traps, code-cache bytes.
`--interp` also runs the interpreter (very slow under qemu — emulating
an interpreter; opt-in). If core sources are absent it falls back to
static blob analysis, labeled as such.

## Local metrics snapshot (2026-12-22, qemu)

All 8 guest checksums match pinned values under the DBT, before and
after the optimization pass below. Interpreter checksum verified
locally for memcpy, matmul and crc32 (others run without trapping;
full interpreter verification happens in-app on device, where it is
fast enough). No wall-clock from these tables.

### Before: no inline indirect cache, chain-owner bug present

| bench | blocks | guest insns xlated | host insns emitted | host/guest | dispatcher entries | chain patches | indirect exits |
|---|---|---|---|---|---|---|---|
| fib_iter | 5 | 56 | 398 | 7.11 | 6 | 4 | 1 |
| fib_rec | 12 | 72 | 1000 | 13.89 | 32,310,470 | 12 | 32,310,457 |
| sieve | 15 | 80 | 944 | 11.80 | 1,697,078 | 17 | 1 |
| memcpy | 14 | 168 | 2064 | 12.29 | 19 | 16 | 1 |
| matmul | 20 | 162 | 1996 | 12.32 | 1,563 | 24 | 1 |
| vm | 25 | 287 | 3864 | 13.46 | 62,000,029 | 25 | 62,000,002 |
| crc32 | 12 | 117 | 1218 | 10.41 | 16 | 13 | 1 |
| qsort | 43 | 293 | 3898 | 13.30 | 4,541,654 | 55 | 112,689 |

### Diagnosis

- **fib_rec / vm** were exactly the known v1 gap: every `ret` /
  jump-table `br` exited to the dispatcher (32.3M / 62M entries).
- **sieve** (1,697,078 dispatcher, 1 indirect, infinite budget — not
  budget-legitimate) was a chaining bug, instrumented and confirmed:
  1,697,060 of the entries were DIRECT exits to the loop-head block
  (0x2a4) taken from the prime-handling block's `b.hi` stub. Chained
  execution entered at 0x2a4, chained through 0x2bc into 0x2c4, and
  exited via 0x2c4's stub with exit index 0 — but the dispatcher
  patched `entry_block->exits[xi]`, whose exit 0 targeted 0x248, so
  the target check failed and the patch was silently skipped, every
  prime. Same bug inflated matmul (1,563) and part of qsort.
  Fix: unchained direct-exit stubs record the owner block's guest PC
  in `fault_addr` (executed only when unchained; the chained `b`
  jumps over it) and the dispatcher patches the owner's exit.

### Optimization: inline indirect-branch cache

4096-entry direct-mapped guest-PC→host-code table, runtime-owned,
base pointer at a fixed negative offset from state (`x19-48`).
At every `br/blr/ret`, translated code hashes the target
(`idx = ((pc ^ pc>>14) >> 2) & 4095`), loads tag+host pointer,
compares tag (`pc|1`, low bit = validity) flag-free (`eor`/`cbnz`,
guest NZCV in host flags survives), and branches to the host block
on hit — ~14 host insns total including the budget check, no state
stores, pinned registers live. Miss exits to the dispatcher with
precise state; dispatcher resolves/translates and refills (entries
also filled at translate time). SMC invalidation clears the
invalidated block's entry; full flush clears the table. Budget is
counted in-code at every indirect branch before the cache check, so
cache-hit indirect loops remain bounded (see `src/dbt.h`).
`stats.indirect_exits` now counts cache misses only.

### After (same qemu metrics run, current core)

| bench | blocks | guest insns xlated | host insns emitted | host/guest | dispatcher entries | chain patches | indirect exits (misses) |
|---|---|---|---|---|---|---|---|
| fib_iter | 5 | 56 | 434 | 7.75 | 6 | 4 | 1 |
| fib_rec | 12 | 72 | 1076 | 14.94 | **16** | 12 | **3** |
| sieve | 15 | 85 | 1030 | 12.12 | **21** | 19 | 1 |
| memcpy | 14 | 168 | 2144 | 12.76 | 19 | 17 | 1 |
| matmul | 20 | 164 | 2188 | 13.34 | **28** | 26 | 1 |
| vm | 25 | 278 | 3752 | 13.50 | **39** | 26 | **12** |
| crc32 | 12 | 196 | 1714 | 8.74 | 16 | 14 | 1 |
| qsort | 43 | 297 | 4122 | 13.88 | **66** | 61 | **4** |

Dispatcher entries are now O(blocks) for every benchmark: steady
state never leaves translated code except on traps. (Guest/host
insn counts differ slightly from the before table because the core
gained coverage — CASP, AdvSIMD structure LD/ST, FMOV vector imm —
between snapshots; stub growth from the owner store + indirect
cache check also adds emitted host insns. Checksums identical.)

Reading this honestly:

- **host/guest insns (7–15×)** counts every emitted host instruction
  (block bodies + exit/fault/SMC stubs + spill/fill) over *static*
  translated guest instructions. Blocks here are tiny (5–43 blocks),
  so per-block stub overhead dominates the ratio. It is a
  code-size/codegen-shape metric, **not** a slowdown prediction:
  executed host insns per executed guest insn in a hot chained loop
  is far lower. Do not quote it as overhead.
- **Dispatcher entries** are the chaining signal, and after the fix
  they say chaining + indirect cache work: 6–66 entries per bench
  for 50M–500M guest insns.
- **chain_hits reads 0**: hits aren't counted in the chained path
  (counting would tax the hot path). Dispatcher entries are the
  usable proxy.

## Honest limits

- **Single-threaded, EL0, flat guest RAM.** No page tables, no
  syscalls beyond the exit SVC, no FP/SIMD in these benches (scalar
  integer only, vectorization disabled both sides). Results say
  nothing about kernel guests, MMIO, or multi-threaded guests.
- **Translation included** in DBT times (fresh context per run, above).
  Steady-state-only numbers would look better; we report the
  conservative version and the warmup separately.
- **One device** (iPhone 13 Pro Max, A15), one run per mode per tap.
  Thermal state and background load affect results; run a few times
  and compare. No statistical treatment is claimed.
- **No same-device QEMU comparison yet.** There is no QEMU build in
  the app, so no QEMU number is reported. For context only, published
  cross-architecture TCG measurements exist — e.g. Linaro measured
  QEMU TCG booting Android ~8× (x86-64 guest) to ~12× (aarch64 guest)
  slower than hardware acceleration on an x86-64 host
  (https://www.linaro.org/blog/qemu-a-tale-of-performance-analysis/).
  That is a different guest/host pairing and a system-emulation
  workload; it is **not** a prediction for same-ISA ARM64→ARM64
  user-mode translation, and must not be quoted as one. A fair QEMU
  comparison needs qemu-aarch64 user-mode built for iOS running the
  same guest code on the same phone — pending.
- Interpreter baseline is our own reference interpreter (clarity-first
  switch dispatch), not a tuned production interpreter. The
  interpreter/DBT ratio flatters DBT accordingly; DBT/native is the
  ratio to judge.

## Phase 2 optimizing translator (2026-12-22, qemu stats only)

Optimizations landed, in order, harness-green after each
(`src make test`; full harness at milestones): (1) regalloc —
16 pinned guest GP regs (x0–x13, x29, x30 in host x23–x28/x0–x7/
x29/x30) + budget counter in host x8 + pinned-base addressing;
(2) NZCV lazy restore; (3) direct body-branch chaining for forward
exits + branch-to-next merging; (4) constant propagation /
move-wide + adrp/add folding / const-base bounds elision;
(5) intra-block bounds + SMC range proofs; (6) adjacent load/store
combining into LDP/STP with precise fault fallback. Design and
rejected alternatives (RAS, traces, cmp elimination, FP pinning)
in DESIGN.md "Phase 2 optimizing translator".

### Static host insns emitted, before → after Phase 2

Same `bench/metrics.py` run shape; checksums 8/8 OK both sides.
Dispatcher entries and indirect misses unchanged (already
O(blocks): 6–66 and 1–12). Guest insns translated unchanged.

| bench | host before | host after | Δ | host/guest before → after |
|---|---|---|---|---|
| fib_iter | 434 | 340 | −94 (−21.7%) | 7.75 → 6.07 |
| fib_rec | 1076 | 1002 | −74 (−6.9%) | 14.94 → 13.92 |
| sieve | 1030 | 964 | −66 (−6.4%) | 12.12 → 11.34 |
| memcpy | 2144 | 1954 | −190 (−8.9%) | 12.76 → 11.63 |
| matmul | 2188 | 2020 | −168 (−7.7%) | 13.34 → 12.32 |
| vm | 3752 | 3384 | −368 (−9.8%) | 13.50 → 12.17 |
| crc32 | 1714 | 1456 | −258 (−15.1%) | 8.74 → 7.43 |
| qsort | 4122 | 3794 | −328 (−8.0%) | 13.88 → 12.77 |
| **total** | **16460** | **14914** | **−1546 (−9.4%)** | |

Per-step static totals (sum over 8 benches): baseline 16,460 →
pinning+budget 14,952 (alternative pin set x19–x22 instead of
x10–x13 measured 15,518, rejected) → +NZCV/direct-chain/const/
range/combining 14,960 → +pinned-base addressing 14,914. The
middle step is static-neutral because combining adds ~35-word
out-of-line precise-fault stubs per pair while the other items
remove body insns; static count includes stubs and is a code-size
metric, not executed work.

### Dynamic savings (analytic, per execution; not wall-clock)

Static ratio understates Phase 2 because most wins are in hot
paths: budget check −2 host insns per back-edge/indirect branch
(finite budget; −1 when infinite); taken forward conditional/
direct exit −1 branch (stub hop removed); each operand in a newly
pinned register −1 state load/store; each extra mem op between
flag-def and flag-use −1 `msr`; range/const-proven load −3
(compare trio) and no NZCV save, proven store with SMC proof −7;
combined load pair ~16→9, store pair ~24→13 host insns; pinned
base+offset addressing −1 per mem access. fib_rec RET still goes
through the inline indirect cache (~11 host insns incl. budget,
was ~12–15); RAS was measured-by-analysis net-negative and
dropped (DESIGN.md).

### Correctness after Phase 2

`src make test`: 418 unit (was 398), 30/30 qemu smoke (was 28;
+combining values, +combine precise edge fault). Full harness:
interpreter unit 20/20, original 23 guests pass every leg
(interp/native/DBT full-state/adapter), randomized ALU
24000/24000, fuzz 1000×200 full-state match, bench checksums 8/8.
Four additional differential guests added in parallel by the
Phase 3 coverage track (neon_diff, fp_convert, struct_ldst,
atomics2) currently fail on both interpreter and DBT legs
(coverage gaps under active work there, e.g. AES/FP16 encodings
trap UNIMPLEMENTED); they are not Phase 2 regressions — the
interpreter leg fails them identically. No wall-clock claim is
made from any of this; on-device timing remains the proof.

## Methodology lock (2026-12-22, build 7 contract)

Historical comparisons use **one formula, forever**:

- **Headline geomean** = geometric mean of `dbt_ms / native_ms`
  over the **original eight benches only** (fib_iter, fib_rec,
  sieve, memcpy, matmul, vm, crc32, qsort), recomputed from ms
  values, never from rounded ratios. Stored as
  `geomean_dbt_native_8`; legacy `geomean_dbt_native` mirrors it.
- **All-bench geomean** (`geomean_dbt_native_all`) includes later
  benches (coremark, build 6+) and is reported separately. It is
  never substituted for the headline, including when it looks
  better.
- **Realistic geomean** (`geomean_dbt_native_realistic`, build 14+)
  covers json/sha256/lz4/regex/graph/matvec only, reported
  separately in app results and history, never folded into
  geomean-8. It is null unless all six are present with ok
  checksums. App-reported geomean lines are preserved as
  `reported_*`; stored geomeans are always recomputed from ms.
- The numbers: build 4 headline **2.5567×** (8 benches, so all-bench
  is the same 2.5567×). Build 6 headline **2.0703×** same-8;
  all-9 including coremark **2.0473×**. Quoting build 6 as "2.05×"
  without saying all-9, or comparing it against build 4's 2.56× as
  if like-for-like, overstates progress by construction. The
  like-for-like improvement is 2.5567 → 2.0703 (−19.0%).
- **No 1.91× exists in our records.** It matches no formula over
  build 4/6 data (same-8 2.0703, all-9 2.0473, excl-crc32 2.068,
  median ratio ~2.34, arithmetic mean 2.24). If it came from
  elsewhere, it is not comparable and must not be cited.
- Builds 4 and 6 are **permanent baselines**; their raw Copy
  Results text is kept (`bench/results-build4-2026-12-22.txt`,
  `bench/results-build6-2026-12-22.txt`) and parser tests pin
  their geomeans.
- From build 7: multi-run samples (format v3,
  `bench/RESULTS_FORMAT_V3.md`), headline ms = median, spread
  reported. Single-run historical values stay labeled n=1.
  Success criterion build 7: headline geomean < 1.8×, no
  unexplained per-bench regressions vs build 6.
