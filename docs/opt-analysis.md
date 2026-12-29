# LazyDBT optimization analysis: calls / superblocks / SIMD

Scope: analysis only, no `src/` edits. Main optimizer owns memory-check
optimizations first, then implements from this list. Baseline is the
on-device build-4 run (iPhone, iOS 27.2.1, translation included,
2nd run): fib_rec 2.59× native (static host/guest 13.92), vm 3.06×
(12.17), qsort 1.38× (12.77), memcpy 4.51× (11.63), matmul 4.43×
(12.32), sieve 3.37× (11.34). Geomean over all 8 benches ≈2.5×.

Generated-code dumps: `docs/opt-dumps/` — guest disassembly
(`guest-*.txt`), translated code-cache disassembly (`host-*.txt`,
includes dead pre-reopt blocks and exit/fault stubs, so static counts
overstate hot-path cost), raw cache binaries, and `dump_cache.c`
harness. Current-tree static live ratios from the dump run:
fib_rec 1000/72=13.89, vm 2784/289=9.63, qsort 3804/297=12.81,
memcpy 1438/168=8.56, matmul 1930/164=11.77 (memcpy/vm already
improved vs build-4 by the main optimizer's in-flight work; treat
build-4 as the device baseline, current tree as analysis target).

## Where host instructions actually go (dynamic, hot loops)

Static host/guest is stub-dominated; dynamic host/guest in hot loops
is ~3.4–4.1 for memcpy/matmul/sieve, consistent with time ratios.
Per-iteration host cost, steady state, current tree:

| loop | guest/iter | host/iter | dominant costs |
|---|---|---|---|
| memcpy copy /32 B | 14 | ~51 | 8 mem accesses (37: 2 full checks + SMC, rest proven), 11 spill traffic for unpinned x14/x17/x18 |
| memcpy fill /32 B | 6 | ~18 (tier-2 quad) | 1 bounds check + SMC + pattern reload per iter |
| matmul /MAC | 7 | ~29 | 2 loads full check each (proof key = written index), store SMC, x19 unpinned commit+reload |
| sieve mark /byte | 4 | ~14 | check 6 + SMC 3 + addr |
| sieve zero /byte | 3 | ~17 | check+SMC+writeback commit+counter spill |
| fib_rec /call | ~11 avg | ~45–55 | frame: 4 stack mem ops ×8–13, bl 2, ret indirect-cache ~13, x19/x20 state traffic |
| vm /dispatch | ~8–10 handler | +13 | indirect stub: budget 1–3 + hash/tag/br ~10, every bytecode op |

Call/return sequences today (`src/dbt_emit.c` K_B_BL ~:2146,
K_BR_BLR_RET ~:2193, indirect stub ~:3061):
- `bl`: `ldr x30,[lit]` (return guest PC) + `b` exit stub, direct-
  chained after first execution. 2 host vs 1 guest. Already good.
- `blr`: snapshot target to x13 (1 mov unless already x13) +
  `ldr x30,[lit]` + `b` to indirect stub.
- `ret`/`br`: mov x13,target + `b` stub + budget (`cbz x8` taken
  when infinite; `sub`+`cbnz` when finite) + indirect cache
  (`eor/ubfm/ldur/add/ldp/orr/eor/cbnz/br` = 9) ≈ **12–14 host**
  vs 1 guest. This is the single biggest per-event tax in
  fib_rec (64.6M returns) and vm (66M dispatches).
- Pinned regs (guest x0–x13, x29, x30) already survive calls with
  zero spill — "pinning across direct calls" is done. What spills
  is guest x14–x28 (state-resident, reloaded per instruction, no
  intra-block caching): fib_rec's x19/x20, qsort_rec's callee-saved
  set, memcpy's x14/x17/x18, matmul's x19. That, not call sequence
  length, is the call-path cost after `ret`.

## Designs

### D-A. Loop idiom recognition + NEON fast loop (copy/fill/zero/madd)

Guard-then-fast-loop with scalar tail: tier-2, EL0 only, infinite
budget guard (`cbnz x8,fallback`), whole-range bounds + exact
SMC-disjoint + overlap guards flag-free, fast loop uses x9–x16 +
reserved v24–v27 only, then set counter/offset to last-iteration
values, one `cmp` to restore exact NZCV, fall into original body
for the tail. Guard failure = zero partial effects, scalar replay
gives exact fault PC/address/NZCV/SMC behavior. Emit body twice
(tail copy + fallback copy with self-backedge) to avoid re-running
guards per iteration on inapplicable loops; needs `exit_info` to
patch two branch sites to one stub.

- Copy (bench + libc word loop, increment and decrement forms):
  `ld1/st1 {v24–v27.2d}` 64 B/iter. **51/32 B → 2/32 B.**
  Overlap guard whole-range `dst<=src || dst>=src+total`.
- Fill/zero (bench fill, memset, sieve zero, matmul C-zero):
  `dup` pattern once, `stp q`/`st1` 64 B/iter.
  Fill **18/32 B → 1.5–2/32 B**; sieve zero **17/B → 0.0625/B**.
- Matmul madd: `dup v26.4s,wA; ld1/mla/st1` 4-wide (8-wide variant).
  Integer MLA lane-exact. **29/MAC → 1.5/MAC** (1.25 8-wide).
  Overlap guard: brow/crow disjoint or identical.
- Expected device: memcpy 4.51×→~1.2× (bandwidth floor), matmul
  4.43×→0.3–0.6× (beats scalar native; guest is `-fno-vectorize`,
  report as vectorization win), sieve 3.37×→~2.5× (zero only).
- Risks: template aliasing constraints, trip-count derivation,
  partial-effect exactness (solved by guard+tail), SMC (exact
  disjoint guard), finite budget (excluded), system mode excluded
  (alignment/TLB/IRQ latency). Matching in `dbt_emit_block` before
  peephole loop; block = body + terminal backedge to `block_pc`.

### D-B. Per-site monomorphic PIC for ret/blr + indirect slimming

PIC only for `ret`/`blr` (not `br`): cached target literal +
patched direct `b`, hit = budget(1)+`ldr/eor/cbz/b` = **5 host**
vs 13, saves 8 × 64.6M rets ≈ 520M host insns on fib_rec. Miss
exits to dispatcher (not icache, else PIC never installs);
demote to icache permanently after 2 distinct targets, so
polymorphic sites cost ≤2 dispatcher exits then today's cost.
vm dispatch is 11-target polymorphic — PIC useless there.
SMC/flush: PIC literal+branch registered on target's incoming
list, unpatched on invalidation. Bimorphic PIC (hit-2 = 8) is
the intermediate step if demotions are frequent; RAS only if
>2 hot stack-disciplined targets proven AND a register frees.

Indirect slimming bundle, stackable, −3/indirect everywhere
(vm's main win, ~198M host insns): (1) inline cache check at
terminal branch, drop `b stub` (−1); (2) hash from source reg
directly, drop `mov x13` (−1, only `blr x30` snapshots);
(3) plain tag + empty entries preset to shared miss trampoline,
drop `orr #1` (−1). Result ret 13→10, vm br 14→11 infinite.
Plus: `movz x30,#retpc` over literal load when 1 chunk (same
count, −1 load-port op/call), body `msr nzcv` for unconditional
bl to direct-patch (−1), budget-word W0 patching (−1 finite-mode
back-edge/indirect). 2-way icache = zero bench effect, pure
anti-ping-pong insurance for real guests; larger table/hash
changes not recommended.

### D-C. Unpinned-register caching / pin remap

Guest x14–x28 reload from state per instruction. Two options:
1. Intra-block caching: allocate scratches x9–x16 to hot unpinned
   regs within a block, commit in exit/fault stubs. Saves ~2 host
   per unpinned operand use; fib_rec frame, memcpy counters,
   matmul x19, qsort callee-saved all benefit. Risk: fault/SMC
   stubs must commit cached regs before precise exit (bookkeeping
   like NZCV x17 slot); scratch pressure vs mem-address temps.
2. Pin remap: swap some x6–x13 pins for x19–x22 callee-saved.
   Previously measured worse on static count (DESIGN Phase 2:
   14,952 vs 15,518) — but that was pre-idiom; re-measure after
   D-A, since idioms remove memcpy/matmul spill sensitivity and
   call-heavy code (fib_rec/qsort/real guests) favors callee-saved.
- Expected: fib_rec host/call −6–10, qsort −10–20% dynamic.
  Stacks multiplicatively with D-A tails/guards (once per loop).

### D-D. Superblocks / traces (adaptive, hot only)

Previously rejected: chaining already leaves one branch at block
boundaries. That reasoning holds for direct branches; traces earn
their keep only where they remove indirect-cache checks and
per-block budget/check overhead: vm dispatch loop, fib_rec
call/return pair, interpreter-as-guest generally.
- Formation: tier-2 reopt trigger (existing `reopt_blocks`
  machinery) on hot back-edge/indirect site; trace = straight-line
  sequence through predicted indirect targets with guard compares
  (`eor/cbnz` to side exit) at each predicted indirect branch,
  budget check once at trace head (count = trace guest insns,
  finite-budget exactness: only under infinite budget or charge
  full trace length and exit mid-trace precisely via guards).
  Hooks are unusually ready (`dbt_exit` patch/incoming lists,
  centralized chain/unchain, conservative SMC span invalidation),
  but quantified payoff is small: fib ~1–2/call vs PIC 8/ret,
  vm merge −1/op vs slimming −3. Defer until D-B/D-C land and
  re-profile; if pursued, fallthrough-successor merge only,
  baseline block retained for indirect entry.
- SMC: trace covers multiple guest ranges — invalidation by any
  covered PA page, side exits unchain like direct patches.
- Expected: vm dispatch 13→~5 (guard+fallthrough), fib_rec
  call+ret pair −8–12. High implementation risk (duplicated
  blocks, multi-range SMC, guard exit state exactness, code-cache
  growth). Do after D-B; D-B captures most of the win cheaper.
- Compare-branch fusion belongs here: `cmp`+`b.cond` → `cbz/tbz`
  only where trace liveness proves NZCV dead after; in normal
  blocks NZCV is live-out/precise-on-fault, fusion already
  correctly rejected (DESIGN Phase 2.2).

### D-E. FP/SIMD register pinning

Guest v0–v31 all state-resident today: SIMD op = 4 host (5
accumulating), FP2 = 4, FP3 = 5. Identity-map guest v0–v23 →
host v0–v23, scratches v24–v27 (reserve for D-A fast loops),
v24–v31 via state. Stage 1 caller-saved only (v0–v7, v16–v23,
no host save); stage 2 add v8–v15 with trampoline d8–d15 save.
Trampoline fill/spill q0–q23 (~32 insns per dispatcher entry+exit,
zero in chained loops). Per-op **4–5 → 1**.
- Zero effect on current benches (scalar guests); large effect on
  real NEON/FP guests. Rank by guest-realism, not bench geomean.
- Risks: exit-path spill completeness (all exits funnel through
  `dbt_exit_trampoline`), host callee-saved preservation, CPACR
  FP-trap emulation unchanged (emitter traps before v use).

### D-F. Interleaved ld/st widening (non-template copies)

Generalize `emit_quad_ldst` to interleaved ld/st windows:
overlap guard + `ld1/st1` or ldp/stp into scratches, fallback =
original emission. Copy mem part 37→23, iter 51→37. Largely
subsumed by D-A for loop shapes; keep for straight-line copies
(struct copies, prologue/epilogue spill blocks).

### Rejected / deferred

- **RAS for RET**: push cost ≥5–6 on every bl/blr, no free register
  for cached top, saves ≤5 vs indirect cache; net-negative on
  fib_rec. D-B PIC is the better return predictor here.
- **DC ZVA fill**: permission/alignment conditions, no gain over
  `stp q` zero loop.
- **Sieve marking widening**: variable stride, unsafe generally;
  stride-aware chunked proof is main optimizer's memory scope.
- **Compare-branch fusion in normal blocks**: NZCV live-out.

## Ranking by expected geomean impact / risk

| # | design | benches moved | expected | risk |
|---|---|---|---|---|
| 1 | D-A idioms (zero→fill→copy→madd) | memcpy, matmul, sieve | 4.51→~1.2, 4.43→~0.5, 3.37→~2.5 | med (exactness machinery) |
| 2 | D-B PIC ret/blr + slimming | fib_rec, vm, qsort | ret 13→5, vm br 14→11; fib_rec 2.59→~2.0, vm 3.06→~2.4 est. | med-low |
| 3 | D-C unpinned caching | fib_rec, qsort, all | −6–10 host/call; qsort −10–20% dyn | med (fault commit) |
| 4 | D-E SIMD pinning stage 1 | real NEON guests | SIMD op 4–5→1 | low-med |
| 5 | D-D traces | vm, fib_rec | dispatch→~5, beyond D-B incremental | high |
| 6 | D-F interleaved widening | non-template copies | iter 51→37 where D-A misses | low |

Geomean estimate if 1–3 land: memcpy 1.2, matmul 0.5, sieve 2.5,
fib_rec 2.0, vm 2.4, qsort ~1.2, fib_iter/crc unchanged
1.62/1.53 → geomean ≈1.45× (from ~2.5×). Estimates to falsify
on device, not claims.

## Measurement plan

1. Static: host_words asserts per template block tier-1 vs tier-2;
   `host_insns_live`, spill/check emitted counts; per-design config
   toggles for A/B bisection.
2. Correctness differential vs interpreter: overlap matrix
   (dst=src−8/src/src+8/src+32/disjoint), alignments 0–15, trip
   0/1/2/3/4/5/chunk±1, range straddling guest_size (fault
   PC/addr/regs/NZCV exact, no partial stores), dest overlapping
   code span (SMC exit+resume), finite budget (idiom/PIC/trace
   must not break budget exactness), aliasing variants, matmul
   brow==crow/shifted overlap, PIC refill after SMC invalidation.
   Full-state compare, not checksum only.
3. Device: build-4 methodology, ablation order D-A zero → fill →
   copy → madd → D-B → D-C → D-E1. Regression watch fib_iter/crc
   (guard overhead only where matched) + new NEON guest microbench
   for D-E. Native NEON memcpy reference for bandwidth floor.

## Reproduce dumps

```sh
cd ~/workspace/projects/arm64-dbt
python3 bench/metrics.py            # static stats, checksum PASS
# dump harness (docs/opt-dumps/dump_cache.c) built like metrics.c:
clang --target=aarch64 -O2 -nostdlib -ffreestanding -static \
  -fno-stack-protector -fno-vectorize -I bench/host/shim \
  -I bench/include -I bench/build -I src \
  -o docs/opt-dumps/dump_cache docs/opt-dumps/dump_cache.c \
  bench/src/bench_runner.c bench/src/bench_registry.c \
  bench/src/bench_*.c src/dbt_*.c src/dbt_trampoline.S \
  -fuse-ld=lld -Wl,-m,aarch64elf   # bench_*.c: list explicitly, no dup registry
qemu-aarch64-static docs/opt-dumps/dump_cache fib_rec  # hex cache dump
llvm-objdump-23 -d bench/build/guest/fib_rec.elf       # guest disasm
aarch64-linux-gnu-objdump -b binary -m aarch64 -D cache.bin
```
