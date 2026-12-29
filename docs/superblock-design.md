# LazyDBT superblock / trace design

Scope: design only, read-only on `src/`. No IPA. Baseline is build 9
on-device (iPhone 13 Pro Max / iOS 27.2.1, n=5 medians,
geomean-8 **1.1574x**, all-9 1.2015x; `bench/HISTORY.md`):
fib_iter 0.97x, fib_rec 1.85x, sieve 1.66x, memcpy 0.82x,
matmul 0.39x, vm 2.02x, crc32 1.26x, qsort 1.32x,
coremark 1.62x. The tree also contains in-flight build-10
self-loop cache-commit deferral (`self_defer_mask` in
`src/dbt_emit.c`); re-measure that baseline before implementing
anything here, because it already captures part of the
loop-carried-cache win for write-before-read slots (fib_iter).

All savings below are **estimates from dynamic host-insn counts**,
to be falsified by device A/B. Host-insn savings do not convert
1:1 to time: vm/coremark run at higher host IPC than native guest
IPC because DBT check/state insns overlap native latency
(`docs/build8-vm-coremark-analysis.md`).

## 0. Verdict

Traces are no longer the first lever they were in
`docs/opt-analysis.md` D-D. Since then, fallthrough merging
(build 8), intra-block register caching (build 8), frame-pair
combining (build 8), bimorphic PIC (build 8), NEON idioms
(build 7), and the fib backedge fix (build 9) have captured much
of what a naive trace would have won. Direct chaining already
leaves one branch at most block boundaries.

What remains for traces, in order of value/risk:

1. **Loop-carried cache/NZCV state across a backedge** in an
   already-merged loop block (coremark insert inner, sieve
   scan+increment). Today cache slots commit and reload at every
   block boundary; a tier-3 loop version keeps them live across
   iterations and commits only on side exits/faults.
2. **Dispatch superblock** for interpreter-as-guest shapes (vm):
   dispatch + decode + all handler segments in one trace,
   guest indirect branch replaced by a host jump table / guard
   tree, cache slots and NZCV state live across the whole cycle.
   This is the single biggest remaining trace win.
3. **Static taken-successor superblock** (fib_rec entry ->
   internal -> loop-call): merge a conditional branch's taken
   successor, not just its fallthrough. Modest win, moderate
   emitter work.
4. **General profile-guided trace recording**: defer until 1-3
   land and re-profile. It is the highest-complexity piece and
   the benches do not need it to capture most of the value.

Do not build a general trace recorder first. Build the
representation (multi-segment block, side exits, multi-range SMC)
once, use it for 1-3 with static formation, and only add recording
if a real guest profile demands it.

## 1. What already exists (do not re-design)

- **Tier-2 re-optimization**: a backedge exit being chained proves
  the target is a hot loop head; the dispatcher retranslates it
  once at `opt_level=2` (quad combining, NEON idioms) in
  `dbt_run` (`src/dbt_runtime.c`). SMC invalidation drops it back
  to baseline. There is no execution counter: first backedge
  chain is the only hotness signal, and chained execution is
  invisible to the dispatcher thereafter.
- **Fallthrough merging** (build 8): a block extends through up
  to 4 conditional branches into the fallthrough successor,
  guest range stays contiguous, taken path exits via stub with
  cache commit there. This already creates superblock-shaped
  code for contiguous paths: coremark `0x354`+`0x364`, sieve
  scan+prime, vm dispatch A+B are single merged blocks today.
  Cost already paid: code footprint growth from overlap
  duplication (memcpy cache_used 8.5K -> 16.8K, matmul
  11.5K -> 26.9K in build 8).
- **Intra-block register caching** (build 8): top-2 unpinned
  guest regs (x14-x28/SP) in host x11/x12, lazy load, dirty
  commit before every terminal/trap and in every fault/SMC/slow
  pending stub via snapshot mask. Slots are empty at block
  boundaries. Build-10 in-flight: self-loop deferral skips the
  commit when the slot is overwritten before any read/trap on
  re-entry.
- **NZCV**: host NZCV is guest NZCV at block boundaries;
  `host_valid || x17_valid` invariant inside a block; bounds/SMC
  compares save flags to x17 (`mrs`) and restore lazily (`msr`)
  before the next flag consumer or exit stub.
- **Direct chaining**: body branch or stub word patched to target
  block, incoming-chain list per target, unchain on SMC/flush.
  Backedge direct patch only in infinite-budget mode; finite
  budget routes through the stub budget check. `set_budget_mode`
  re-patches all chained backedges on mode switch.
- **Bimorphic PIC** for ret/blr (EL0): slot-0 hit 5 host insns,
  slot-1 hit 8, sighting/demote policy, incoming list via
  `pic_exit[2]`, SMC unpatch retains target pc for rearm.
- **Inline indirect cache**: 4096-entry direct-mapped
  guest-PC -> host-code, flag-free check, miss exits to
  dispatcher. `br` (vm dispatch) uses this; hit is ~9 host insns
  including budget `cbz`.
- **NEON idioms** (tier-2 EL0): guard + fast loop + scalar tail,
  infinite-budget only, exact SMC/bounds/overlap guards.
- **SMC**: per-4K-page refcounts (`page_refs`), conservative
  code-span check in translated stores, `dbt_invalidate_range`
  frees overlapping blocks (unchain incoming/outgoing/PIC,
  clear icache entry), full flush on code-cache exhaustion.
- **Caps today**: `DBT_MAX_GUEST_INSNS=64` per block,
  `DBT_MAX_EXITS=8`, pending stubs 512, emit buffer 8192 words,
  code cache 16 MiB in DBTBench. Hash holds one block per
  (guest_pc, class_key).

## 2. Definitions

- **Baseline block**: today's block (tier-1 or tier-2, possibly
  fallthrough-merged, possibly idiom). Always retained for every
  guest PC a trace covers. Side exits land in baseline blocks.
- **Superblock**: statically formed multi-segment block following
  predicted successors (fallthrough, unconditional `b`,
  conditional taken, dispatch switch) with side exits at every
  deviation. No recording needed; formation is a CFG walk from a
  hot anchor.
- **Trace**: profile-recorded path through blocks, guards at
  conditional/indirect deviations, side exits to baseline.
  Deferred (phase 4).
- **Loop trace / tier-3 loop version**: retranslation of one
  merged loop block whose backedge targets its own head, with
  cache slots (and NZCV/proof state where sound) live across
  the backedge. Segments = 1 guest range; the win is purely
  state carry, not path prediction.
- **Anchor**: guest PC where a superblock/trace is entered.
  Internal segment PCs are only entered via the trace path;
  other entries use baseline blocks.

## 3. Formation triggers and hotness

First-backedge chaining (tier-2 trigger) proves a loop ran once.
That is enough for tier-2 retranslation (same guest range, small
duplication) but not for trace formation (multi-segment
duplication, formation cost, footprint). Traces need a hotness
count, and chained execution provides none today.

### 3.1 Counting epoch (phase 0, prerequisite)

When a tier-2 head's backedge is first chained, do not
direct-patch it yet. Route it through a counting stub:

```asm
; backedge stub, infinite budget (finite: budget check first)
        ldr  x16, [counter_lit]     ; &block->hot_count
        ldr  x15, [x16]
        add  x15, x15, #1
        str  x15, [x16]
        cmp  x15, #TRACE_HOT        ; default 8192
        b.hs .Lhot_exit             ; dispatcher: form or reject
        b    head_block             ; patch word, as today
```

- Counter lives in `dbt_block` (new `uint64_t hot_count`); the
  stub is inside the owner block, so SMC freeing the owner makes
  the stub unreachable with it. Literal holds the counter
  address; dual-map code cache writes go through the existing
  write-alias path at emit/install time only.
- Multiple backedges to one head share the head's counter; each
  owner stub increments it. Threshold exit is a new internal
  kind `DBT_KIND_HOT` (or `DBT_KIND_DIRECT` with a flag in
  `trap_insn`): `exit_pc` = head pc, `fault_addr` = owner pc,
  exit index as today. Dispatcher forms a trace, or marks the
  head `trace_state = REJECTED` and chains the backedge direct
  (infinite) / via stub (finite) exactly as today.
- Finite budget: budget decrement/check runs before the counter
  increment, in the existing stub order. Threshold exit is
  internal and invisible to the embedder; remaining budget is
  in `state.budget` via the trampoline and must not be reset by
  formation. Budget-exhaustion exit still commits cache/NZCV
  and reports the precise target PC.
- Cost: ~5 extra host insns per backedge for the first 8192
  iterations of each tier-2 loop head (~41K host insns, ~0.003 ms
  at bench marginal rates), then direct chaining as today.
  Short loops (< 8192 iterations) never direct-chain their
  backedge and pay the stub tax for their whole life; that is
  the main regression risk of phase 0 and must be A/B measured
  on cold/short-loop guests, not just the benches. Mitigations:
  threshold A/B at 4096/8192/16384; only count heads that are
  trace-eligible by static shape (section 4), so ineligible
  loops (idiom heads, single-block loops with no carry win)
  direct-chain immediately as today.
- Break-even: trace formation translation is est. 5-30 us
  (bench total translation is 0.01-0.12 ms for all blocks). At
  a saving of ~5 host insns/event and ~15M host insns/ms
  marginal, formation pays back after roughly 15K-90K further
  events. Threshold 8192 proves hotness, not profitability;
  formation also requires the static profitability estimate in
  section 4.3. If a loop ends shortly after formation, the loss
  is bounded by formation cost + footprint, never correctness.

Indirect sites have no equivalent signal: PIC installs/misses
and icache misses are dispatcher-visible, hits are not. The vm
dispatch superblock triggers off the dispatch-A head backedge
(handler `b` to A), so no indirect counter is needed for
phase 2. A general indirect trace (phase 4) needs either a
recording epoch (section 9.4) or a counter variant of the
icache check; do not add a per-hit counter to the speed build.

### 3.2 Eligibility (v1, all phases)

- EL0 only, `!wrap_mask_memory`. System mode is excluded:
  TLB/class keying, VA-page block boundaries, IRQ poll points,
  PA-page SMC, and DAIF-unmask no-chain exits make multi-segment
  traces a separate design. Revisit only with a system-mode
  profile showing dispatcher/chaining overhead dominates.
- Anchor is tier-2 and hot (section 3.1), not an idiom block.
  A trace segment must not be an idiom loop body: idioms already
  own their guard/fast-loop/tail state machine, cache slots are
  off inside them, and including one gains only a boundary hop.
  Side-exit to the idiom baseline block instead.
- No segment contains: trap/system/unimplemented encodings,
  atomics/exclusives/LSE/CAS/CASP, barriers, DC ZVA, LDAPUR,
  SIMD load/store structures. These have helper/precise-exit
  semantics that multiply the side-exit matrix for no bench
  gain. Scalar FP is allowed (v regs commit per insn to state;
  no GP cache interaction).
- Internal `blr`/`ret` only as trace terminal (existing PIC) or
  guarded return (phase 4). Internal `bl` only in the static
  call superblock (phase 1b) with a guarded return.
- Every segment guest range is 4-aligned, inside the guest
  window, and decodes cleanly at formation time. Segments may
  repeat the anchor (loop closure) but otherwise must not
  overlap each other; overlapping segments make SMC range
  accounting and side-exit PC mapping ambiguous for no gain.
- Caps (section 7) and profitability (section 4.3) pass.

### 3.3 Profitability estimate at formation

The former computes, from segment shapes only:

```
saved_per_event ~= boundary_hops_removed
                 + cache_commits/loads_removed_per_cycle
                 + nzcv_mrs_msr_removed_per_cycle
                 + indirect_check_insns_removed   (guard/switch cost subtracted)
                 + mem_checks_proven_across_segments
require saved_per_event >= 2
require hot_count * saved_per_event >= 4 * trace_host_words
```

The second inequality is a footprint/amortization guard, not a
time claim. Rejection is recorded (`trace_rejected_profit`) and
the head is marked REJECTED until SMC/flush, so formation is
attempted at most once per head per code version.

## 4. Representation

### 4.1 Block versioning

Hash still holds one baseline block per (pc, class). A trace is a
separate `dbt_block` linked from its baseline anchor:

```c
typedef enum { DBT_BLK_BASELINE, DBT_BLK_SUPER, DBT_BLK_LOOP3 } dbt_blk_kind;
/* in dbt_block, appended: */
dbt_blk_kind kind;
dbt_block *trace;        /* baseline -> live trace anchored here, or NULL */
dbt_block *baseline;     /* trace -> baseline anchor block */
dbt_segment *segments;   /* trace only; NULL for baseline */
int n_segments;
uint64_t guest_insns;    /* trace: sum of segment insns (guest_end
                            is meaningless multi-range; keep it =
                            anchor end for legacy stats only) */
uint64_t hot_count;
int trace_state;         /* 0 none, 1 counting, 2 live, 3 rejected,
                            4 demoted */
uint64_t guard_misses;   /* dispatcher-visible guard misses */
```

Entry resolution rule: whenever the dispatcher resolves a target
PC for chaining, PIC install, icache fill, or dispatch entry, it
resolves to the live trace anchored at that PC if one exists,
else the baseline. Side exits to a mid-trace PC resolve to the
baseline block at that PC, never into the middle of a trace.
Side exit to the anchor PC resolves to the trace head.

This rule must be applied in exactly the places that today call
`dbt_lookup` / `dbt_icache_fill` / `pic_install` /
`dbt_chain_exit` with a target block, plus `dbt_run` dispatch
entry. Missing one place is a correctness-adjacent bug class:
e.g. icache pointing at baseline anchor while chains point at
trace is only a performance split, but PIC pointing at a freed
trace is use-after-free. The incoming-chain list is the safety
net: every patch to a trace (direct, PIC, side-exit) registers
on the trace's `incoming` list, and `dbt_block_free(trace)`
unchains all of them before freeing. Icache has no incoming
list; trace free must clear/refill the anchor icache entry
(section 8).

### 4.2 Segments and exits

```c
typedef struct dbt_segment {
    uint64_t guest_pc, guest_end;  /* one contiguous range */
    int first_insn;                /* index into trace dec[] */
    int n_insns;
} dbt_segment;
```

Emitter refactor: `dbt_emit_block` currently decodes one
contiguous range into `dec[64]`, applies fallthrough merging,
idiom match, cache assignment, then emits. Trace emission needs
`dbt_emit_segments(ctx, segments, n_segments, opts, res)` where:

- `dec[]` is the concatenation of segment decodes, with segment
  boundary markers. Peepholes (combine/quad/frame-pair/const
  folding) must not cross a segment boundary unless the segments
  are guest-contiguous and no guard sits between them; v1 simply
  forbids crossing, matching today's block-boundary behavior.
- A guest branch whose target is the next segment's head (or the
  anchor, closing the loop) emits as an internal host branch /
  fallthrough, not an exit. A branch to anywhere else emits a
  side exit (section 5). Conditional branches where one outcome
  continues the trace and the other leaves emit the guest branch
  to a side-exit stub, trace path fallthrough (or vice versa,
  chosen so the predicted path is fallthrough where layout
  allows).
- `DBT_MAX_EXITS=8` is too small: vm dispatch superblock has
  ~11 handler segments each with a backedge/internal exit plus
  side exits. Raise to 32 and make `exits[]` in `dbt_block`,
  `exit_info` in the emitter, and `dbt_emit_result` all use the
  same constant. Memory cost is per-block struct growth; measure
  it, it applies to every baseline block too. Alternative is a
  dynamically allocated exit array for traces only; prefer the
  constant raise for code simplicity unless block count in real
  guests makes it matter.
- Pending stubs: 512 cap stays; trace formation preflights
  estimated pending count (one per mem access worst case) and
  rejects rather than asserting in the emitter. Emitter asserts
  (`n_exits`, `n_pending`, emit buffer) must become formation
  failures on the trace path, never crashes: preflight caps in
  section 7 are sized so a formed trace cannot hit them, and a
  debug assert remains as a bug catcher.
- Cache assignment counts operand uses across all segments,
  weighted by expected segment execution frequency (loop body
  segments weight 1 per cycle; side-exit-only segments weight
  ~0). Static formation knows the cycle; recorder formation
  knows recorded counts.

### 4.3 Host layout

Trace body segments are laid out in predicted-path order so the
hot cycle is straight-line fallthrough where possible. Side-exit
stubs, fault/SMC pending stubs, guard-miss bodies, and literals
go out of line after the body, as today. Loop backedge branches
to the trace body head (past any entry prologue/guards that are
invariant across iterations, section 6.3).

## 5. Side exits and guards

Every way execution can leave a trace other than falling through
the predicted path is a side exit with precise guest state:
pinned regs live in host regs (unchanged), dirty cache slots
committed, NZCV restored to host flags (or reconstructed,
section 6.2), guest PC = side-exit target. Side-exit stubs reuse
`exit_info`/`dbt_exit` with three additions: `side_exit` flag,
expanded cache commit mask, and guard-site id for demotion
accounting.

- **Conditional deviation**: guest `b.cond/cbz/tbz` to the
  side-exit stub; stub commits dirty cache slots (snapshot mask
  at the branch), `msr nzcv,x17` if flags are saved, then patch
  word `b baseline_target` once chained, else dispatcher exit
  body (`DBT_KIND_DIRECT`, owner = trace anchor pc, exit index
  identifies the side exit). This is exactly today's merged-
  branch taken stub, generalized to non-contiguous targets.
- **Indirect guard** (predicted `br/blr/ret` target):
  budget decrement first (section 6.4), then flag-free compare
  `eor x16,src,#pred` / `cbnz x16,guard_miss`. Hit falls
  through to the predicted segment. Miss stub commits cache,
  restores NZCV, exits to dispatcher as `DBT_KIND_INDIRECT`
  with `exit_pc` = actual target, `fault_addr` = trace anchor
  pc, `trap_insn` = guard site id. Dispatcher fills icache /
  installs PIC for the baseline owner as today and resumes at
  the baseline target; it does not re-enter the trace
  mid-segment. Guard misses increment `trace->guard_misses`
  for demotion (section 8.3).
- **Dispatch switch** (vm phase 2): instead of one predicted
  target, the trace contains all handler segments and replaces
  the guest indirect branch with a host jump table indexed by
  the already-bounds-checked opcode, or a compare tree if the
  target count is small. Guest-visible state that the indirect
  branch would have produced (target reg value, e.g. vm x17)
  must still be exact at every handler fault/side exit: either
  compute it as guest code does (it is usually already computed
  by decode), or record it in the cache-slot/commit machinery
  so fault stubs materialize it. Do not silently drop a guest
  register write because the trace "knows" the target.
- **Call/return** (phase 1b/4): internal `bl` writes guest x30 =
  return PC and branches to the callee segment. The matching
  `ret` is guarded: budget decrement, compare x30 against the
  predicted return PC, hit falls through to the return segment,
  miss side-exits to the baseline ret block with x30 exact.
  Recursion unrolling is bounded by segment caps; the deepest
  `bl` side-exits (direct-chains) to the baseline callee entry,
  whose eventual `ret` PIC targets the baseline return block,
  not the trace. That is correct and still profitable if the
  entry segments merged.
- **Fault / SMC / mem-slow pending stubs**: unchanged shape,
  snapshot commit mask + NZCV restore, exact fault PC/address.
  A fault inside a trace is indistinguishable from the same
  fault in baseline code. Combined-access fault replay
  (type-2 pending) is segment-local as today.
- **Trap/system/unimplemented**: excluded by eligibility; if a
  segment nevertheless contains one (SMC changed code between
  formation decode and install — impossible single-threaded
  without an intervening dispatcher exit, but assert anyway),
  formation aborts.

## 6. State carry rules

### 6.1 Register cache slots

- Slots x11/x12 as today, assigned across the whole trace.
  Optionally two further segment-local slots in x9/x10 that are
  evictable under scratch pressure (commit + invalidate); only
  x11/x12 may be loop-carried, because eviction would break the
  backedge validity assumption. CASP is excluded by eligibility,
  which removes the x8/x9 + x10/x11 pair constraint inside
  traces, but operand scratches still need two regs; audit
  `alloc_scratch` before adding slots.
- Trace head prologue loads loop-carried slots once per trace
  entry (2 loads). Body emission then assumes those slots valid.
  Internal backedge branches to body head, past the prologue.
  Entry from dispatcher, chain, PIC, or icache all land on the
  prologue, so slot validity is never assumed across a baseline
  boundary. Side-exit/fault/budget stubs commit dirty slots;
  clean slots are not stored.
- Dirty tracking is per slot at each program point, as today.
  Commit masks in side-exit/pending stubs are snapshots at the
  branch/access point. A load dest or writeback base that is a
  cache slot becomes dirty only after the access succeeds;
  the fault stub for that access must not commit the new value,
  but must commit prior dirty slots. This is today's rule;
  trace formation must not weaken it.
- A slot whose guest reg is overwritten before any read on every
  cycle iteration (build-10 self-defer shape) needs no commit
  on the backedge and no prologue load if the first access is a
  full write; the profitability estimate should not count a
  saving that self-defer already captured.
- SP as a cache slot: allowed as today, but a trace containing
  a call/return segment must commit SP before the call segment
  if the callee segment reads SP from state, or keep SP in the
  slot consistently across both segments. V1: exclude SP from
  loop-carried slots in multi-segment traces; single-loop tier-3
  may carry SP if no call segment exists.

### 6.2 NZCV

Invariant unchanged: `host_valid || x17_valid` at every segment
boundary, side exit, and fault point.

- Internal conditional branch consumes host flags:
  `nzcv_ensure_host` before it, as today.
- Indirect guard and dispatch switch are flag-free
  (`eor/cbnz`, table load/add/br), so they neither need nor
  clobber guest flags.
- Mem-check compares clobber flags: `mrs x17,nzcv` before the
  first clobber after a flag definition, restore lazily before
  the next flag consumer. Trace win: one save can cover mem
  accesses across several segments, and no restore is needed
  before a flag redefinition (e.g. next iteration's `cmp`).
  Side-exit/fault stubs restore from x17 if saved.
- Flag reconstruction in cold stubs (recompute the last
  `cmp/subs` in the stub instead of `mrs` per iteration) is
  only sound if the flag-def operands are still live and
  unmodified at the stub point. V1 does not do this; it is a
  later micro-optimization for loops where the `mrs` is the
  remaining tax (sieve mark/scan shape), and whole-range guards
  (section 6.3) remove the fault that made the save necessary.
- Liveness: `live_after[]` computation extends across segments
  and around the loop cycle (flags live into the next iteration
  if consumed before redefinition). Precise-exit exposure means
  flags are always live at side exits/faults regardless of
  in-trace liveness.

### 6.3 Constants, range/SMC proofs, whole-range guards

- Const propagation carries across straight-line segment joins
  on the predicted path (side entries use baseline code, so
  path-specific consts are sound). At a loop backedge, const
  state at body head is the meet of entry and backedge states;
  v1 invalidates all consts at body head except regs proven
  unwritten in the cycle.
- Range/SMC proof slots carry across segment joins while
  base/index regs are unwritten, as today. At the backedge,
  offset-space proofs keyed on a written index/base are invalid
  (sieve mark/scan lesson: stride loops defeat offset proofs).
  Absolute-window proofs (address interval proven in-window,
  address expression invariant) may carry; v1 does not add
  them.
- Whole-range guards at trace head (idiom-style): prove an
  accessed range in-window and, for stores, disjoint from the
  SMC span, once per trace entry; internal iterations skip
  per-access checks for that range. Sound only if base/range
  regs are unwritten in the cycle and no trace store can hit
  code (disjointness) or modify the guarded range's base data.
  SMC span can grow only in the dispatcher; while executing in
  the trace no new blocks translate, and any trace store that
  hits the span exits via SMC before invalidation. On re-entry
  the guard re-reads the span slots. Guard failure branches to
  the baseline anchor with zero partial effects (cache slots
  not yet loaded, NZCV untouched: guards are flag-free or save
  flags first). This is the mechanism that could remove sieve
  scan bounds checks and vm table/r[] checks; it is also the
  highest exactness-risk piece and lands last within each phase,
  behind its own toggle.

### 6.4 Budget

Budget semantics are preserved exactly, not approximated:
every guest direct backedge and every guest indirect branch
inside a trace charges the budget counter once, in guest order,
before the branch/guard compare, exactly as baseline emission
does today.

- Internal conditional backedge: budget sequence
  (`cbz/sub/cbnz`) in the backedge stub or inline before the
  branch; exhaustion commits cache, restores NZCV, exits
  `DBT_TRAP_BUDGET` with `exit_pc` = branch target. In
  infinite-budget mode the sequence is one `cbz` (patch-out to
  `nop` is the separate R4 optimization, not required here).
- Indirect guard/switch: decrement before compare/switch;
  exhaustion `exit_pc` = actual target, not predicted.
- Unrolled cycles charge per iteration event, never a lump sum
  that could overshoot the precise exhaustion PC. If a future
  variant pre-charges, it must side-exit to the baseline segment
  before the event it cannot afford.
- Idiom segments remain infinite-budget only and are excluded
  from traces in v1, so no idiom/budget interaction arises.
- `set_budget_mode` must also walk traces: backedge direct
  patches inside traces, trace-entry chain patches, and icache
  anchor entries are re-pointed between trace and baseline only
  if a trace variant is infinite-only. V1 traces run in both
  modes (per-event charging), so no re-pointing is needed;
  keep it that way unless a measured win requires an
  infinite-only variant.

## 7. Code footprint caps

Fallthrough merging already showed footprint growth is the
hidden cost. Trace caps, all hard formation rejects:

| cap | value | rationale |
|---|---|---|
| segments | <= 16 | vm dispatch needs ~13; more is a recorder smell |
| guest insns | <= 192 | 3x block cap; emit/pending preflight |
| host words | <= 4096 (16 KiB) | half the 8192-word emit buffer |
| exits (side + terminal) | <= 32 | `DBT_MAX_EXITS` raise, section 4.2 |
| pending stubs | <= 384 | leave headroom under 512 |
| trace bytes live | <= min(25% code cache, 4 MiB) | baseline code must not be starved |
| duplication | trace host words <= 1.5x sum of segment baseline host words + 256 | guards/switch overhead bound |

Trace install must never trigger a full code-cache flush: if the
trace does not fit in remaining cache or the trace budget, abort
formation and keep baseline execution. Optional optimization
must not evict the working set. `translate_common` therefore
needs a no-flush allocation path for traces, distinct from the
baseline flush-and-retry path. Flush (from baseline pressure)
frees all traces with everything else and resets trace byte
accounting and hot counters.

## 8. Invalidation, demotion, interaction

### 8.1 SMC

- `pages_add` covers every segment page range; overlapping
  segment/baseline pages double-count refcounts symmetrically
  (add on install, subtract on free), which is safe.
- `dbt_invalidate_range` hit test for a trace is any segment
  range overlapping the store range, not anchor..end span.
  A store between segments must not invalidate the trace
  (correctness would survive, profitability would not).
- Freeing a trace unchains: all incoming patches (direct, PIC,
  side-exit), its own outgoing side-exit/PIC patches, and
  clears the anchor icache entry, refilling it with the baseline
  anchor if that baseline is still live. Baseline anchor's
  `trace` pointer is cleared. Hot counter resets; re-formation
  requires a new counting epoch on the new code version.
- Freeing a baseline block that a trace segment duplicates:
  the trace must also be freed (its segment code is stale).
  Segment ranges are in `page_refs`, so the same SMC store that
  frees the baseline frees the trace via range overlap; do not
  rely on a separate dependency list. Verify with a test where
  the store hits a non-anchor segment page only.
- Stores inside a trace use the same SMC span check / whole-
  range disjoint guard as baseline. An SMC exit from inside a
  trace invalidates overlapping blocks including the trace
  itself before resuming at the next guest PC in baseline code.

### 8.2 PIC and indirect cache

- PIC install target resolution prefers a live trace at the
  target PC (section 4.1). PIC incoming registration is on the
  trace block, so trace invalidation unpatches the PIC slot and
  retains `pic_target_pc` for rearm to baseline/trace on the
  next miss, exactly as SMC unpatch does today.
- A trace whose terminal is `ret/blr` emits the existing
  bimorphic PIC at that terminal; PIC state lives on the trace
  block. Multiple indirect terminals in one trace (dispatch
  switch excluded) need a PIC array keyed by site; v1 allows at
  most one PIC terminal per trace.
- Icache fill for the anchor PC points at the trace head.
  Icache fills for mid-trace PCs point at their baseline blocks.
  Colliding entries evict each other as today; dispatcher refill
  on miss re-resolves trace-vs-baseline at fill time.

### 8.3 Demotion

Guard misses are dispatcher-visible; trace entries and chained
side exits are not. Demotion policy therefore uses miss counts
only, with conservative thresholds:

- If `guard_misses >= 1024` for a single-prediction trace,
  demote: unchain all incoming patches to the trace, refill
  anchor icache with baseline, mark anchor REJECTED (no
  re-formation until SMC/flush). The trace block stays allocated
  but unreachable until flush/SMC frees it; trace byte
  accounting keeps charging it, which bounds demotion waste.
- Dispatch-switch traces have no guard miss path except
  out-of-range opcode (guest halt path); they demote only on
  SMC/flush.
- Conditional side exits are expected loop exits, not demotion
  evidence. Do not demote on side-exit counts without an entry
  count denominator; that way lies the qsort PIC demote bug
  (hits invisible, misses counted, policy destroys the win).

### 8.4 Idioms

Idiom blocks are never trace anchors or segments in v1. A hot
loop that idiom-matches at tier-2 stays an idiom; trace
formation must check idiom status before counting epoch starts,
so memcpy/matmul/crc/sieve-zero loops pay no counting tax.
Future: a trace may side-exit into an idiom block as a baseline
target, which already works via normal chaining.

## 9. Incremental implementation plan

Each phase ships behind its own toggle, with counters, and is
device A/B'd against the then-current baseline before the next
phase starts. Toggles: appended `dbt_config.trace_flags` bitmask
(zero = default phases enabled; `DBT_TRACE_OFF` bit disables all
for A/B; per-phase bits disable individually). Stats appended to
`dbt_stats`: `trace_candidates, trace_formed, trace_rejected,
trace_guard_misses, trace_demotions, trace_invalidations,
trace_bytes_live, trace_formation_ns, trace_recording_exits`.
Hits and chained side exits are not counted in speed builds
(profiling-build only, per `bench/PROFILING.md` honesty rule).

### Phase 0: hotness counting only

Counting stub + `DBT_KIND_HOT` + eligibility pre-check +
counters. On threshold, mark REJECTED and chain as today (no
trace yet). Measure: cold/warm delta on all benches (epoch tax),
short-loop guest regression, translation time. Gate: no bench
median regresses beyond noise; fib_iter/crc32 watch items.
This phase de-risks the trigger before any trace code exists.

### Phase 1a: tier-3 loop-carried cache (single segment)

Anchor = merged loop block, backedge to own head, read-before-
write dirty slot(s) exist (else self-defer already won).
Prologue loads slots, body assumes valid, backedge internal,
side/fault/budget stubs commit. Targets coremark insert inner,
sieve scan+increment (anchor = increment merged block).
Toggle `DBT_TRACE_LOOP3`. Tests: full-state differential with
forced fault/SMC/budget/side-exit at every body position class;
cache slot aliasing matrix; NZCV live across backedge.

### Phase 1b: static taken-successor superblock

CFG walk from hot anchor following: conditional taken successor
(side exit = fallthrough), unconditional `b` successor,
fallthrough successor (already merged, but now non-contiguous
allowed), stop at indirect/trap/idiom/cap/anchor closure.
Targets fib_rec entry->internal->loop-call, qsort partition
shapes. Toggle `DBT_TRACE_SUPER`. Tests: side exit at every
segment boundary, SMC per segment, call/return guard if `bl`
segment included (else stop trace at `bl` terminal).

### Phase 2: dispatch superblock (vm shape)

Recognize anchor -> decode segment -> indirect branch where
targets are a bounded set (<= 16) of eligible handler segments
each ending in a direct branch back to anchor (or fallthrough
to anchor). Target set discovery: static jump-table decode is
bench-specific and fragile; prefer recording epoch (section 9.4)
limited to this shape, or icache/PIC target history if available.
Emit host jump table or compare tree; guest target-reg writes
preserved (section 5). Toggle `DBT_TRACE_DISPATCH`. Tests: every
opcode, out-of-range opcode, handler fault/SMC/budget mid-trace,
target-reg exactness on fault, distribution shift (handlers not
in recorded set side-exit correctly).

### Phase 3: whole-range guards inside traces

Add section 6.3 guards behind `DBT_TRACE_RANGE_GUARD`, one
bench shape at a time (sieve scan range, vm table/r[] ranges).
Differential matrix: range straddling window end, overlapping
code span, base reg written in cycle (must reject), guard fail
partial-effect check (full state + memory compare).

### Phase 4: general recorder (only if profile demands)

Recording epoch from a hot anchor: unchain exits / demote
indirect sites of blocks as encountered (reversible demotion
state required for PIC/icache sites), dispatcher records block
sequence until anchor repeats K times or caps hit, choose modal
cycle if share >= 60%, else abort or dispatch-switch form.
Abort on trap/SMC/budget-exhaustion/fault during recording;
restore chaining lazily. Infinite-budget runs only for
recording; formed trace then runs both modes per section 6.4.
Toggle `DBT_TRACE_RECORD`. This phase is explicitly optional.

## 10. Expected gains per bench (estimates)

Dynamic volumes: vm 62M dispatches (2M iters x 31 ops),
coremark insert inner 39.1M steps, sieve scan+increment 24M
iterations (mark 53.4M is a single-block loop; trace does not
help it, strided-store idiom is the separate lever), fib_rec
64.6M calls, qsort ~20M partition element visits (est.),
fib_iter 100M iterations (already direct-chained merged loop).

| bench | build 9 | trace shape | host insns saved/event (est.) | total saved | device est. |
|---|---|---|---|---|---|
| vm | 2.02x, 195.29 ms | dispatch superblock | 8-13 / op (icache+budget 9 -> switch ~4, cache commits/loads 3-6, NZCV 1-2, minus guard/switch) | 496-806M | -5..-12% ms -> ~1.78-1.92x |
| coremark | 1.62x, 183.31 ms | tier-3 loop carry | 4-6 / step (cache commit/load, NZCV) | 156-234M | -3..-8% ms |
| sieve | 1.66x, 68.30 ms | tier-3 scan+incr carry (+range guard later) | 4-6 / iter (x18 commit/load 2, NZCV 2, hop/proof 0-2) | 96-144M | -4..-9% ms |
| fib_rec | 1.85x, 108.02 ms | taken-successor superblock | 2-4 / call (branch hop, cache commit/reload, NZCV) | 129-258M | -3..-7% ms |
| qsort | 1.32x, 94.41 ms | superblock / loop carry | 2-3 / visit | 41-61M | -1..-4% ms |
| fib_iter | 0.97x | none (self-defer/direct already) | 0 | 0 | 0; must not regress |
| memcpy | 0.82x | none (idiom) | 0 | 0 | 0 |
| matmul | 0.39x | none (idiom) | 0 | 0 | 0 |
| crc32 | 1.26x | none (idiom) | 0 | 0 | 0 |

Geomean-8 scenario if vm/sieve/fib_rec/qsort land mid-range
(-8/-6/-5/-2%): factor ~0.973, **1.1574x -> ~1.13x**. High end
(-12/-9/-7/-4%): ~1.11x. Low end (-5/-4/-3/-1%): ~1.14x.
Coremark is outside geomean-8; its gain shows in all-9 only.
These are falsifiable estimates, not claims; phase 0/1 device
results should be used to recalibrate before phase 2.

Honest comparison: the same engineering time spent on R3 proof
widening, R4 budget patch-out, R6 extra pin, or the sieve
strided-store idiom (`docs/build8-sieve-fib-analysis.md` 7.2,
-427M insns on sieve alone) may beat traces per unit risk.
Traces are the general mechanism; idioms/pins are point wins.
Sequence point wins first if they are still open when this is
picked up.

## 11. Risks

1. **Counting-epoch regression on short loops.** Every eligible
   tier-2 loop pays stub tax for 8192 iterations and short loops
   never direct-chain. Phase 0 exists to measure exactly this;
   kill criteria below.
2. **Side-exit state exactness.** Cache commit mask, NZCV
   restore, guest target-reg writes, budget PC: each is a
   precise-state bug class. Mitigation: single commit helper
   used by every stub emitter, full-state differential tests
   with forced exits at every position class, not checksum-only.
3. **SMC multi-range invalidation.** Missing a segment range or
   an incoming patch class (direct/PIC/icache/side-exit) leaves
   stale code reachable. Mitigation: segment ranges in
   `page_refs`, incoming-list registration for every patch,
   tests storing into each segment page.
4. **Footprint / icache pressure.** Duplicated segments evict
   baseline code from host icache; fallthrough merging already
   doubled some benches' cache_used. Caps in section 7 plus
   cold-time measurement per phase.
5. **Formation cost on cold code.** Hot threshold + profitability
   gate bound it; translation_ms in results must not regress
   materially.
6. **Policy bugs from invisible hits.** Demotion/rejection based
   on miss counts alone destroyed the qsort PIC win once;
   section 8.3 thresholds are deliberately conservative.
7. **Emitter complexity.** Segment-aware decode/peephole/cache/
   proof/NZCV state is the largest single change to
   `dbt_emit.c` since fallthrough merging. Keep baseline emission
   path untouched; trace emission is a separate entry sharing
   per-insn emission, so a trace bug cannot regress baseline
   codegen when toggled off.
8. **Budget precision.** Per-event charging is non-negotiable;
   any lump-sum shortcut breaks exhaustion PC exactness and
   embedder resume semantics.

Kill criteria: phase 0 epoch tax regresses any bench median
>1% or cold time materially; phase 1a device gain <2% on both
coremark and sieve; phase 2 vm gain <4%. Any kill stops the
trace program and returns effort to point optimizations, with
counters/toggles removed or left dormant behind `DBT_TRACE_OFF`.

## 12. Rejected alternatives

- **Trace everything / JIT-style method traces**: duplication
  and invalidation cost dwarf the remaining boundary tax;
  chaining + merging already captured the easy wins.
- **RAS for ret**: rejected repeatedly; PIC owns ret.
- **Per-hit counters in speed build**: taxes the path being
  optimized; counting epoch + dispatcher-visible misses only.
- **Infinite-budget-only traces**: simpler, but mode-switch
  re-pointing of chains/PIC/icache adds a bug class; per-event
  charging costs one `cbz` in infinite mode and keeps one code
  version. Revisit only if R4 budget patch-out lands first.
- **System-mode traces v1**: section 3.2; separate design if
  ever.
- **Replacing baseline blocks with traces** (no retained
  baseline): side exits, guard failure, finite-budget entry,
  and SMC retranslation all need baseline code; retention is
  the exactness argument, duplication is its price.
