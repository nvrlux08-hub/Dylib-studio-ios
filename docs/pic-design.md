# LazyDBT ret/blr PIC design (build 7 lane, analysis/prototype only)

Scope: detailed implementable design for a per-site monomorphic
polymorphic-inline-cache (PIC) for guest `ret`/`blr` in EL0, plus the
indirect-branch slimming bundle. No `src/` edits in this lane.
Prototype: `docs/pic-prototype/pic_proto.c` (host-runnable encoding /
patching / policy harness, `PIC PROTO PASS`) and
`docs/pic-prototype/pic_stub.s` (assembler cross-check of stub words).

Baseline: build 6 on-device (iPhone, iOS 27.2.1): fib_rec 2.44x
native (146.21 ms), vm 2.53x (253.89 ms), qsort 1.33x, geomean
2.07x over the original eight. All savings below are **estimates**
from dynamic instruction counts, to be falsified by device rerun.

## 0. Critical correction to the earlier estimate

`docs/opt-analysis.md` proposed "demote to icache permanently after
2 distinct targets". That policy would destroy the fib_rec win:

- `fib_rec` guest code (compiler loop-transformed) has ONE recursive
  `bl` (return PC `0x340`) plus the top-level call from
  `bench_run_fib_rec` (return PC `0x2d0`). The single `ret` site
  (`0x35c`) therefore sees target A=0x340 for 64,620,864 returns and
  target B=0x2d0 for exactly 24 returns (once per rep).
- Demote-on-second-target: arms on A, hits for one rep, misses on B,
  demotes forever. 23 of 24 reps run at today's icache cost.
  Saving shrinks from ~517M host insns to ~22M. Negligible.
- `qsort_rec` has the identical shape (one recursive call site +
  top-level caller), as does most real recursive code: a return site
  is *effectively* monomorphic with a rare second target.

Conclusion: the demote policy, not the stub shape, is the design
risk. Section 4 gives a replace-on-rare-miss policy (and a bimorphic
variant) that keeps the fib/qsort pattern armed. Any implementation
that demotes on the second distinct target must not ship.

## 1. Current sequence (build 6, EL0)

Body (`K_BR_BLR_RET`, `src/dbt_emit.c`): snapshot target to x13
(1 `mov`, ret always pays it since target is host x30), `blr` writes
guest x30 (1 `ldr` literal, both designs pay), `b` to indirect stub.
Stub: optional `msr nzcv,x17` (only when host NZCV invalid), budget
check in x8, then icache check
`eor/ubfm/ldur/add/ldp/orr/eor/cbnz/br` (9).

Executed host insns, ret, host NZCV valid:

| path | infinite budget | finite budget |
|---|---|---|
| current icache hit | 12 (mov+b+cbz+9) | 14 (cbz,sub,cbnz) |
| current, NZCV restore needed | 13 | 15 |
| PIC hit (this design) | **5** | **7** |
| PIC hit, NZCV restore needed | 6 | 8 |
| bimorphic PIC hit-1 / hit-2 | 5 / 8 | 7 / 10 |
| demoted (slimmed icache, sec. 7) | 9 | 11 |

PIC hit = `cbz x8` (budget) + `ldr x15,[lit]` + `eor x15,x15,Rt` +
`cbz x15,hit` + `b target_block`. All flag-free; guest NZCV in host
flags (or restored by the optional leading `msr`) is preserved into
the target block exactly as today.

## 2. Stub layout

Emitted inline at the terminal branch site (no body->stub hop),
cold bodies out of line with the other stubs. `Rt` = host register
holding the guest target (ret: x30; blr: pinned reg, scratch from
`src_reg` for unpinned, or x13 snapshot for `blr x30`).

```
        [msr nzcv,x17]        ; only if !host_valid at emit time
        cbz  x8, .Lcheck      ; infinite budget
        sub  x8, x8, #1
        cbnz x8, .Lcheck
        b    .Lbudget_exit    ; cold
.Lcheck:                      ; PATCHABLE word 1 (demote)
        ldr  x15, .Ltarget_pc ; cached guest PC literal
        eor  x15, x15, Rt
        cbz  x15, .Lhit
        b    .Lmiss           ; cold
.Lhit:                        ; PATCHABLE word 2 (arm/disarm)
        b    .Ltarget_block   ; direct branch, imm26 range-checked
        .balign 8
.Ltarget_pc:
        .quad -1              ; sentinel; patched to cached guest PC
; cold bodies:
.Lbudget_exit: mov x13,Rt ; existing budget-exit body (exit_pc=target)
.Lmiss:        mov x13,Rt ; PIC-miss dispatcher exit (sec. 5)
```

Notes:

- Budget is counted **before** the compare, exactly as today: every
  indirect branch decrements finite budget, hit or miss, so indirect
  loops stay bounded and budget-exhaustion `exit_pc` = target with
  the branch not yet taken. For `blr`, guest x30 is written before
  the budget check (as today), so a budget exit observes the return
  address already committed and `pc` = target: preserve this order.
- `Rt` is not modified on the hit path. `x15` is the only scratch
  clobbered (already a stub temp). `x13` is written only on cold
  paths, where the existing miss/budget bodies expect it.
- `blr x30`: snapshot to x13 first (Rt=x13), then write return addr
  to x30, then PIC sequence compares x13. `blr xzr` / ret with
  rn=31: Rt=xzr, target 0, compare misses (cached PC is a valid
  aligned guest PC or sentinel -1), dispatcher faults precisely.
  Never arm target 0/invalid/misaligned.
- Literal load range is +-1 MiB from the stub: literal lives in the
  same block, always in range. Hit branch is `b` imm26 (+-128 MiB):
  arm only if target block is in range of the patch site, else leave
  unarmed/demote to icache (code caches >128 MiB do not exist in
  current embedders, but the check is one comparison at arm time).
- One indirect terminal per block today (`has_indirect` singular in
  the emitter), so one PIC per block. If superblocks later add
  multiple indirect sites per block, `dbt_pic` becomes an array
  keyed by site index; the miss exit already carries a site id
  (sec. 5) to allow that.

## 3. Data structures

```c
typedef enum { PIC_UNARMED, PIC_ARMED, PIC_DEMOTED } dbt_pic_state;
typedef struct dbt_pic {
    dbt_block *owner;        /* block containing the site */
    dbt_block *target;       /* armed target block, else NULL */
    uint64_t   target_pc;    /* cached guest PC (valid when ARMED;
                                retained after SMC disarm for rearm) */
    uint64_t   site_pc;      /* guest PC of ret/blr */
    uint32_t  *check_site;   /* exec-view ptr: ldr word (demote patch) */
    uint32_t  *hit_site;     /* exec-view ptr: b word (arm patch) */
    uint64_t  *literal;      /* exec-view ptr: cached-PC literal */
    uint32_t   check_orig;   /* original ldr word (restore) */
    dbt_pic_state state;
    unsigned   rapid_misses; /* alternating-miss detector */
    uint64_t   last_miss_ns; /* dispatcher clock at last miss */
    struct dbt_pic *next_in, *prev_in; /* target's incoming PIC list */
} dbt_pic;
```

- `dbt_block` gains `dbt_pic pic; bool has_pic;` (owner side) and
  `dbt_pic *incoming_pic;` (target side, mirroring `incoming` for
  direct-chain exits). Reuse the incoming-list pattern exactly:
  `dbt_block_free` unarms every incoming PIC before freeing, and
  unlinks its own PIC from its target. This single rule covers SMC
  invalidation, tier-2 re-optimization (target freed + retranslated),
  and flush (all blocks freed / cache reset: also reset PIC state
  with the block).
- Emitter result gains PIC site offsets (check/hit/literal word
  indices + site_pc + kind ret/blr) alongside `exits[]`; runtime
  materializes exec-view pointers at install like `patch_site`.
- Stats (dispatcher-side, exact, zero hot-path cost):
  `pic_arms, pic_replaces, pic_demotes, pic_misses, pic_disarms_smc`.
  PIC **hits** are not counted in speed builds (counting taxes the
  path being optimized); provide a `DBT_PROFILE` build variant that
  emits a counter increment in the stub for measurement runs, and
  label hit counts as profile-build-only in results. This matches
  the existing `chain_hits` honesty rule.

## 4. Arm / replace / demote policy

Dispatcher handles PIC misses (sec. 5). Hits never exit.

```
on PIC miss(target_pc, target_block or invalid):
  if state == DEMOTED: fill icache; enter target via dispatcher
  if target invalid/misaligned/out-of-range:
      do not arm, do not demote; precise fault at target (as today)
  if state == UNARMED:
      arm(target); enter target
  if target_pc == cached target_pc:      # rearm after SMC disarm
      arm(target_block); enter target
  # distinct target while ARMED:
  dt = now_ns - last_miss_ns
  if dt < RAPID_NS (default 50 us): rapid_misses++
  else: rapid_misses = 0
  if rapid_misses >= 4: demote()         # truly polymorphic site
  else: replace(target)                  # rare second target:
                                         # fib top-level return, etc.
  last_miss_ns = now_ns
```

Rationale: hits are invisible to the dispatcher, so miss *rate*
cannot be measured directly; miss *spacing* is the proxy, and it is
economically sound. Alternating A/B targets miss back-to-back
(microseconds apart, dispatcher exit+entry dominates) and demote
after 4 rapid misses, bounding worst-case cost to 4 dispatcher exits
plus today's icache cost thereafter. A rare second target (fib
top-level return, ~6 ms after the previous miss at build-6 speed)
replaces the cached target; the next internal return misses once
and replaces back: 48 dispatcher misses total across 24 reps,
64.6M hits. If callees do >50 us of work between alternating
returns, each dispatcher miss (~100s of ns) is noise against that
work, so not demoting is also correct.

Clock requirement: uses `cfg.now_ns` (already present for
translation timing). If the embedder provides no clock, do **not**
fall back to demote-on-second-target (sec. 0); use the bimorphic
variant (sec. 8) or leave PIC disabled. Thresholds (50 us, 4) are
tunables to A/B on device; report arms/replaces/demotes per bench
so the policy is auditable from results.

Demote action: patch check word to `b icache_check_only` (budget
already counted in the PIC sequence, so the demoted path must enter
the icache stub *after* its budget check — split the existing
indirect stub into counted entry and check-only entry), fill icache
for the current target, state=DEMOTED for the block's lifetime.
Owner retranslation (SMC/tier-2) creates a fresh PIC; that is the
only un-demote path, which is correct: new code, new evidence.

## 5. Miss exit and dispatcher handling

New internal kind `DBT_KIND_PIC_MISS` (next free 0x106):
`exit_pc` = target guest PC, `fault_addr` = owner block guest PC,
`trap_insn` = site kind (0=ret, 1=blr) | site index << 8. Cold miss
body: `mov x13,Rt` (skip if Rt==x13), store exit_pc/fault_addr/kind,
branch to exit trampoline — same shape as today's indirect miss.

Dispatcher: look up owner by `fault_addr` (generation-guarded like
direct exits: if translation of the target flushed the cache, owner
may be stale — check generation before touching the PIC, else treat
as plain indirect miss). Resolve/translate target; invalid target
faults precisely at `pc=target` with no PIC state change. Valid
target: apply sec. 4 policy, patch via sec. 6, fill icache as well
(other sites/blocks may reach the same target), continue dispatch
into the target block.

## 6. Patching via the rw alias

All writes go through `code_write_ptr(ctx, exec_ptr)` with the
existing `code_writable` toggle and `code_flush_range` on the
**execute-view** address, exactly like `dbt_chain_exit`. Order is
chosen so every intermediate state is safe if execution somehow
resumed mid-patch (it cannot in the current contract — patching
happens in the dispatcher while no block of this ctx executes — but
the order is free):

1. Arm/replace: hit word := `b miss` (safe state), flush 4 B;
   literal := target_pc, flush 8 B; hit word := `b target_block`,
   flush 4 B.
2. Disarm (target invalidated): hit word := `b miss`, flush;
   literal := -1, flush. State -> UNARMED, retain target_pc.
3. Demote: check word := `b icache_check_only`, flush. Literal and
   hit word become dead; leave them (owner free/retranslate resets).

The literal is read by `ldr` through the execute view; the rw alias
is the same physical pages, so data coherence needs no extra work
beyond the icache flushes above (same assumption direct chaining
already makes). Literal must never be executed: it sits after the
hit branch with alignment padding, reachable only by fallthrough
from the hit `b`, which always branches.

Threading: one ctx per guest thread/vCPU, own code cache; peer-vCPU
SMC invalidation is applied by the owning thread at dispatcher loop
top (existing pending queue), so PIC patching never races execution
of the same ctx. Embedders must not call invalidate/flush from
another thread while the ctx runs — already the documented contract
for chaining; PIC adds no new requirement.

## 7. Indirect slimming bundle (stackable, mainly vm)

For `br` (vm dispatch: 11-target polymorphic, PIC useless) and
demoted sites, slim today's icache stub by 3:

1. Inline the icache check at the terminal site; drop body->stub `b`.
2. Hash from the target register directly; drop `mov x13` snapshot
   except `blr x30` (and cold miss/budget bodies materialize x13).
3. Plain tag (guest_pc, no `|1`) with empty entries preset to a
   shared miss trampoline host pointer; drop `orr #1`. Empty-tag
   safety: tag 0 must never match a real target — guest PC 0 is a
   possible branch target in EL0 blobs, so preset empty entries to
   tag=~0 instead and keep the compare exact; host pointer preset
   is then belt-and-braces, not load-bearing.

Result: vm `br` 14 -> 11 host insns infinite-budget (analysis
counted 14 incl. snapshot+hop; recount at implementation against
the emitted stub and report the delta from dumps, not from here).
Demoted PIC path enters this slimmed check after its budget count:
9 host insns infinite (budget cbz + demote b + 7 check/br) vs 12
today — demotion is not a penalty box.

System mode: PIC v1 was EL0-only. **EL1 PIC landed 2026-12-23**
(Arch iteration 3): sys br/blr/ret emit the same bimorphic slots,
slot-1 miss falls through to the inline class-checked icache, and
the dispatcher arms slots ONLY for high-VA (TTBR1/global-class)
targets -- exact-pc compare is then ASID-independent, no inline
class compare needed. Low-VA targets are never armed (same VA,
other ASID = other code); they keep the icache path. SMC/TLBI
freeing the target unpatches via the incoming list. Motivation:
52.7M kernel indirect exits in one Arch boot leg (4096-entry sys
icache thrash on the kernel working set).

## 8. Bimorphic variant (fallback / A/B candidate)

Two literals, two hit branches: hit-1 = 5, hit-2 = 8 host insns
infinite-budget (second compare falls through). Arms first target
in slot 1, second distinct in slot 2, third distinct demotes (or
replaces slot 2). No clock needed; fib/qsort pattern hits slot 1
~always. Costs +3 words code size and a second incoming-list link.
Recommend: implement monomorphic+replace first (simpler, hit path
identical for the dominant target), A/B bimorphic only if device
results show replace-miss or threshold sensitivity. If `now_ns` is
unavailable in an embedder, bimorphic is the correct fallback, not
demote-on-second-target.

## 9. Expected savings (estimates, dynamic insn math)

| bench | indirect events | design | host insns saved | est. ratio |
|---|---|---|---|---|
| fib_rec | 64.62M ret (64.62M hit-able) | PIC 12->5 | ~452M (7/ret; 8 if NZCV-restore counted) | 2.44 -> ~2.0 |
| vm | 66M br dispatch | slimming -3 | ~198M | 2.53 -> ~2.4 |
| qsort | ~75k ret (12.5k calls/rep x6) | PIC | ~0.5M | ~1.33, noise |
| coremark | call count unmeasured | PIC | formula: 7 x ret count | measure first |
| memcpy/matmul/sieve/crc/fib_iter | O(1) ret | — | ~0 | unchanged |

Geomean effect of fib+vm alone: 2.07 -> ~2.00. PIC is necessary
but not sufficient for the <1.8x target; NEON idioms
(memcpy/matmul/sieve) and crc regression fix carry the rest.
Dependency-chain note: PIC hit is ldr->eor->cbz->b (load-use
latency on the critical path); icache hit is ldp->eor->cbnz->br
with hash computation in parallel. Insn-count savings may
overstate cycle savings if the literal load misses L1 (it should
stay hot: same cache line as the stub). Device rerun decides;
report fib_rec median/min/variance per build-7 methodology.

## 10. Targeted test matrix

Correctness (differential vs interpreter, full state, not checksum
only), each as guest asm/C guests in the harness:

1. Monomorphic ret loop (single caller) — arm, hit, exact regs/NZCV.
2. Fib pattern: hot target A + rare target B x reps — replaces, no
   demote, exact result; assert stats replaces=2/rep-1, demotes=0.
3. Alternating A/B ret (two callers in a tight loop) — demotes
   after threshold, then icache path exact; bounded dispatcher exits.
4. Polymorphic blr through function-pointer table (3+ targets).
5. `blr x30`, `blr xzr`, `ret` with rn!=30, ret to misaligned /
   out-of-range / sentinel-valued target — precise fault, no arm.
6. SMC: rewrite target block code after arming — disarm, retranslate,
   rearm same PC, new code executes; rewrite owner block (the ret
   itself) — PIC unlinked, no stale branch.
7. Tier-2 reopt of target and of owner while armed.
8. Code-cache flush while armed; first miss after flush rearms.
9. Finite budget: exact exhaustion on PIC hit path, miss path, and
   demoted path; budget exit_pc/state precise; resume completes.
10. NZCV: flags live across ret/blr hit, miss, demote, budget exit
    (both host_valid and x17-valid emit shapes).
11. Deep recursion (stack depth >> block count) + tail-call chains.
12. blr target in unpinned reg (x19) and pinned reg; target reg
    preserved on hit; guest x30 semantics on blr budget exit.
13. Hit branch out of imm26 range (synthetic code-cache layout in
    unit test): arm refused, icache path taken, no corruption.
14. System mode: PIC not emitted; sys icache behavior unchanged
    (existing kernel suite green).
15. Multi-ctx: two contexts, same guest code, independent PICs;
    peer SMC invalidation disarms only the owning ctx's PIC.

Measurement: per-bench arms/replaces/demotes/misses in results;
ablation toggles (PIC off / mono / bimorphic / slimming off) for
device A/B; fib_rec + vm median/min/variance over repeated runs;
no geomean claim from a single run.

## 11. Implementation order (for the core owner)

1. Emitter: PIC stub emission for EL0 ret/blr + check-only icache
   entry split + slimming bundle behind config toggles.
2. Runtime: `dbt_pic` lifecycle, incoming list, miss kind,
   arm/replace/demote, patch helpers via rw alias.
3. Unit tests: stub word encodings (prototype vectors), patch
   order, policy state machine (prototype traces), range refusal.
4. Harness guests: matrix sec. 10 items 1-12; full suite green.
5. Device A/B: PIC off vs mono vs mono+slimming; ingest history;
   only then consider bimorphic/sys extension.

Prototype validation already done: stub encodings match assembler
output word-for-word (`cbz x8,+4`=b4000088, `ldr x15,[pc,#24]`=
580000cf, `eor x15,x15,x30`=ca1e01ef, `cbz x15,+2`=b400004f);
policy harness passes fib trace (1 arm, 47 replaces, 0 demotes),
alternating trace (demotes), SMC rearm trace.
