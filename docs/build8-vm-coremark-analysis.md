# LazyDBT build 8 scalar lane: vm + coremark hot-loop analysis

Scope: read-only analysis, no `src/` edits. Baseline device (build 7,
iPhone 13 Pro Max / iOS 27.2.1, n=5 medians): vm 2.28x native
(227.47 vs 99.68 ms), coremark 1.87x (211.10 vs 112.63 ms).
Dumps below are from a snapshot of the tree taken 2026-12-22
21:47 UTC (`src/dbt_emit.c` md5 `8222e6f7…`, `dbt_runtime.c`
`a434416d…`, `dbt_internal.h` `17d95f84…`), which already contains
the in-flight bimorphic PIC; vm dispatch (`br`, not PIC-eligible)
and coremark (one `ret` total) are unaffected by that. Guest
disassembly from `bench/build/guest/{vm,coremark}.elf`; translated
code from the `docs/opt-dumps/dump_cache.c` harness built against
the snapshot and run under `qemu-aarch64-static` (recipe at end),
plus a block-map print added to the snapshot copy only (guest pc ->
host offset/words/opt level/exits). Dump stats: vm blocks=30,
host_live=2738, guest_live=289, dispatcher=41, indirect=12,
reopt=4; coremark blocks=50, host_live=5758, guest_live=549,
dispatcher=54, indirect=1, reopt=11. Dynamic counts are analytic:
executed-path word counts from the translated dump x exact loop
trip counts (vm program shape; coremark list traversal simulated
exactly from the LCG seed). Host-insn savings are not time claims:
both benches run at higher host IPC than native guest IPC (below),
so time gains will be smaller where the loop is latency-bound
(coremark list chase) and closer to insn gains where port-bound.

## Headline findings

1. **Indirect-cache hash encoding bug (zero bench effect, potentially
   huge general/sys effect).** `emit_icache_check` intends
   `eor x15,src,src,lsr #14` (matching `dbt_icache_index` =
   `((pc ^ (pc>>14))>>2) & 4095`) but emits base `0xCA000000`,
   which is shift-type LSL: dump shows `eor x15,x9,x9,lsl #14`
   (`ca09392f`; assembler probe: lsr form is `ca49392f`, i.e.
   base `0xCA400000`). Emitter index is therefore just
   `(pc>>2)&4095`, while runtime fill/clear use the xor-folded
   index. They agree only when `(pc>>16)&4095 == 0` — true for
   both benches (guest_base `0x10000000`, code < 64 KiB), false
   for guest code at offset >= 64 KiB, many guest bases, and
   essentially all kernel VAs in system mode. There, every
   `br`/`blr`/`ret` icache lookup misses to the dispatcher
   (precise, just slow; PIC sites unaffected). One-word fix,
   no insn-count change; add a unit test with a target pc whose
   bits 16..27 are nonzero, executed through the inline check.
2. **Memory-check/address overhead is the largest vm category
   (37% of host insns) and ~30% of coremark.** Per unproven single
   access: `add x13` (guest addr) + `sub x15,x13,x22` +
   `cmp x15,x21` + `b.hi` + `add x14,x13,x20` + access = 6 host
   for 1 guest, before SMC (stores +3, or +4 if bounds-proven and
   `x15` must be recomputed) and before NZCV save/restore.
   The `add x14` is removable for all single ld/st via host
   register-offset addressing `[x13,x20]` (R2 below).
3. **Unpinned state traffic is 18% of vm host insns and ~32% of
   coremark.** Guest x14-x28 reload/commit per instruction, no
   intra-block caching. The compilers put exactly the hot values
   there: vm dispatch temps x14-x18, coremark loop vars x17,
   x20-x28. Intra-block caching in scratches x9-x12 (R1) is the
   biggest broadly-applicable scalar win.
4. **Tier-2 reopt currently does nothing on these loops.** Every
   reoptimized block in both dumps is byte-identical in stats to
   its tier-1 version (quad/combine/idiom never fire), and the
   trigger (backedge chaining only) misses vm dispatch-B/handlers
   (indirect targets) and coremark `0x364` (fallthrough). Any
   tier-2-only scalar optimization needs a wider trigger or
   always-on emission.
5. NZCV `mrs`/`msr` is ~7% of both benches (vm 148/iter,
   coremark inner loop 3/step). It is a consequence of the
   flag-clobbering bounds `cmp`; flag-free checks cost more
   insns than they save (quantified under Rejected). The real
   fix is merging blocks so one save covers more accesses (R5/R8).

Register/cost primitives (current tree): pinned guest x0-x5 ->
host x23-x28, x6-x13 -> x0-x7, x29/x30 -> x29/x30; unpinned
x14-x28 + SP state-resident; scratches x9-x12 operands, x13 guest
addr, x14 host addr, x15 bounds offset, x16 stub/PIC/icache temp,
x17 saved NZCV, x8 budget, x19 state, x20 delta, x21 bounds limit
(`guest_size-64`), x22 guest_base. Indirect `br` hit = budget
`cbz x8` (1, infinite) + icache `eor/ubfx/ldur/add/ldp/eor/cbnz/br`
(8) = 9. PIC `ret` slot0 hit = 5, slot1 = 8 (bimorphic, snapshot).
Direct branch = 1 (direct-chained; fallthrough exits pay a stub
`b` hop, +1, plus `msr` if flags saved in x17). Bounds-proven
single access = `add x13` + `add x14` + access = 3. Static
`spill_ld/st` counters undercount state traffic (base-register
loads in `load_base_x13`, SP loads, and `preload_dst` are not
counted); dynamic numbers below count executed dump words.

## vm: 2M iters x 31 bytecode ops = 62M dispatches

Guest hot code (`bench_run_vm`): dispatch A `0x3f4` (4 guest:
`ldr w13,[x0,w9,sxtw#2]; and w12; cmp w12,#10; b.hi`), dispatch B
`0x404` (9 guest: decode rd/rs/imm into x12/x14/x15, jump-table
`ldrb w18,[x10,x16]`, `add x17,x17,x18,lsl#2`, `add w9,#1`,
`br x17`), handlers `0x3e4`-`0x4ec` (4-6 guest: 2-3 `r[]`/`data[]`
accesses via x11/x8 + ALU + `b` dispatch; SUB handler at `0x3e4`
falls through into dispatch A, no `b`). Guest regs: x0 prog,
x8 data, x9 pc, x10 table, x11 `r[]` base, x12 rd, x13 insn/val
(all pinned); x14 rs, x15 imm, x16 op, x17 target, x18 table
offset (all unpinned). SP traffic in the hot loop: zero.

Translated dispatch (executed path, dump host offsets 5136/4576):

```
A (11 host / 4 guest): add x13,x23,w3,sxtw#2   ; guest addr
  sub x15,x13,x22; mrs x17,nzcv; cmp x15,x21; b.hi slow
  add x14,x13,x20; ldr w7,[x14]               ; prog[pc]
  and w6,w7,#0xff; cmp w6,#10; b.hi halt      ; direct-chained
  b B                                          ; fallthrough stub hop
B (34 host / 9 guest): and x9,x7,#0xff; str x9,[x19,#128]    ; x16 op
  ubfx x6,x7,#8,#8                            ; x12 rd (pinned)
  ubfx x9,x7,#16,#8; str x9,[x19,#112]        ; x14 rs
  add x9,x22,#0x3e4; str x9,[x19,#136]        ; x17 handler base
  ldr x9,[x19,#128]; add x13,x4,x9            ; table addr
  sub x15,x13,x22; mrs x17,nzcv; cmp x15,x21; b.hi slow
  add x14,x13,x20; ldrb w10,[x14]; str x10,[x19,#144]  ; x18
  ldr x9,[x19,#136]; ldr x10,[x19,#144]
  add x11,x9,x10,lsl#2; str x11,[x19,#136]    ; x17 target
  asr w9,w7,#24; str x9,[x19,#120]            ; x15 imm
  add w3,w3,#1; msr nzcv,x17; ldr x9,[x19,#136]  ; br src reload
  cbz x8,icache; eor/ubfx/ldur/add/ldp/eor/cbnz; br x14
```

Handler example ADD `0x488` (26 host / 5 guest): `ldr x9,[state
x14]; add x13,x5,x9,lsl#3; sub/mrs/cmp/b.hi/add x14; ldr x7,[x14]`
(r[rs]), same again for r[rd] ending `str x9,[state x14]`, then
`ldr x9,[state x14]; add x7,x9,x7`, store proven (same base+index
key as load 2) `add x13; add x14; str x7,[x14]; sub x15,x13,x22;
ldur x16,[x19,#-88]; sub x16,x15,x16; tbnz` (SMC), `msr nzcv,x17;
b dispatch-A` (direct-chained backedge, budget stub skipped).

Dynamic per iteration (31 ops: ADD6 XOR5 AND4 MUL3 SUB3 OR3 SHL2
LOAD2 STORE2 DECJNZ1): **2176 host vs 559 guest insns (3.89x)**,
4.35B host total. Per op: dispatch 45 + handler 19-27 = 64-72
host vs ~18 guest. Categories per iter:

| category | host/iter | share |
|---|---|---|
| guest-equivalent ops | 559 | 26% |
| mem addr+check+SMC overhead | 799 | 37% |
| unpinned state traffic | 391 | 18% |
| indirect icache (8) + budget cbz (1) | 279 | 13% |
| NZCV mrs/msr | 148 | 7% |
| fallthrough stub hop | 31 | 1% |

(br counted in both guest and icache rows; SUB fusion saves 3.)
Mem detail/iter: 152 accesses, 125 unproven checks
(`sub/cmp/b.hi` each), 27 proven (handler stores), 31 SMC checks.
State traffic by guest reg/iter: x17 124 (str/ldr/str/ldr per
dispatch), x14 111 (dispatch str + handler idx-ldr/commit/ALU-ldr),
x16 62, x18 62, x15 32. NZCV: dispatch `mrs`+`mrs`+`msr`,
handler `mrs`+`msr` (DECJNZ `mrs` only, its `subs` redefines
flags and the flag-free SMC check preserves them — the one
handler with no `msr`). Device time ratio (2.28x) is well under
the insn ratio (3.89x): host IPC ~5.9 vs native ~3.5 at 3.23 GHz,
because state loads/checks are independent L1 hits that overlap
the native loop's serial `r[]` memory dependency and jump-table
branch. Insn cuts should still convert, but not 1:1.

## coremark: 600 reps, list-dominated

Exact trip counts: insert inner traversal 39,065,475 steps
(65,109/rep, 127.2/node — sorted insertion), text 4,915,200 bytes,
matmul 345,600 j-iters (8.29M MAC), crc nodes 205,200, delete
nodes 102,000, insert outer 307,200 nodes. Guest regs: pinned
x0 nodes, x1/x2/x10/x11 LCG consts, x3 temp, x4-x9, x12 mat_b,
x13 LCG state, x30 (reused as node pointer); unpinned x14 text,
x15 rep, x16 CRC poly, x17 =12, x18 mat_c, x19 =2, x20-x28 work.
SP traffic hot: zero (prologue/epilogue only). Indirect: one
`ret` total; budget backedges direct-chained (0 executed).

| section | guest | host/exec | total host | share |
|---|---|---|---|---|
| insert inner `0x354`+`0x364` | 8/step | 31/step | 1211M | 75% |
| text state machine `0x604` | 19/byte | 46/byte | 226M | 14% |
| matmul j-loop `0x4c4`+`0x5c4` | 65/j | 355/j | 123M | 8% |
| crc+delete `0x458`/`0x3bc` | 8+39/node | 28+133/node | 38M | 2% |
| insert outer+exit | ~15/node | ~77/node | 24M | 1% |

Total ~1.62B host vs ~444M guest (3.65x); device 1.87x because
the native inner loop is latency-bound (dependent next-pointer
chase, native IPC ~1.2) and DBT overhead overlaps that latency.

Insert inner step (31 host / 8 guest), translated dump:

```
0x354 (18): ldr x9,[st x24]; ldr x10,[st x17]; madd x30,x9,x10,x23
  ldr x9,[st x24]; mov x10,x9; str x10,[st x27]     ; prev = cur
  add x13,x30,#8; sub x15,x13,x22; mrs x17,nzcv; cmp x15,x21
  b.hi slow; add x14,x13,x20; ldr w9,[x14]; str x9,[st x24] ; next
  ldr x9,[st x24]; msr nzcv,x17; tbnz w9,#31,exit
  b 0x364-block                                     ; stub hop
0x364 (13): ldr x9,[st x24]; ldr x10,[st x17]; umull x30,w9,w10
  add x13,x23,x30; sub/mrs/cmp/b.hi/add x14; ldr w30,[x14] ; key
  ldr x9,[st x28]; cmp w30,w9; b.lo 0x354-block    ; direct-chained
```

Per step: guest 8, state 9 (x24 x5: 2 ldr + commit + tbnz-ldr +
next-block ldr; x17 x2, x27 str, x28 ldr), mem addr/check 10
(2 accesses x addr+`sub/cmp/b.hi`+`add x14`), NZCV 3
(`mrs`/`msr`/`mrs`), stub hop 1. Critical path also includes
commit-`str` -> reload-`ldr` store-to-load forwarding for x24
twice per step, on top of the guest dependent load.

Text loop (46 host / 19 guest per byte): state 21 (x20 x4,
x24/x25/x27 x3, x21/x22 x2, x14/x19 x1), mem overhead 6
(1 `ldrb`, unproven), guest 19. Matmul j-loop (355/65): 37 mem
ops, 32 unproven checks, only 5 proven — x28 column loads stride
0x60 so the 64B proof window never covers the next offset, and
the 4 proof slots thrash between x27/x28 bases (x27 proof evicted
before its second `ldp`); state ~117/j (base reload per access
plus x20/x21/x22 commit/reload), mem overhead ~171/j. CRC block
(133/39): state 87 (x20/x23/x28/x16 per unrolled step: 9 state
ops per 4 guest insns), mem 9, NZCV 1 (`tst` redefines flags).

## Ranked scalar optimizations

Savings are dynamic host insns vs the totals above (vm 4.35B,
coremark ~1.62B), standalone unless noted incremental.

| # | change | vm save | coremark save | risk |
|---|---|---|---|---|
| R0 | icache hash lsl->lsr fix | 0 | 0 | trivial; general/sys indirect hits restored |
| R1 | intra-block unpinned caching x9-x12 | ~496M (11%) | ~165M (10%) | med: precise-exit commits |
| R2 | single ld/st host `[x13,x20]` reg-offset | ~304M (7%) | ~95M (6%) | low: encoding matrix |
| R3 | proof window 64->512 + slots 4->16 | ~0 | ~29M (2%, 24% of matmul) | low-med: near-end slow exits |
| R4 | budget cbz patch-out (infinite) + icache-base elim. | ~124M (3%) | ~0 | low-med: mode-switch patching |
| R5 | fallthrough/uncond. superblock merging | ~248M incr. (6%) | ~195M incr. (12%) | med-high: formation/SMC ranges |
| R6 | extra pin guest x17 in host x16 | ~62M incr. | ~39M incr. | med: temp/scratch rework |
| R7 | SMC pow2-mask check (2 vs 3) | ~62M (1%) | ~0 | med: span-change invalidation, false positives |
| R8 | indirect traces (dispatch+handler) | ~620M incr. (14%) | ~195M incr. (12%) | high: guards, duplication, SMC, budget |

R1+R2 combined: vm -18% host insns, coremark -16%, no new
control-flow machinery. That is the recommended build-8 scalar
core, with R0/R3/R4 alongside.

### R1. Intra-block unpinned-register caching

Allocate up to 3-4 of scratches x9-x12 to the hottest unpinned
regs in the block (use-count at emit time; SP eligible), load on
first use, write-allocate, commit dirty regs before the terminal
branch and in every precise-exit stub (mem fault/slow, SMC,
indirect miss, budget). Operand scratch pool shrinks accordingly
(fallback to state traffic when exhausted; DP3/CASP/pair forms
need care — CASP pairs x8/x9, x10/x11 must not collide with cache
regs). Base registers use the cached reg directly in
`load_base_x13`. Estimates: vm dispatch caches x16/x17/x18
(state 10 -> 3: commits of x14/x15/x17 at `br`), handler caches
x14 (3 -> 2: entry load + commit before store/exit): -8/op.
Coremark: text -11/byte, matmul -60/j (bases x27/x28 + x21/x22),
crc -50/node, insert inner -2/step (x24 within `0x354` only),
insert outer similar. Exactness risks: commit completeness on
every exit path (the NZCV-x17 bookkeeping problem, per reg);
faulting insn's dest must not commit, prior dirty regs must;
W-width writes zero-extend in scratch exactly as state commit
does today; writeback/pair-dest aliasing; SMC stub resume pc
state. Mitigation: single `commit_cached(e, mask)` helper used
by all stub emitters + differential full-state tests with forced
fault/SMC/budget exits mid-block. Make it always-on (tier-1)
with a config toggle for A/B, or widen the reopt trigger to
indirect/fallthrough successors — backedge-only tier-2 misses
most of the vm win. Translate-time cost is O(block x regs);
measure `translate_ns` regression.

### R2. Register-offset host addressing for single ld/st

Emit host single ld/st as `[x13, x20]` (guest addr + delta)
instead of `add x14,x13,x20; [x14]`. Saves 1 per single access,
proven or not (vm 152/iter, coremark inner 2/step, text 1/byte,
matmul 25 `ldr`/j; pairs/quad/combine/exclusive/LSE/CAS/LDAPUR/
literal unchanged — no reg-offset form or monitor semantics).
Assembler-probed encodings exist for all size/opc/V combos
(`ldr x7,[x13,x20]` f87469a7, `ldrb` 387469a7, `ldrsb` 38b469a7,
`ldr q16` 3cf469b0, …); option=LSL, S=0, Rm=x20, Rn=x13, same
size/opc/V fields as the imm12 form. Exactness: host address
identical, fault addr still x13, SMC still via x15/x13, alignment
behavior identical. Watch: `mem_prologue_proven` then emits
nothing (proof + reg-offset = addr formation only); sys mode
keeps TLB path (x14 = host page ptr, unchanged).

### R3. Wider proof window + more proof slots

`x21` limit `guest_size-512`, non-stack window hint 512, proof
records cover 512B, slots 4 -> 16 (emit-time only). Matmul x28
checks 32 -> ~4/j (-84/j); streaming/strided guests generally.
Exactness: conservative-check failure already slow-exits to
interpreter-step precisely, so semantics are unchanged; the risk
is performance cliff for accesses in the last 512B via non-stack
bases (heap top, SP-derived pointer in a GP reg) — every such
access exits to the dispatcher. Stack (rn 29/31) keeps exact
check (`add x16,x21,#512-access` fits imm12). Mitigations:
512 not 4096; count MEM_SLOW exits per block and retranslate
exact if frequent; keep small-`guest_size` fallback. Quad/combine
window hints (128/64) must be re-derived against the new limit.

### R4. Budget/icache slimming

(a) Patch indirect/PIC budget `cbz x8` to `nop` in infinite-budget
mode, restore in finite mode, via the existing `set_budget_mode`
re-patch walk (register sites like PIC budget sites; new blocks
translated mid-run get the current mode's word; SMC/flush drop
sites with the block). vm -1/op, PIC ret hit 5 -> 4. Budget
semantics unchanged (finite counting identical; infinite had no
counting to preserve). (b) Eliminate `ldur x16,[x19,#-48]`
icache-base load by allocating the icache at a fixed offset from
state and using `add x15,x19,x15,lsl#4; ldp x16,x14,[x15,#bias]`
— needs the bias to fit ldp imm7 range, so allocation layout
must place entries within +-504 of a computable base; if that
constrains the 64KiB table placement, skip (b) and keep (a).
vm icache+budget 9 -> 7/op with both. Do not simplify the hash
to `ubfx` alone: 16KiB-apart aliasing ping-pong is exactly what
the xor-fold prevents (once R0 makes it real).

### R5. Superblock merging (fallthrough + unconditional successor)

Merge a conditional branch's fallthrough successor (taken path
exits via stub with commit/`msr`) and/or an unconditional `b`
successor into the block, carrying R1 cache allocation, NZCV
x17-valid state, and range/SMC proofs across the join. Coremark
`0x354`+`0x364`: -7/step vs baseline (hop 1, NZCV 3->1, state
9->5 with x24/x17/x28 cached across the merged loop head,
commit x24/x27 at backedge). vm handler+dispatch A+B as 11
per-handler superblocks ending at `br`: -4/op incremental over
R1 (2 hops, NZCV 5->3). Risks: successor also entered from other
predecessors (keep standalone copy; code duplication), merged
guest range SMC tracking (contiguous for fallthrough; multi-range
for unconditional merge — page_refs must cover both), block-size
cap interaction (matmul 64-insn fallthrough), budget precision
(backedge/indirect counting unchanged, exit pc still precise),
formation trigger (hot fallthrough of a hot block; reopt-time
only is acceptable here since the merged block is a reopt of the
head). This is the stepping stone to R8; do it before traces.

### R6. One extra pin: guest x17 in host x16

Free x16 by moving stub/PIC/icache/SMC/bounds temps to x12
(reserve x12; operand scratches x9-x11), pin guest x17 (best
combined: vm target reg, coremark const 12; x24 pin would save
coremark 195M standalone but vm 0, x14 pin vm 248M standalone
but coremark ~5M — after R1/R5 most of those are already
captured, x17 retains the most incremental value). Trampoline
fill/spill x16 like other pins. Risks: scratch-pool shrink
interacts with R1 cache allocation and CASP pairs; every x16
temp site must be audited (exit/fault/SMC stubs, PIC tag, icache
tag, SMC span load, bounds limit add, trampoline-adjacent code).
Alternative host x8 (budget) pin in infinite mode only was
rejected: mode-switch flush/retranslate + finite-mode code
versioning costs more complexity than x16 temp rework.

### R7. SMC mask check

Replace `ldur x16,[x19,#-88]; sub x16,x15,x16; tbnz` with
`and x16,x15,#~(pow2ceil(span_end)-1); cbz x16,smc_stub`
(flag-free, -1/store). Risks are the reason it ranks low:
span_end grows at translate time, so baked masks need site
patching on span expansion or flush on pow2 crossing; rounding
span_end up creates false-positive SMC exits for stores in
`[span_end, pow2ceil)` — data commonly sits right after code,
and each false positive is a dispatcher round-trip, dwarfing
the 1-insn saving if it fires. Only with site patching + a
false-positive counter to demote. vm stores go to `r[]` at
scratch offset 0x10000, far above any rounded span, so vm gain
is real but bench-specific.

### R8. Indirect traces

Trace through predicted indirect targets with guard compares
(vm: guard op/target, fallthrough handler+dispatch; coremark
inner loop trace with cache regs live across iterations, commits
only on side exits). Incremental over R5: vm -10/op (icache 8
-> guard 2, state commits at `br` eliminated, `msr` eliminated),
coremark inner -5/step (state 5 -> 0 steady-state). Highest
complexity: trace formation/recording, side-exit precise state
(cache commits + NZCV + pc), multi-range SMC invalidation,
budget charging per trace iteration, code-cache growth,
guard-miss demotion. Defer until R1/R2/R5 land and re-profile;
they capture roughly half the trace win at a fraction of the risk.

## Rejected / deferred

- **Flag-free bounds check** (`add/orr/and/cbnz`, 6 vs `sub/cmp/
  b.hi/add` 4 + amortized `mrs`/`msr`): vm dispatch +1/op net,
  handler +2/op; coremark inner +1/step. Crc32 device regression
  already proved this direction. NZCV cost is better attacked
  via R5/R8 merging. (Latency A/B on device could revisit, but
  insn count and the crc evidence both say no.)
- **Wholesale pin remap** (e.g. x0-x9+x16-x19): already rejected
  on static evidence; dynamic data here agrees — vm needs
  x10-x13 pins, coremark needs x0/x3/x8-x13. Extra pin (R6)
  instead of swapping.
- **SP pinning**: zero hot SP traffic in both benches. Still
  attractive for call-heavy guests (fib_rec frames) via R6's
  freed register if x17 is not chosen; decide on fib_rec/qsort
  dynamic counts, not these two.
- **Known-bits/value-range mem proofs** (vm rd/rs <= 255 via
  `ubfx`, base provenance): could erase handler checks, but
  needs cross-block value tracking or guards — subsumed by R8
  traces where the assumptions become explicit guards.
- **2-way/larger icache**: vm's 11 handler targets have distinct
  indices, coremark has no indirect loop. Anti-aliasing insurance
  only, after R0.
- **RAS for ret**: PIC already at 5 (4 with R4); push cost on
  every call exceeds the saving. Unchanged from opt-analysis.

## Measurement plan

1. Ablate in order R0, R2, R1, R3, R4, then R5; config toggle
   per change, device n=5 medians, watch fib_iter/crc32/qsort
   for regressions (R1 scratch pressure, R3 near-end exits).
2. Correctness: full-state differential vs interpreter with
   forced exits at every block position class (fault, SMC,
   MEM_SLOW, budget, indirect miss) for R1/R5; encoding matrix
   probe + differential for R2 all size/opc/V; R3 accesses at
   guest_size-512..guest_size via stack and non-stack bases;
   R4 budget mode switch infinite->finite->infinite mid-run;
   R0 indirect target at guest_base+0x10000 and sys-mode ret.
3. Report host-insn dynamic estimates alongside device ratios;
   do not convert insn savings to time claims without device runs.

## Reproduce dumps

```sh
cd ~/workspace/projects/arm64-dbt
llvm-objdump-23 -d bench/build/guest/vm.elf
llvm-objdump-23 -d bench/build/guest/coremark.elf
clang --target=aarch64 -O2 -nostdlib -ffreestanding -static \
  -fno-stack-protector -fno-vectorize -I bench/host/shim \
  -I bench/include -I bench/build -I src \
  -o /tmp/dump_cache docs/opt-dumps/dump_cache.c \
  bench/src/bench_runner.c bench/src/bench_registry.c \
  bench/src/bench_fib.c bench/src/bench_sieve.c bench/src/bench_mem.c \
  bench/src/bench_matmul.c bench/src/bench_vm.c bench/src/bench_crc.c \
  bench/src/bench_qsort.c bench/src/bench_coremark.c \
  src/dbt_decode.c src/dbt_emit.c src/dbt_interp.c \
  src/dbt_runtime.c src/dbt_sys.c src/dbt_trampoline.S \
  -fuse-ld=lld -Wl,-m,aarch64elf
qemu-aarch64-static /tmp/dump_cache vm        # hex cache dump + stats
qemu-aarch64-static /tmp/dump_cache coremark
# hex -> bin, then: aarch64-linux-gnu-objdump -b binary -m aarch64 -D cache.bin
```
