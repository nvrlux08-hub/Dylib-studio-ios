# LazyDBT build 10 scalar round 2: vm / fib_rec / coremark analysis

Read-only analysis, no `src/` edits, no IPA. Baseline device build 9
(iPhone 13 Pro Max / iOS 27.2.1, n=5 medians, `bench/HISTORY.md`):
vm 195.29 ms / 2.02x (worst), fib_rec 108.02 / 1.85x, coremark
183.31 / 1.62x (+22.5% vs build 8's 149.65, tight reps), fib_iter
54.93 / 0.97x (+10.5% vs build 7's 49.73). Prior analysis:
`docs/build8-vm-coremark-analysis.md` (R1-R8),
`docs/build8-sieve-fib-analysis.md`, `docs/build8-scalar.md`,
`docs/build9-fib-fix.md`.

Method: translated-code dumps from the `docs/opt-dumps/dump_cache.c`
harness built against the build-9 tree and run under
qemu-aarch64-static. Dump stats match the build-9 device profile
exactly for every bench (host_emitted vm 3828, fib_rec 1150,
coremark 10326, fib_iter 488, qsort 8052, sieve 1900), so the
generated code below is the code the device ran. Merged-backedge
commit sites were enumerated with an instrumented copy of the
emitter in /tmp (records at every b.cond/cbz/tbz: block pc, branch
pc, target, merged flag, dirty mask, cache assignment); its stats
also match build 9 exactly. Dynamic counts are analytic (exact
trip counts from the build-8 docs). Host-insn savings are exact
arithmetic; time ranges are discounted per the build-8 calibration
(check/state insns partly hide under native latency) and are
estimates to falsify on device, not claims.

Note: the tree was moving during this analysis (a concurrent lane
landed a `self_loop_defer` dead-slot commit deferral in
`src/dbt_emit.c`). Everything below is build-9 shape; §5 evaluates
that deferral design and its limits. Line references are
approximate for the same reason.

## Headline findings

1. **Coremark's +22.5% is not extra commit stores.** Build 9 has 33
   merged-backedge sites in coremark (35 inline commit stores
   static, counting tier-1+tier-2 duplicates and overlapping
   blocks); build 8 had the same 35 stores in the taken stubs.
   Dynamically, inline-vs-stub only adds stores on fallthrough
   executions of those branches: inner loop 0.31M, text ~0, all
   other hot sites <0.5M combined, **<1M extra stores total**,
   while direct chaining saves ~87M branch executions (2 per taken
   backedge: inner 77.5M, text 9.8M). Build-9 coremark executes
   ~86M *fewer* host insns than build 8 (~6% of its ~1.29B total)
   and ran 33.7 ms slower. The cause is placement/latency/
   alignment or a build-8 session anomaly, not store count (§4).
   Insn math also says build 8's 1.30x was the outlier: build 7
   1.87x, predicted build 8/9 ~1.55-1.65x, build 9 measured 1.62x.
2. **Cache-slot voting bug: register-offset index registers never
   vote.** The use counter (`dbt_emit_block`, K_LDST_SINGLE case)
   counts the index reg only `if (F(insn,25,24)==2 && BIT(insn,21))`,
   but reg-offset ld/st has bits 25:24 = 00 and bit 21 = 1 (the
   emitter's own form decode in `emit_ldst_single` is
   `form==1` unsigned-imm, else `!BIT(21)` imm9, else reg-offset).
   So index regs get no vote. Concrete cost: vm dispatch caches
   x17+x18 instead of x17+x16, leaving x16 (op) as a state
   store+reload pair *on the dispatch critical path*
   (store-to-load forwarding before the jump-table load). Fixing
   the condition saves 2 host insns/op = 124M insns and removes
   that forwarding (§1).
3. **vm dispatch is now 38 host insns/op** (was 45 pre-build-8),
   handler ~22 (ADD example, was 26); ~60 host vs ~18 guest per
   op, ~3.7B host total. Remaining tax/op ~42: mem addr/check/SMC
   ~21, state traffic 8, NZCV mrs/msr 5, budget+icache 8. The
   indirect path (budget cbz + 7 icache + br = 9) is 15% of all
   vm host insns and untouched since build 7 (§1, R4 in §3).
4. **fib_rec is now ~59 host insns/call** (was 78.5), ~3.8B total.
   Frame pair combining + merging worked. Remaining tax ~40/call:
   frame segments 31 host for 4 guest mem ops (bounds+SMC+limit
   materialization+state), cache commits at every call/ret
   boundary, PIC ret hit 5 with a literal-load dependency chain,
   NZCV 3/call. Cheap wins exist: budget patch-out (-1/ret),
   frame writeback mov peephole (-1/entry), combined interval
   check (-1..2/entry) (§2).
5. **R3 (proof window) is coremark-matmul-only, ~27M insns**
   (2% of coremark host); R4 (budget patching) is vm+fib+qsort,
   62M + 65M insns. Both are implementable as designed in §3, but
   R4 as originally sketched ("patch cbz to nop") does not work
   against the current sequence layout — it needs the layout
   reorder in §3.2, which also keeps finite-budget cost identical.
6. **The general fix for the commit-placement class is keeping
   cache slots live across the backedge**, in two grades:
   dead-slot deferral (slot overwritten before read/trap on
   re-entry: fib_iter, coremark text with forced stub commits)
   and loop-carried twin blocks (slot read at head: coremark
   inner x24, -2/step = 78M insns and removes the
   store-to-load forwarding pair). Dead-slot deferral alone does
   not help coremark inner (§5).

## 1. vm: indirect dispatch remaining cost

Guest dispatch is one merged block now (0x3f4 through the b.hi
fallthrough into 0x404, terminal `br x17`). Executed path from the
dump (tier-2 copy, host offset 0x1bc0):

```
A: add x13,x23,w3,sxtw#2   ; prog[pc] addr
   sub x15,x13,x22; mrs x17,nzcv; cmp x15,x21; b.hi slow
   ldr w7,[x13,x20]        ; reg-offset form (R2 landed)
   and w6,w7,#0xff; cmp w6,#10; b.hi halt
B: and x9,x7,#0xff; str x9,[state x16]     ; op: state store
   ubfx x6,x7,#8,#8                        ; rd (pinned)
   ubfx x9,x7,#16,#8; str x9,[state x14]   ; rs: state store
   add x11,x22,#0x3e4                      ; x17 cache slot = handler base
   ldr x9,[state x16]; add x13,x4,x9       ; op reload (forwarding!)
   sub x15,x13,x22; mrs x17,nzcv; cmp x15,x21; b.hi slow
   ldrb w12,[x13,x20]                      ; jump-table offset, x18 slot
   add x11,x11,x12,lsl#2                   ; target in x17 slot
   asr w9,w7,#24; str x9,[state x15]       ; imm: state store
   add w3,w3,#1; msr nzcv,x17
   str x11,[state x17]; str x12,[state x18]  ; cache commits at br
   cbz x8,icache                           ; budget (infinite: taken)
   eor x15,x11,x11,lsr#14; ubfx x15,x15,#2,#12
   ldur x16,[x19,#-48]; add x15,x16,x15,lsl#4
   ldp x16,x14,[x15]; eor x16,x16,x11; cbnz x16,miss; br x14
```

38 executed host insns (41 words, budget sub/cbnz/b skipped).
Handler ADD (0x488, host 0x1d60): 22 host / 5 guest —
`ldr x11,[state x14]` (cache load), addr+check+load r[rs],
addr+check+load r[rd] into x11, add, addr+proven store,
SMC `sub/ldur/sub/tbnz`, commit `str x11,[state x14]`, msr,
`b dispatch` direct-chained.

Per-op accounting (ADD-shaped op, 62M ops total):

| category | host/op | notes |
|---|---|---|
| guest-equivalent | ~18 | incl. `br` |
| mem addr + bounds + SMC | ~21 | dispatch 2 accesses, handler 3 (1 proven) |
| state traffic | 8 | dispatch 6 (x16 str+ldr, x14/x15 str, x17/x18 commit), handler 2 (x14 ldr+commit) |
| NZCV mrs/msr | 5 | dispatch mrs+mrs+msr, handler mrs+msr |
| budget + icache | 8 | cbz + eor/ubfx/ldur/add/ldp/eor/cbnz |

Latency chain per op: prog load -> decode -> **x16 store-to-load
forwarding** -> table addr -> table load -> target add ->
hash (eor/ubfx) -> icache base load -> entry ldp -> tag eor ->
cbnz -> br -> handler r[rs] load (needs x14 state store from
dispatch: second forwarding) -> r[rd] load -> ALU -> store ->
b dispatch -> prog load. Two forwarding hops and the icache
ldp are on the serial path; the 11 handler targets cycle in a
fixed 31-op pattern, so the indirect branch predictor may or may
not learn it (unknown; a trace removes the question).

### 1.1 Cache voting fix (index regs) — do first

`uses[]` counting in `dbt_emit_block`: K_LDST_SINGLE counts rn+rd,
and rm only under the wrong form condition (headline 2). Correct
condition is reg-offset form: `F(insn,25,24) != 1 && BIT(insn,21)`
(matching `emit_ldst_single`). Effect on vm dispatch: x16 uses
1 -> 2, ties x18 at 2 and wins the slot by scan order (x16 < x18);
x18 becomes a scratch dest (ldrb into scratch, add, one state
store at commit time via `commit_dst`). Dispatch state traffic
6 -> 4: x14 str, x15 str, x18 str, x17 commit; table address
`add x13,x4,x12` reads the slot directly, no forwarding.
**-2/op = -124M insns (3.4% of vm host)**, plus critical-path
forwarding removal. Expected time: -1.5..3.5% vm (falsify).

Risk: cache assignment changes in every block with reg-offset
index regs (qsort, coremark text/matmul, sieve). Uses-count is a
heuristic; an index reg used once as rm plus once elsewhere now
competes with genuinely hotter regs. Ablate alone, watch qsort/
coremark/sieve device medians and dump spill counts. Also audit
the other voting cases while there: K_SIMD_LDST_SINGLE rm
condition `BIT(23)` (post-index) looks right; K_LDST_PAIR has no
rm; exclusive/LSE/CAS already count rm unconditionally.

### 1.2 What else is left in dispatch, ranked

- **Budget cbz patch-out (R4, §3.2):** -1/op = -62M insns.
  cbz is predicted-taken and independent of the target chain, so
  time gain likely < insn gain: estimate -0.3..1% vm.
- **Icache base load elimination (R4b):** `ldur x16,[x19,#-48]`
  -1/op if the icache sits at a fixed offset from state reachable
  by `add x15,x19,x15,lsl#4` + ldp with imm7 bias. Entries are
  64KiB; ldp imm7 range is +-504, so the table base must be
  within ~504B of a state-relative computable address — i.e.
  allocate state+icache in one arena with icache at a fixed
  negative offset from state, entries addressed as
  `[x19 + idx*16 - bias]`... idx*16 spans 64KiB, so the add must
  produce entry-504..entry+504 window: `add x15,x19,x15,lsl#4`
  gives state+idx*16, ldp offset must absorb (icache_base-state),
  a constant outside imm7 unless icache_base is within 504B of
  state. Layout: put the 64KiB icache *below* state in the arena
  ending within 504B of state start; entry i is at
  state - 64KiB + i*16, still needs the -64KiB in the add
  (add-imm shifted: `add x15,x19,x15,lsl#4` can't subtract).
  Alternative: `sub x15,x15,x19`... no. Two-insn forms
  (add+ldp) vs current three (ldur+add+ldp) need the base in a
  register or a shifted-immediate-reachable offset. Not worth
  contorting allocation for -1/op; skip unless a host reg frees
  up (R6 pin rework could park icache base in x16 and move temps
  to x12, but then x16 is not a guest pin).
- **Hash eor+ubfx (2):** keep. ubfx-only indexing aliases every
  64KiB of guest code; two hot indirect targets 64KiB apart
  ping-pong to the dispatcher. The xor-fold is the insurance.
- **SMC check in handler store (sub/ldur/sub/tbnz = 4, one is the
  offset recompute):** R7 mask form saves 1/op but has the
  false-positive/span-growth problems from the build-8 doc.
  Handler stores go to r[] at scratch+0x10000, far above the code
  span, so vm gain is real but bench-flattering. Defer.
- **State commits at br (x17/x18, or x17/x18->x16 after 1.1):**
  x17 target and x18 offset are dead after dispatch (handler
  never reads them; next dispatch overwrites both before read —
  x17 by adr, x18 by ldrb, but the ldrb is trap-capable, so a
  fault there must expose the previous x18). Dead-slot deferral
  with forced pending-stub commits (§5) removes both commits:
  -2/op = -124M insns. Same mechanism as fib_iter/text.
- **x14/x15 stores in dispatch + x14 load in handler:** cross-block
  values; only traces or inter-block cache consistency remove
  them. Handler cache assignment is uniformly x14 in slot 0
  (ADD-shaped handlers); dispatch could keep x14 in slot 1
  instead of x16/x18 if voting weighted cross-block liveness —
  it doesn't know. Trace territory.
- **NZCV 5/op:** merging handler+dispatch (trace) removes ~4.
  Standalone flag-free bounds was already rejected on crc
  evidence; dispatch's second mrs exists because the guest cmp
  redefines flags between the two accesses and a table-load fault
  must expose them.
- **Indirect trace (R8):** guard on op (cmp+branch), fallthrough
  handler+dispatch with cache slots live across both, commits
  only on side exits. Estimated -12/op incremental over 1.1+R4+
  deferral (icache/budget 8, state ~4, NZCV ~3, minus guard 2,
  minus commits that remain): ~-740M insns, ~20% of vm host.
  Highest complexity (formation, side-exit precise state,
  multi-range SMC, budget charging, demotion). Defer until the
  cheap items land and re-profile; they capture ~1/3 of it.

## 2. fib_rec: call path remaining cost

Blocks (tier-2 copies in dump): entry merged through b.hs into
internal+bl; return merged through b.hi into exit+ret; leaf
fallthrough into exit; loop-call standalone.

Entry, internal path: 24 host to the internal block (21 body +
3 stub: commit SP, commit x19, b), internal block 6
(`mov/str x20, ldr x19, sub x0, ldr x30 lit, b entry`) = 30.
Entry, leaf path: 26 to exit block. Exit standalone: 22 incl.
PIC ret. Return-to-loop: 8 (return) + 4 (loop-call: ldr x19,
sub, ldr lit, b entry) = 12. Return-to-exit merged: 28 incl. PIC.
Per call (I≈L≈C/2, C=64.62M total calls): entry avg 28,
return/exit avg ~31, **~59 host/call vs 18.5 guest**.

Frame segment detail (entry): `ldr SP, sub x13, ldr x20, ldr x19,
sub x15, mrs, add x16,x21,#32, cmp, b.hi, add x14, stp, stp,
mov x16,x13, mov x11,x16, ldur span, sub, tbnz` = 17 host for
2 guest stp. Exit: `ldr x19, ldr x20, add x0, ldr SP, sub, mrs,
add limit, cmp, b.hi, add x14, ldp, ldp, add x16, str SP, msr,
str x19, str x20` then PIC 5. Cache slots: entry SP(x11)+x19(x12),
return/exit x19(x11)+x20(x12); commits at every boundary because
assignments differ per block and bl/ret terminals commit all.

PIC ret hit (slot 0, return block): `cbz x8 / ldr x16,[lit] /
eor x16,x16,x30 / cbnz miss / b target` = 5. Latency: ldp x30
(stack load) and literal load in parallel, eor, cbnz, b. Slot 1
(top-level caller) is cold; bimorphic check costs nothing on
slot-0 hit. There is no cheaper exact guard: comparing x30
against a materialized constant is 2 insns (movz/movk or
add-from-x22+eor) vs 1 literal load.

Cheap wins, ranked:

1. **Budget patch-out (R4):** PIC hit 5 -> 4, -1/call = -65M
   insns (1.7% of fib host). cbz is off the x30 dependency chain;
   estimate -0.5..1.5% time.
2. **Frame writeback mov peephole:** entry emits `mov x16,x13;
   mov x11,x16` — `emit_frame_pair` computes the writeback into
   x16 (`emit_add_imm64(e,16,13,wb_delta-min_off)`, here delta 0
   so a mov) then `commit_writeback_from` moves x16 into the SP
   cache slot. When the writeback dest is a cache slot (or pinned
   reg) and x16 is not otherwise live, emit the add/mov directly
   into the dest: -1/entry = -65M insns. Same shape in quad/
   combine writeback paths — audit all `emit_add_imm64(16,...)`
   + commit pairs. Low risk, encoding-trivial.
3. **Combined bounds+SMC interval check for frame stores:**
   entry check sequence is sub/mrs/add/cmp/b.hi + ldur/sub/tbnz
   = 8. Flag-free interval form (sieve doc §7.5): sub offset,
   ldur span_end, sub a=offset-span_end, add limit, sub
   b=limit-offset, orr, tbnz = 7, and no mrs (NZCV stays host-
   valid through the frame; exit msr also drops if exit check is
   flag-free). Net -1/entry insns, -2 NZCV ops/call, longer
   dependency chain into the stp pair. Cold stub must distinguish
   SMC hit / below-span false positive / bounds-slow with precise
   pc/NZCV — the stub already exists in shape (pending type 1/4);
   needs a combined pending type. Medium risk, selective to
   store frames (and sieve mark/scan, where it was designed).
   Estimate -0.5..2% fib; measure, don't assume (crc lesson:
   flag-free lost there because mrs/msr amortized over 2 loads;
   here mrs/msr are per-frame and flags are dead).
4. **Return-block inline commits:** return block commits x19+x20
   inline before the merged b.hi (2 stores, 64.6M executions).
   On the fallthrough exit path both values are dead (overwritten
   by the ldp restore before any read; only a frame-load fault
   must expose them, and the pending stub can commit). On the
   taken loop path both are needed (loop-call loads x19, entry
   saves x20 from state). Build-8 stub shape: taken +2 branches,
   fallthrough -2 stores; executions split ~50/50, insn-neutral.
   The win requires keeping x19 live into loop-call/entry
   (consistent slot assignment across the call graph = pinning)
   or dead-slot deferral with the taken path committing in the
   stub while fallthrough skips — that *is* the build-8 shape,
   and it trades 2 predicted branches for 2 stores on opposite
   paths. Ablate if fib placement effects are suspected; expect
   ~neutral.
5. **Pin SP / x19 / x20 (R6 variant):** SP state ops are
   ldr+str entry, ldr+str exit = 4/call; x19 ~8/call, x20 ~5.5.
   An extra pin needs a host reg: x16 temp rework (temps to x12,
   cache slots shrink to x11 only or scratches x9/x10+x12-temp)
   is the build-8 R6 design. Pin choice by dynamic counts across
   benches: x20 (fib 5.5/call, coremark text/matmul/crc hot, vm
   unused) > x19 (fib 8/call, coremark const-2, vm unused) > SP
   (fib 4/call, zero in vm/coremark hot loops, but every real
   frame/local access gains). Swapping an existing pin instead
   (e.g. guest x13) taxes vm dispatch/handler directly — don't.
   This is a bigger lane; re-measure pin candidates dynamically
   per bench before committing (build-8 sieve doc §7.3).
6. **RAS / return prediction:** still rejected; PIC at 5 (4 with
   R4) and push cost on every bl exceeds the saving.

## 3. R3 and R4: implementable designs

### 3.1 R3 proof-window widening

Current state: 4 range + 4 SMC proof slots keyed
(base,index,option,shift), round-robin replacement, intervals in
offset space; non-stack singles/pairs/combine/frame hint window
64, quad 128, stack exact access/32; x21 = guest_size-64;
`mem_prologue` compares offset vs x21 (window 64), x21+(64-window)
(window<64), x21-(window-64) (window>64).

Coremark matmul j-loop (36 mem ops + result store): x28 column
loads stride 0x60 (24 loads), x27 ldp stride 8 (12 pairs).
Simulated proof behavior (exact sequence from guest disasm):

| window | slots | checks/j (of 37) | saved vs now |
|---|---|---|---|
| 64 (now) | 4 | 32 | — |
| 64 | 16 | 27 | 5 checks = 15 insns/j |
| 256 | 16 | 10 | 22 checks = 66/j |
| 512 | 4 | 7 | 25 checks = 75/j |
| 512 | 16 | 6 | 26 checks = 78/j |

78/j x 345,600 j-iters = **27.0M insns** (2.1% of coremark host;
matmul section is ~8% of coremark time, checks are independent
insns, estimate -0.5..1.5% coremark time). vm/fib/sieve gain ~0
(single-access blocks, stack-exact windows, index-write
invalidation — build-8 docs §2.1). Qsort/memcpy/matmul benches
gain some (streaming/strided accesses; NEON idioms already cover
the bench hot loops).

Design:
- Slots 4 -> 16 first, alone: struct arrays, loop bounds in
  `note_write`/`proof_proves`/`proof_record`, round-robin mask
  `&3` -> `&15`. Zero semantic risk, +5 checks/j on matmul,
  translate-time O(accesses x slots) negligible. Ablate alone to
  price the slot effect separately.
- Window: redefine x21 = guest_size-512 (runtime limit in
  `dbt_run`, only when interp slow path linked and
  guest_size > 512; small guests keep 64/exact fallback — emit
  and runtime must agree on the window constant, put it in
  `dbt_internal.h`). `mem_prologue` limit arithmetic becomes:
  window==512 `cmp x15,x21`; window<512 `add x16,x21,#(512-window)`;
  window>512 `sub`. Exact check: `add x16,x21,#(512-access)`
  (access<=512; larger keeps mov-imm). Combine-fault stub limit
  (`64-access` today) -> `512-access`. Audit every x21 use:
  three sites in `mem_prologue`, one in the combine-fault stub,
  runtime limit computation. Sys mode unaffected (x21 = TLB base).
- Hints: non-stack singles/pairs/combine/frame 64 -> 512, quad
  128 -> 512. Stack (rn 29/31) keeps exact access/32 — top-of-
  stack frames must not slow-exit. Default window in
  `mem_prologue` (access>=16 ? 64 : access) stays 64: its callers
  (SIMD ld/st, DC ZVA, exclusives) can have SP bases near the top
  and would pay +1 add-insn per unproven check under the new x21;
  audit those callers and pass explicit hints where the base is
  known non-stack, or accept +1 on cold paths. Exclusives/LSE/CAS
  are exact-check (conservative-excluded) and already pay the add.
- SMC proof record width stays 64 initially (matmul gain is all
  bounds proofs on loads; widening SMC proofs to 512 is sound for
  the EL0 prefix span — a passed check means offset >= span_end,
  so higher offsets are also clear — but keep the change surface
  small and ablate separately if wanted).
- `mem_conservative_ok` gate: guest_size > 512 (was >64) for the
  512 window; between 65..512 keep the 64-window path or exact.

Risk — near-end cliff: a hot access through a non-stack base
into the last 512B (heap top, mmap at window top, SP-derived
pointer in a GP reg) slow-exits to the dispatcher + interpreter
step *every* access, where today only the last 64B does. That is
a correctness-preserving but potentially catastrophic perf cliff
for real guests. Mitigations, in order of preference:
(a) window 256 instead of 512: matmul saves 66/j vs 78/j
    (22.8M vs 27.0M insns — 0.3% of coremark host difference),
    cliff zone halved. Recommended first step.
(b) MEM_SLOW demotion: per-block slow-exit counter in the
    dispatcher; after a threshold (e.g. 64) free and retranslate
    the block with an exact-window emit flag. Bounds the cliff to
    64 slow exits per block. Moderate complexity: dispatcher
    MEM_SLOW handler must find the owner block (exit_pc is the
    insn pc; lookup by guest range), emit flag plumbing
    (`ctx->emit_exact_window`), chain invalidation via existing
    `dbt_block_free`. Do this if 512 is wanted.
(c) Tier-2-only widening: insufficient alone (a block can run
    fine at tier 1 with addresses in [size-512,size-64) and
    cliff only after reopt).

Correctness tests: accesses at guest_size-512..guest_size via
stack and non-stack bases, pair/quad/combine straddling the
window edge, small guest_size (<=512, <=64), SMC store into code
span through a widened proof, differential vs interpreter.

### 3.2 R4 budget patching

Current indirect terminal sequence (EL0 and sys):
```
cbz x8,check        ; infinite (x8=0) jumps over decrement
sub x8,x8,#1
cbnz x8,check
b budget_stub
check: PIC slots / icache check
```
Patching `cbz` to nop (build-8 sketch) falls into `sub x8,#1`
with x8=0, corrupting the sentinel and executing sub+cbnz —
net worse. The layout must change. Proposed emission (EL0 only;
sys keeps current shape because sys budget is an internal finite
quantum for IRQ polling even on infinite outer runs):

```
cbnz x8,finite_seq  ; finite: go count; infinite: fall through
check: PIC slots / icache check   ; ends in b/br/miss, never falls through
finite_seq:
sub x8,x8,#1
cbnz x8,check
b budget_stub
```
Infinite executed: cbnz (not taken) + check. Patch cbnz -> nop in
infinite mode: check only, **-1 per indirect branch**. Finite
executed: cbnz taken + sub + cbnz taken + check = 3 budget insns,
identical to today. Exhausted: cbnz+sub+cbnz(not taken)+b = 4,
identical. Budget counting semantics unchanged (counted exactly
once, before the target check, on both paths).

Registration/patching design:
- Record both budget sites for *every* indirect block, not just
  PIC: rename/extend `pic_budget_cbz/cbnz` to `ind_budget_cbnz`
  (entry) + `ind_budget_finite_cbnz`, plus stored original words
  for both. Emit result carries offsets for br/sys-shaped blocks
  too (sys: record but never patch, or don't record).
- `set_budget_mode` walk: on transition, for each live block with
  indirect sites, patch entry cbnz nop<->orig word via
  `code_writable`/`code_write_ptr`/`code_flush_range` like
  `pic_demote`. Blocks translated mid-run emit the word for the
  current mode (`ctx->budget_infinite` at emit time; EL0 only) so
  no post-translate patch is needed.
- PIC demotion interaction: `pic_demote` repoints both budget
  branches at the icache stub. With the new layout both sites
  target `check` initially; demote retargets both to
  `pic_icache_site`. If demotion happens while infinite (entry
  site is nop), update the *stored original word's* target
  instead of the live word, and patch the finite cbnz live.
  Restore on finite transition uses the stored orig. This is the
  fiddliest part; unit-test demote-while-infinite then switch to
  finite and run a polymorphic ret site.
- SMC invalidation/flush: sites die with the block
  (`dbt_block_free` unchains PIC exits; budget sites are not
  chain exits and need no unpatching). Reopt retranslates fresh
  with current mode word.
- Backedge stub budget sequence: unchanged (direct patch already
  skips it in infinite mode; stub cbz only executes unchained or
  finite).

Savings: vm -1/op = -62M insns; fib_rec -1/ret = -65M; qsort
-1 per PIC ret/blr hit (comparator call/return heavy). Time
discounted as in §1.2/§2. Risk: mode-switch patching bugs are
silent budget-semantics breaks (infinite run counting, or finite
run not counting -> IRQ/budget starvation in embedders). Tests:
infinite->finite->infinite mid-run with exact budget exit pc
checks, demote-while-infinite, block translated in each mode then
switched, SMC invalidate + retranslate in infinite mode.

Cheaper probe first if desired: patch entry cbz to `b check` in
the *current* layout (same insn count, removes x8 dependency and
conditional branch). If device shows no gain, the nop version's
gain is purely the -1 insn; if it shows gain, layout+patch is
worth more. Either way the registration machinery is shared.

## 4. Coremark inline commits: count vs build-8 shape, verdict

Instrumented enumeration (all translated blocks incl. duplicates):
33 merged-backedge sites, 35 inline commit stores static;
29 merged-forward sites (21 stub stores, unchanged from build 8);
4 terminal backedges (4 stores, inline in both builds).
Build-8 shape at the same 33 sites: 35 stores in taken stubs,
taken path = branch-to-stub + stores + budget cbz + b target;
fallthrough = 0 stores. Build-9 shape: stores inline before the
branch (both paths pay), taken path direct-chained (branch
straight to target), fallthrough pays stores once.

Hot sites (live tier-2 copies):

| site | slot | exec | taken | extra stores b9 vs b8 | branches saved |
|---|---|---|---|---|---|
| inner 0x354 pc0x370 b.lo | x24, 1 store | 39.07M | ~38.76M | 0.31M (fallthrough exits) | 77.5M |
| text 0x604 pc0x64c b.ne | x20+x21, 2 stores | 4.92M | ~4.91M | ~1k | 9.8M |
| crc/delete 0x3bc pc0x474 b.ne | x20+x23, 2 stores | ~0.2M | most | small | ~0.4M |
| insert outer 0x320 pc0x370 | x24, 1 store | <=0.31M | some | <=0.31M | — |
| setup 0x248/0x298 loops | x17(+x18), 2+1 | 0.31M iters | most | small | ~0.6M |
| matmul/text successor copies 0x590/5b8/5c4 | x20, 1 store | ~14k | rare | ~14k | — |
| rep loop 0x704 pc0x738 | x15, 1 store | 600 | 599 | 1 | — |

Inner loop executed shape, build 9 (24 host/step, tier-2):
`ldr x11,[state x24]; ldr x17; madd; mov; str x27; add; sub;
mrs; cmp; b.hi; ldr w11,[next]; msr; tbnz; ldr x17; umull; add;
sub; cmp; b.hi; ldr w30,[key]; ldr x28; cmp; str x11,[state x24];
b.lo head`. Build 8: same body minus inline str, b.lo to stub,
`str; cbz x8; b head` = 26 host/step. Build 7 was 31/step.
Text loop build 9: 41 host/byte incl. 2 inline commits before
direct b.ne; build 8: 43 (stub shape). Matmul j-loop is *not* a
merged backedge (64-insn cap ends the block at the cmp; commits
are terminal-fallthrough in both builds, 2/j).

Verdict: build 9 executes strictly fewer dynamic host insns than
build 8 on every coremark hot path (~86M fewer total). The
+33.7 ms regression therefore cannot be store/branch count. It
needs +2.8 cycles/inner-step if charged entirely to the inner
loop. Candidate mechanisms, in plausibility order:
(a) **Build-8 session anomaly.** Build 8's 1.30x is inconsistent
    with insn math (predicted ~1.6x); its session also had vm
    native +12.6% vs build 9 and coremark native variance 110
    (one slow rep) while dbt reps were tight. Build 9's 1.62x
    fits the model. A rerun of the build-8 IPA in a fresh session
    would settle this; without it, don't chase the delta as if
    it were all codegen.
(b) **Store-to-load forwarding placement.** Inner: build-9 str
    x24-state sits immediately before b.lo, head reloads it first
    insn; build-8 str sat 2 branches earlier. If forwarding
    latency exceeds the L1-hit path the store would have retired
    into, the latency-bound chase pays it every step. Text/fib_iter
    have no reload (slots overwritten), so this is inner-specific.
(c) **Code alignment/fetch.** Inline stores shift every subsequent
    block offset (host_emitted -28 words overall); inner tier-2
    block sits at cache offset 0x3180 in build 9, loop body
    crosses 64B lines at 0x31c0. Alignment luck can be worth
    several % in a 24-insn loop; 22% would be extreme alone.

Distinguishing ablations (cheap, do before twin blocks):
1. Padding probe: rebuild build-9 shape with 4/8/16B padding
   before the tier-2 inner block (or a nop in the loop body) and
   device-run coremark only. >5% swing = alignment is live.
2. Dead-slot deferral build (fib_iter/text win, inner unchanged):
   if coremark recovers materially, text commits were implicated;
   if not, inner/session.
3. Loop-carried twin (§5): removes inner str+ldr pair entirely;
   if coremark then beats 149.65, forwarding/placement was real
   and is fixed; if it lands ~170, build 8 was the anomaly.

## 5. Keeping cache slots live across backedges (design)

Two grades, both preserve direct chaining and precise state:

**Grade A — dead-slot deferral.** Merged/terminal backedge to
block_pc, dirty slot whose guest reg is overwritten before any
read on re-entry: skip the inline commit on the taken path;
commit on fallthrough (after the branch, merged case) or in the
fallthrough stub (terminal case), and in the budget-exhaust exit
of the backedge stub. Direct-chain eligibility unchanged
(cache_dirty_mask = 0 on the exit; budget mask carries the
deferred slots). This is the concurrent lane's `self_loop_defer`
shape. Limits of the conservative version: the overwrite scan
whitelists pure DP kinds and breaks on any trap-capable insn, so
- fib_iter x14: eligible (csel overwrites, pure DP before it).
  -1/iter = -100M insns; loop becomes 10 host = guest shape.
- coremark text x20/x21: *not* eligible as-is — head `ldrb` is
  trap-capable before the overwrites, and its fault stub must
  expose previous-iteration x20/x21. Fix: forced commit mask in
  pending stubs for deferred slots not yet overwritten this
  iteration (emit-time `deferred_mask`, ORed into pending
  snapshots, cleared per-slot when the reg is written/committed).
  Then text eligible: -2 stores/byte = -9.8M insns.
- vm dispatch x17/x18 at br: not a self-loop (indirect exit);
  same idea at indirect terminals needs the target block to not
  read the slots before overwrite — unknowable in general, but
  fault/miss/budget stubs can commit, and the *taken* target is
  the only reader risk. Restrict to slots dead by construction:
  x17 target value is consumed by the branch itself; guest x17
  after br is architecturally the target address and a handler
  could read it. Not safe without target analysis. Skip for vm;
  trace handles it.
- coremark inner x24: not eligible (read at head, trap before
  write). Grade B territory.

**Grade B — loop-carried twin block.** For a tier-2 self-loop
block whose cache slot is read at head and written in the loop:
emit two copies. Entry copy: normal (slot invalid, lazy load,
backedge branches to twin head with slot live, exits commit).
Twin copy: slot initially valid+dirty at emit time (no head
reload, pending-stub snapshots include it until committed,
backedge to itself with no commit, fallthrough/budget/fault
exits commit). Savings inner: -2/step (str+ldr) = -78M insns
(6% of coremark host) and the forwarding pair disappears;
estimate -3..6% coremark time if forwarding is real, -1..3% if
only insn count matters.
Implementation surface: block struct gains a twin pointer;
hash/icache/PIC/chains from other predecessors resolve to the
entry copy; the entry copy's backedge exit and the twin's
backedge exit chain to the twin (exit target is a block pointer,
not just a pc — `dbt_chain_exit` already takes a target block,
but dispatcher chaining logic looks the target up by pc and
would find the entry copy; special-case self-loop backedge
exits of twin-paired blocks). SMC invalidation, flush, reopt,
page_refs must free/count both copies exactly once (hash walk
must not double-free the twin). Budget finite mode: backedge
stub commit before budget exit (Grade A stub shape), direct
patch only in infinite mode as today. NZCV invariant unchanged.
Eligibility: EL0, tier-2, backedge target == block_pc, slot
guest reg written in block (else it's a constant, commit once
in entry copy suffices — actually then no per-iteration commit
exists anyway), no idiom body. Start with one carried slot;
two-slot version is the same code with a mask.

## 6. Ablation plan (order matters, one change per build)

Gate every step: unit, smoke, harness+fuzz, idiom_diff, kernels,
bench checksums (build-8/9 gate list), then device n=5 medians
vs build 9 (and build 7 frozen for fib_iter). Watch the named
regression benches, not just the target bench.

1. **Cache voting fix** (§1.1). Dump-check: vm dispatch slots
   x17+x16, state traffic 4/op. Device: vm target; qsort,
   coremark, sieve watch (assignment churn).
2. **Dead-slot deferral + forced stub commits** (§5A) and
   **coremark padding probe** (§4) in parallel builds. Device:
   fib_iter, coremark. Padding result decides how much of the
   coremark delta is alignment before investing in twins.
3. **R4 budget layout + patching** (§3.2), EL0 only. Device: vm,
   fib_rec, qsort. Correctness: mode-switch + demote-while-
   infinite tests are the gate, not device speed.
4. **Proof slots 16**, then **window 256**, then 512 only with
   MEM_SLOW demotion (§3.1). Device: coremark (matmul section),
   qsort watch. Correctness: near-end access tests.
5. **Frame mov peephole**, then **combined interval frame check**
   (§2) as separate builds. Device: fib_rec; sieve watch for the
   interval check if applied there too.
6. **Loop-carried twin** (§5B) for self-loop tier-2 blocks.
   Device: coremark inner, sieve watch. Correctness: fault/SMC/
   budget exits from twin copy with dirty carried slot,
   SMC-invalidate twin pair, finite-budget loop exit state.
7. **Pin re-measure / extra pin, indirect trace** (§1.2, §2):
   only after 1-6 land and re-profile. Both are lanes, not patches.

Expected cumulative if estimates hold (multiplicative, discounted):
vm -4..8% (voting+R4+deferral), fib_rec -2..5% (R4+peephole+
interval), coremark -3..7% (twin+R3+text deferral), fib_iter
back to ~build-7 level or below. Geomean-8 would move from
build 9's 1.1574 toward ~1.08-1.12. All falsifiable per-step;
any step that regresses its watch benches beyond session noise
(~2% on tight benches) gets reverted or re-scoped before the
next lands.

## Reproduce

```sh
cd ~/workspace/projects/arm64-dbt
# guest disassembly
llvm-objdump-23 -d bench/build/guest/vm.elf        # dispatch 0x3f4, handlers 0x3e4-0x4ec
llvm-objdump-23 -d bench/build/guest/fib_rec.elf   # fib_rec 0x314
llvm-objdump-23 -d bench/build/guest/coremark.elf  # inner 0x354, matmul 0x4c4, text 0x604
# translated dumps: build docs/opt-dumps/dump_cache.c against src/
# (recipe in docs/build8-vm-coremark-analysis.md), then
qemu-aarch64-static /tmp/dump_cache vm        # dispatch tier-2 at cache 0x1bc0
qemu-aarch64-static /tmp/dump_cache fib_rec   # entry tier-2 0x7b0, return+exit 0xa40
qemu-aarch64-static /tmp/dump_cache coremark  # inner tier-2 0x3180, text tier-2 0x9980
# hex -> bin -> aarch64-linux-gnu-objdump -b binary -m aarch64 -D
```

Dump stats at analysis time (build-9 shape): vm blocks=26,
host_emitted=3828, mem_proven=36, reopt=4; fib_rec blocks=13,
host_emitted=1150, mem_proven=1, reopt=3; coremark blocks=39,
host_emitted=10326, mem_proven=27, reopt=11; fib_iter blocks=5,
host_emitted=488. Merged-backedge sites/stores: coremark 33/35,
qsort 48/30, sieve 19/9, vm 13/4 (setup/hash loops only, dispatch
br is not a merged backedge), fib_rec 2/3 (return block x19+x20,
top loop x20), fib_iter 3/3 (tier duplicates of the one loop).
