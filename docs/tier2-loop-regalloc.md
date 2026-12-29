# Tier-2 loop regalloc: split-entry loop versions with pin remapping

2026-12-23. Design + prototype analysis only. Read-only on `src/`
(build-16 lane owns edits); no IPA. Baseline: build 15 device
(geomean-8 1.1329x thermal session, realistic 1.7023x; build 14
frozen 1.1269x / 2.1795x pre-FP-pinning). All savings are
**estimates from static/dynamic host-insn accounting**, to be
falsified by device A/B per the measurement contract. Host-insn
savings do not convert 1:1 to time (check/state insns overlap
native latency; see `docs/build8-vm-coremark-analysis.md`).

## 0. Verdict

The remaining scalar tax is register residency, not branch
prediction. Pin map is fixed: guest x0-x13 + x29/x30 in host regs,
guest x14-x28 + SP in `dbt_state`, top-2 unpinned per block cached
in host x11/x12 (`cache_guest[2]`, build 8), slots committed at
every terminal/trap and in every fault/SMC/slow pending stub, so
slots are empty at block boundaries and direct chaining is
unaffected. Compiled hot loops keep their working set in
callee-saved x19-x28 — exactly the unpinned set. Measured
(build-15 analysis): sha256 round 35 guest -> 91 host insns, 47
state accesses; schedule 18 -> 57; json char loop 14 -> 31,
parse_value entry 8 -> 51. Build 16 wins 4+3 (alias forwarding,
proof lookahead) shave the edges; they do not change residency.

Two-step plan, in order:

1. **P0 loop-carried cache (split entry, 2 slots):** tier-2 loop
   version of a self-looping merged block whose backedge enters at
   a *loop entry* that skips cache commit/reload; normal entry
   (all other arrivals) loads slots from state. Side exits, traps,
   faults, budget, SMC canonicalize exactly as today. Low risk,
   captures commit+reload per iteration (<=4 host insns/iter) and
   builds the split-entry machinery P1 needs.
2. **P1 pin remapping (the real win):** in the loop version only,
   reassign host pin regs whose guest reg is unused in the loop
   body to hot unpinned guest regs (x14-x28). Entry shuffle spills
   displaced pinned guest regs to state and loads remapped regs;
   every non-backedge exit reverses it. Sha round prototype
   (section 2): 9 of 11 hot unpinned regs remapped + 2 cache slots
   = state accesses in the round loop ~47 -> ~0, host 91 -> an
   estimated 48-55/round. This is the ranked win 1 from the
   build-15 sha/json analysis (sha approx -35% host insns est.).

Do not widen the cache to x9-x12 (kills the scratch pool,
`alloc_scratch` pressure evictions return) and do not park GP
values in v8-v15 (fmov per use, trampoline contract change).
Remapping reuses regs the loop provably does not need.

## 1. What exists (do not re-design)

- **Tier-2 trigger**: a backedge exit being chained proves a hot
  loop head; dispatcher frees and retranslates the target once at
  `opt_level=2` (quad combining, NEON idioms, leaf template) in
  `dbt_run` (`src/dbt_runtime.c` ~line 950). SMC invalidation
  drops it to baseline. No execution counter; first backedge
  chain is the only hotness signal. P0/P1 hang off this same
  retranslation: the loop version *is* the tier-2 block, with two
  entries. No new trigger, no counting epoch (that was for
  multi-segment traces, `docs/superblock-design.md` section 3;
  single-range loop versions duplicate one block, same as tier-2
  today).
- **Fallthrough merging** (build 8): up to 4 merges / 64 guest
  insns, taken path exits via stub with cache commit there. The
  loop body for regalloc purposes is the final merged `dec[]`
  array; merged conditional branches are internal, their taken
  exits are side exits.
- **Cache commit discipline**: `cache_commit_dirty` before
  terminals; pending stubs snapshot `cache_dirty_mask` at
  `add_pending` time; exit stubs snapshot at `add_exit` time.
  State is coherent at every observable exit. P0/P1 extend the
  snapshot from a 2-bit mask to a canonicalization sequence
  (section 4); the invariant does not change.
- **Self-deferral** (build 10, `self_defer_mask`): commit skipped
  when the slot is overwritten before any read/trap on re-entry.
  P0 generalizes this from write-before-read slots to all slots
  on the backedge path only. Keep self-deferral for non-loop
  tier-1 blocks; in a loop version it is subsumed.
- **Chaining**: body branch or stub word patched to target
  `host_code`; incoming list per target; backedge direct patch
  only in infinite-budget mode, finite budget routes through the
  stub budget check; `set_budget_mode` re-patches chained
  backedges. Split entry adds one wrinkle: a backedge chain must
  patch to the *loop entry*, every other chain/icache/PIC fill to
  the *normal entry* (section 3.3).
- **NZCV**: host NZCV is guest NZCV at block boundaries,
  `host_valid || x17_valid` inside. All shuffle/canonicalize
  sequences are flag-free (ldr/str/mov), so NZCV handling is
  untouched. This is a hard requirement, not a nicety: the
  backedge branch itself may be flag-consuming (b.ne round loop).
- **SMC**: per-4K-page refcounts, code-span check in translated
  stores, `dbt_invalidate_range` frees overlapping blocks
  (unchain incoming/outgoing/PIC, clear icache). Loop version
  covers the same guest range as the tier-2 block it replaces,
  so page tracking is unchanged (section 5).

## 2. Prototype analysis: sha256 round loop

Guest `sha_update` round loop `0x7d4-0x85c` (35 guest insns,
64 iterations per block, from
`bench/build/realistic/guest/sha256.elf`; note IPA guest blobs are
pinned to the swift-toolchain clang and verified byte-identical
across builds 13-15, local gate blobs may differ in detail —
re-verify register assignment against the IPA blob before
implementing, the shape is what matters):

Operand mentions in the loop body:

| guest reg | mentions | residency today |
|---|---|---|
| x24, x22 | 13, 13 | cache slots (top-2) |
| x25, x23 | 8, 8 | state ldr/str per operand |
| x18 | 5 | state |
| x28, x27, x26, x19 | 4 each | state |
| x21, x20 | 3 each | state |
| x7, x6, x5 | 6, 6, 4 | pinned (host x1, x0, x28) |
| x9, x10 | 1, 1 | pinned (host x3, x4), load bases |

Unpinned mentions: 69. Cache covers x24+x22 (26). Remaining 43
mentions are state accesses, matching the measured 47 state
accesses (43 + commit/reload at the backedge + entry). Host
91/round = 35 guest-shaped + ~43 state + ~13 checks/branch/misc.

Pinned guest regs **unused in the loop body**: x0, x1, x2, x3, x4,
x8, x11, x12, x13 (9 regs; x0/x1/x2 are live-through for the
outer update loop, the rest dead or live-through — either way
spill-to-state at entry, reload at exit is correct). x29/x30 are
never displaced (frame/return, trampoline contract), SP never
remapped in P1.

Remap assignment (hottest unpinned -> displaced host pins):
x25, x23, x18, x28, x27, x26, x19 (7 regs, 33 mentions) plus
optionally x21, x20 (6 mentions) = 9 remaps, cache slots keep
x24/x22 or take x21/x20 if remap count is capped at 7 for shuffle
cost. Either way state accesses in the loop body go to ~0.

Estimated round cost: 91 - 43 (state) - ~2 (backedge
commit/reload, P0) = **~46-55 host/round** allowing for imperfect
overlap and the two K/W loads' checks remaining. Entry+exit
shuffle: 9 spills + 9 loads in, 9 commits + 9 reloads out = 36
host insns per loop *entry*, amortized over 64 rounds =
0.56/round. Negligible. Even a 8-iteration loop amortizes a
4-remap shuffle (16 insns) at 2/iter against ~20 saved/iter.

Json: char loop 14 -> 31 host, parse_value entry 8 -> 51. Json
loops are shorter and branchier (merged blocks with several side
exits); expect P0+P1 to win less there (build-15 estimate json
-5-8% host insns for tier-2 regalloc). The eligibility rules
(section 3.1) must not force remapping where shuffle + side-exit
canonicalization costs exceed the residency win; the profitability
gate (section 3.4) decides per block, statically.

Sieve/coremark/vm also have callee-saved-heavy loops; they get
whatever falls out of the same mechanism. No per-bench tuning.

## 3. Design

### 3.1 Eligibility (tier-2 retranslation, EL0 only)

A block gets a loop version iff all of:

- EL0, not wrap-mask mode (same gate as idioms/leaf), not sys
  (sys has no cache today; EL1 PIC is the sys lever, separate).
- The merged block contains a backedge exit targeting its own
  head (`target == block_pc`), i.e. it is the loop body, not
  merely a loop head whose body is elsewhere. Multi-block loops
  (head != body) are out of scope for P0/P1; they need the
  superblock representation.
- No indirect terminal (br/blr/ret), no BL, no trap/system/
  unimplemented insn, no CASP/exclusive/LSE (hard-coded scratch
  pairs + monitor semantics), no idiom/leaf match (templates own
  their regs; they already won). MRS/MSR of NZCV/FPCR/FPSR/TPIDR
  allowed only if P1 shuffle cannot disturb them — simplest:
  exclude blocks containing them in v1, revisit with data.
- At least one unpinned guest reg with >=4 mentions that is not
  cache-resident (P1), or at least one dirty cache slot on the
  backedge (P0). Otherwise tier-2 as today.
- Guest range unchanged; `dep_end` (leaf) n/a since leaf excluded.

Ineligible blocks retranslate exactly as today. Eligibility is
purely static (dec[] scan), decided at tier-2 retranslation.

### 3.2 Register assignment

Compute per-guest-reg mention counts over the merged dec[] (reuse
the cache voting scan, extended to all regs and distinguishing
read/write). Then:

- **Displaceable pins**: guest x0-x13 (never x29/x30) with zero
  mentions in the body. Zero mentions is the v1 rule — no liveness
  analysis across side exits needed, because a reg the body never
  touches has one value throughout: spill at entry, reload at
  every exit, done. (A reg mentioned only on a cold merged path
  still counts as mentioned; refining that is a later profile
  question, not v1.)
- **Remap candidates**: unpinned x14-x28 (not SP in v1) ranked by
  mentions, excluding the 2 cache-slot regs. Cap remaps at
  `DBT_LOOP_REMAP_MAX` (start 8; shuffle code size and exit-stub
  size grow linearly, cap is an ablation knob).
- **Cache slots**: top-2 unpinned not remapped, as today, now
  loop-carried via split entry. If remaps cover all hot regs,
  slots may take the next two or stay unassigned.
- Assignment is recorded in the block (`loop_map[]`: guest reg ->
  host reg for remapped, displaced guest reg per host pin) for
  the dispatcher, invalidation, and stats. Emitter gets a
  per-block `pin_override[31]` consulted by `pin_host` callers
  via a new `host_of(e, g)`; every existing `pin_host(g)` call
  site in the loop-version emission path must go through it.
  This is the main implementation hazard: a missed call site
  silently reads the displaced pin. Mitigation: make `pin_host`
  take `emit*` (or rename the raw table `pin_host_canonical` and
  grep-audit), plus unit checks that emit a loop version and
  scan for canonical host regs of displaced guests.

W-register semantics need no special casing: a remapped reg lives
in a full host X reg, W writes zero-extend exactly as in a pin,
state commit stores 64 bits. Same for cache slots today.

### 3.3 Split entry and chaining

Block layout:

```
host_code:        ; normal entry (dispatcher, icache, PIC,
                  ; non-backedge chains land here)
  entry shuffle   ; spill displaced pins -> state,
                  ; load remapped regs + cache slots <- state
loop_entry:       ; backedge chains land here
  body            ; remapped residency, slots live
  backedge branch -> loop_entry (patched) / budget stub
  side-exit stubs ; canonicalize, then exit body / chain stub
  pending stubs   ; canonicalize, then fault/SMC/slow body
```

- `dbt_block` gains `loop_entry` (uint8_t*, NULL if none) and the
  remap table. `host_code` remains the normal entry everywhere
  existing code uses it.
- `dbt_chain_exit` patches to `loop_entry` iff the exit is a
  backedge **and** owner block == target block **and** target has
  a loop version; otherwise `host_code`. The owner==target check
  is load-bearing: a backedge from a *different* block to this
  head arrives with canonical residency and must take the normal
  entry (shuffle), or remapped regs hold garbage. Same for
  icache fills and PIC installs: always normal entry. Indirect
  branches cannot target a loop entry (no guest PC names it), so
  icache/PIC correctness is automatic if fills use `host_code`.
- Finite budget: backedge routes through the budget stub as
  today; stub's patch word targets `loop_entry` when chained,
  budget-exhaustion path canonicalizes before the BUDGET exit
  (precise target PC = head, state coherent). `set_budget_mode`
  re-patching must preserve the loop-entry target — it re-patches
  from the exit record, so the record needs the resolved target
  pointer or a flag; audit that path specifically.
- Direct body-branch patching (patch_kind 1-4): the backedge
  branch word patches straight to `loop_entry` in infinite mode,
  same range check as today (loop_entry is inside the same block,
  range is strictly easier than a foreign block).
- Fallthrough into the head from the preceding guest insn is a
  different block's exit: normal entry. Correct by the
  owner==target rule.

### 3.4 Profitability gate

Static estimate per candidate block:

```
saved_per_iter  = state accesses eliminated (mentions of remapped
                  + cache regs that today load/store, minus those
                  already forwarded by alias/extract tables)
                  + backedge commit/reload eliminated (P0)
cost_per_entry  = 2*(remaps + displaced) shuffle insns
                  + side_exit_canonicalize * expected side exits
```

Without a trip-count profile, require `saved_per_iter >= 8` and
`remaps <= saved_per_iter` (shuffle amortizes within ~2
iterations even at the cap). Sha round: saved ~45, remaps 9 —
passes trivially. A 35-insn loop saving 8/iter with 8 remaps is
the marginal case; device A/B on json/graph decides whether the
threshold moves. Record accept/reject + estimates in stats for
the ablation readout. Rejected heads mark `loop_state=REJECTED`
so retranslation does not re-decide on every SMC cycle.

## 4. Canonicalization: exits, traps, faults (exactness)

Invariant: **state + canonical pins are coherent at every
observable exit** — dispatcher return, trap, fault, SMC exit,
mem-slow interp step, budget exit, helper call. Inside the loop
version, remapped regs are authoritative and their state slots
are stale; displaced pins' state slots are authoritative (spilled
at entry) and their host regs hold remapped values.

Every non-backedge exit path from the loop body therefore runs,
flag-free, before the existing exit/pending body:

```
for each remapped guest g in host h:  str h, [x19, OFF_X(g)]
for each displaced guest d in host h: ldr h, [x19, OFF_X(d)]
cache_commit_dirty (slots, as today)
```

Order matters only where a host reg is both (it is not: remapped
host regs are exactly the displaced pins' host regs, so store
remapped first, then load displaced into the same regs). No
stp-to-state pairing (build-10 fib_rec +53% lesson: stp followed
by loads of the same slots; canonicalize is precisely
store-then-load of state slots — plain str/ldr only, and note the
reloads are of *different* slots than the stores, but do not
re-litigate pairing here).

Why this is not optional, the sharp edge: the exit trampoline
spills canonical pins to state. If a trap/fault stub skipped
canonicalization, the trampoline would write remapped values
over displaced guests' state slots (x0-x13 corruption) and the
remapped guests' state slots would stay stale. Both directions
corrupt. Every stub type must canonicalize:

- **Pending stubs** (bounds fault, SMC, mem-slow): snapshot at
  `add_pending` time becomes "canonicalize" instead of a dirty
  mask. Mem-slow is the subtle one: dispatcher interpreter-steps
  one insn from state, so state must be fully coherent including
  remapped regs — canonicalize covers it. SMC exit: store has
  already happened (or not, per existing semantics); register
  state must be as of the guest insn boundary — canonicalize
  stores remapped regs whose writes are already architecturally
  done at that point in emission order, same argument as cache
  commit today. Audit each pending type's snapshot point against
  emission order, as was done for the dirty mask.
- **Trap stubs**: excluded by eligibility (no trap insns in
  body), but merged-path terminals and the fallthrough exit
  still canonicalize.
- **Side exits** (merged taken branches, loop exit condition):
  canonicalize in the stub, then chain/dispatch as today. The
  loop-exit stub is hot-path-adjacent (once per loop exit, not
  per iteration) — cost is the shuffle-out, already counted.
- **Budget exit**: canonicalize, precise PC = backedge target.
- **Indirect/call**: excluded by eligibility.

Scratch alias / extract / addr tables: values in x9/x10/x13 are
not residency; they die at terminals as today and must not be
assumed live across the backedge. Emitter state at loop_entry
emission must start with empty live tables (the body is emitted
once; the backedge is a branch to already-emitted code, so this
is automatic if tables are cleared at block start as today — but
any table entry the emitter believes live at the *end* of the
body must not be relied on at the *start*; since emission is
linear and the start was emitted first, no such reliance can be
expressed. The one real hazard is the opposite: a value the
emitter forwards within the body from a scratch that a later
insn in the same iteration clobbers — existing table discipline,
unchanged.)

Proof tables (bounds/SMC ranges): proofs are per-emission-path
facts about guest regs; across the backedge a proof about a
remapped/cache reg's *value* is not valid next iteration unless
the reg is loop-invariant, which v1 does not prove. Proofs must
not carry across the backedge — again automatic in linear
emission (proof recorded late in body cannot be used early), but
the entry shuffle must not be treated as establishing any proof.
Loop-carried mem proofs are the separate ranked win 2; do not
smuggle them in here.

## 5. Invalidation / SMC / flush

- Loop version is the same `dbt_block`, same guest range
  `[guest_pc, guest_end)`, same page refcounts. SMC store hitting
  the range exits via pending stub (canonicalized), dispatcher
  invalidates the block: unchain incoming (including the
  self-backedge chain to loop_entry — it is in the incoming list
  like any chain, verify the self-loop exit is registered there
  and unpatch restores the stub word), unchain outgoing/PIC,
  clear icache entry (normal entry), free. Retranslation starts
  at tier-1, re-earns tier-2 + loop version on next backedge.
  No new invalidation surface beyond the self-chain registration
  audit.
- Code-cache flush / generation bump: unchanged; loop_entry is
  inside the block allocation, dies with it.
- Cross-vCPU invalidation queue (sys): n/a, EL0 only.
- A store from *another* block into this loop's range while the
  loop is running chained: SMC check in that store exits and
  invalidates before the next iteration executes modified code —
  same argument as any chained block today. Remapped residency
  does not weaken it: canonicalization happens in the SMC
  pending stub of the *storing* block; if the storing block is
  this loop itself, its stub canonicalizes (section 4). If the
  store is in a different block, this loop is not executing.
- Self-modifying loop that stores into its own body and expects
  the new insn next iteration: SMC exit + invalidate +
  retranslate, precise. Covered by the SMC differential test in
  section 7.

## 6. Implementation sketch (for the implementing lane)

1. `dbt_internal.h`: `dbt_block.loop_entry`, `loop_map` (remap
   pairs + displaced list, or packed arrays + counts),
   `loop_state` (none/active/rejected). `dbt_emit_result` gains
   loop_entry word offset + map for the runtime to install.
2. `dbt_emit.c`: eligibility + assignment scan after fallthrough
   merging (needs final dec[]), before cache assignment (cache
   picks from non-remapped). `host_of(e,g)` override; audit all
   `pin_host` call sites. Entry shuffle emission at block start,
   `loop_entry` label after it. Canonicalize sequence generator
   used by exit stubs, pending stubs, budget stub. Backedge exit
   records `to_loop_entry` when owner==target shape holds.
   Ablation flags `DBT_LOOP_CARRY` (P0) / `DBT_LOOP_REMAP` (P1),
   default on when landed, flags-off reproduces tier-2 today
   byte-for-byte (assert in unit test, as win3 did).
3. `dbt_runtime.c`: chain patch target resolution (loop_entry
   rule), `set_budget_mode` audit, stats (`loop_versions`,
   `loop_remaps`, `loop_rejected`, shuffle insns emitted).
   Icache/PIC fills unchanged (normal entry) — add a comment +
   unit check so nobody "optimizes" them to loop_entry.
4. Stats/profile: static spill_ld/st should drop on sha/json;
   metrics readout is the first falsification gate before device.

Code size: body emitted once (no duplication), + shuffle in/out
per exit stub. Exit stubs grow by ~2*remaps words each; with
<=8 exits + pending stubs, worst case a few hundred words on
remap-heavy blocks. Emit buffer 8192 words — assert headroom in
unit test with a synthetic max-remap block; if tight, share one
canonicalize tail per block (stubs branch to it with exit kind/pc
in literals) instead of inlining per stub. Shared tail is
probably right from the start: canonicalize once, then per-exit
body. It costs one branch on cold exits only.

## 7. Ablation + validation plan

Flags: `DBT_LOOP_CARRY`, `DBT_LOOP_REMAP` (and
`DBT_LOOP_REMAP_MAX` as a compile-time knob). Ablate in order,
each step gated before the next:

1. **P0 only** (carry, no remap): metrics host_emitted/spill
   deltas on sha/json/sieve/coremark/vm; expect small static
   drops (backedge commit/reload sites), device geomean-8 +
   realistic A/B vs build-16 baseline. Falsifier: any bench
   regresses beyond session noise -> investigate before P1.
2. **P1 remap** on top: metrics sha spill_ld/st collapse is the
   headline static check (round-loop state accesses ~47 -> ~0
   should show as a large static drop; if it does not, the
   assignment or host_of audit is wrong, stop). Device: sha256
   and json medians vs build-16, realistic geomean, geomean-8
   must not regress (fib/vm/sieve loops also remap — watch
   fib_rec, whose loop is call-shaped and should be ineligible;
   if it changes at all, eligibility is leaking).
3. **Remap cap sweep** (4/8/12) on metrics + one device run at
   the chosen cap. Cap is not a tuning free-for-all: pick by
   shuffle-vs-saved accounting, confirm once on device.

Correctness gates (all must pass at each step, shipped tree):
unit (new: eligibility accept/reject shapes, host_of audit scan,
flags-off byte-identical tier-2, max-remap emit headroom),
smoke, harness 72/72 + fuzz 1000/1000, idiom 210/210, leaf
13/13, app-sequence full, kernels 15/15, ingest tests. Plus new
differential cases aimed at the sharp edges:

- Loop with displaced live-through regs (x0-x2 pattern) read
  after loop exit; remapped regs read after exit; both across
  side exit, fallthrough exit, and budget exhaustion mid-loop
  (finite budget, exact PC + full state vs interpreter).
- Faulting load/store inside loop (bounds fault + mem-slow
  last-64B path) with dirty remapped regs: state at trap ==
  interpreter state at same insn.
- SMC store into own loop body from inside the loop; SMC from
  another block while loop chained; re-entry after invalidation
  re-earns loop version and produces identical results.
- Entry from non-backedge chain, icache (indirect branch to
  head), PIC ret to head, dispatcher entry: all take normal
  entry, results identical to tier-1.
- Nested loops: inner loop version inside outer block that is
  itself a loop version candidate (inner head is a different
  block; outer body contains a branch to inner head = side exit
  canonicalize, re-entry via normal entry). State coherence
  across the nest boundary is the test.
- W-write to remapped reg then X-read after exit (zero-extension
  through canonicalize).
- Zero-iteration loop (entry shuffle then immediate side exit)
  and one-iteration loop: correctness, and shuffle cost counted
  in profitability data.

Device protocol unchanged: cool + unplugged, n=5 interleaved,
ingest verbatim, freeze only on a clean session beating the
frozen baseline with no unexplained regressions. Watch sha256
vs build-16 median first, json second, realistic geomean third,
geomean-8 as regression guard.

## 8. Risks

| risk | severity | mitigation |
|---|---|---|
| Missed `pin_host` call site reads displaced pin | high, silent corruption | host_of funnel + grep audit + emit-scan unit check + differential suite |
| Stub path skips canonicalize (trampoline overwrites state) | high, silent corruption | single canonicalize tail, all stub types route through it; fault/budget/SMC differential cases |
| Backedge chain from foreign block patched to loop_entry | high | owner==target rule in chain resolution + unit check; icache/PIC always normal entry |
| `set_budget_mode` re-patch loses loop_entry target | medium | audit + finite-budget differential case |
| Profitability misjudge: short loops pay shuffle, lose time | medium | static gate (saved>=8, remaps<=saved), cap sweep, json/graph device check |
| Exit-stub code growth / emit buffer pressure | low | shared canonicalize tail, headroom assert |
| Store-to-load forwarding in canonicalize (build-10 lesson) | low | plain str/ldr, no stp-to-state; canonicalize is per-loop-exit, not per-iteration |
| Eligibility leak into call/indirect shapes (fib_rec) | medium | hard exclusions + fib_rec unchanged as canary |
| IPA guest blob reg assignment differs from local elf | low | re-verify assignment on IPA blob; mechanism is assignment-agnostic |

## 9. Out of scope / later

- Multi-block loops and taken-successor superblocks
  (`docs/superblock-design.md` phases 1-3): P0/P1 machinery
  (split entry, canonicalize tail, remap table) is the
  representation those need; build it here first on the
  single-range case.
- Loop-carried bounds/SMC proofs (ranked win 2): separate
  design, entry-guard based; do not combine with P1 in one
  build or ablation attribution dies.
- SP remapping, x29/x30 displacement, sys-mode regalloc,
  profile-guided assignment (mention counts are static; a
  hotness-weighted assignment needs counters we do not have).
- Trace recording: still deferred, same reasoning as
  superblock-design section 0.
