# LazyDBT fib_rec / call-path deep analysis (build 9)

Read-only analysis, no `src/` edits, no IPA. Baseline: build 9 device
results (iPhone 13 Pro Max, iOS 27.2.1, n=5 medians): fib_rec
108.02 ms dbt vs 58.51 ms native = **1.85x**, blocks=13,
dispatcher=15, pic_installs=4, pic_demotions=0, pic_misses=4,
host/guest_insns (static) 12.921, spills 14 ld / 18 st sites.
Translated-code dump regenerated from the current tree with
`docs/opt-dumps/dump_cache.c` under real qemu-aarch64-static 8.2.2;
dump stats match the device profile exactly (blocks=13,
host_emitted=1150, spill_ld=14, spill_st=18, dispatcher=15), so the
counts below are the shipped build-9 codegen, not a stale snapshot.
Prior work this builds on: `docs/build8-sieve-fib-analysis.md`
(build-7 accounting, 78.5 host/call), `docs/pic-design.md`,
`docs/qsort-pic.md`, `docs/opt-analysis.md` (RAS/superblock priors).

All savings are dynamic host-instruction arithmetic (exact given the
dump); time conversions are **estimates** using the marginal rates
calibrated in build8-sieve-fib §2.3 and must be falsified on device.
Overlaps are noted; savings do not simply add.

## 1. Workload shape

Guest `fib_rec` (clang -O2 tail-loop transform, one `bl` site):
entry `stp x29,x30,[sp,#-32]! / stp x20,x19,[sp,#16] / mov x19,x0 /
cmp x0,#2 / mov x29,sp / b.hs internal`; leaf sets `x20=0`, falls to
exit; internal loops `bl fib_rec(n-1)`, `x19-=2`, `x20+=x0` while
`x19>1`; exit `add x0,x19,x20 / ldp x20,x19,[sp,#16] /
ldp x29,x30,[sp],#32 / ret`.

fib(30) x 24 reps: calls/rep C = 2*F(31)-1 = 2,692,537;
leaves L = F(31) = 1,346,269 (**50.0% of all calls**);
internal I = 1,346,268. Total calls 64,620,888.
Guest insns/call = 18.5 average. x19 = n, x20 = accumulator,
SP, x19, x20 all unpinned (state-resident); x0/x29/x30 pinned.
Frame-pair combining (build 8) and fallthrough merging are in:
entry is one merged block, return+exit is one merged block.

## 2. Per-call host accounting (build 9 steady state)

Path lengths counted from the dump (tier-2 copies, infinite budget,
PIC slot-0 hit):

| path | exec/rep | host/exec | host M/rep | share |
|---|---|---|---|---|
| entry, internal (frame pair + cmp + commits + chain b) | I | 24 | 32.3 | 20.3% |
| entry, leaf (same + x20=0 commit) | L | 26 | 35.0 | 22.0% |
| first-call block (`mov/str x20, ldr x19, sub, ldr x30, b`) | I | 6 | 8.1 | 5.1% |
| loop-call block (`ldr x19, sub, ldr x30, b`) | C-1-I | 4 | 5.4 | 3.4% |
| return-loop (`ldr/sub/ldr/add/cmp/str/str/b.hi`) | C-1-I | 8 | 10.8 | 6.8% |
| return-exit merged (return + frame pair + PIC ret) | I | 28 | 37.7 | 23.7% |
| leaf exit (frame pair + PIC ret) | L | 22 | 29.6 | 18.6% |
| **total** | | **59.0/call** | **158.9** | |

3.81B host insns total in 108.0 ms (~35M host insns/ms; native runs
18.5 guest/call in 58.5 ms). Build 7 was 78.5 host/call; frame-pair
combining + cache + merging removed ~19.5/call, device 117.1 ->
108.0 ms. The remaining tax over guest (59.0 - 18.5 = 40.5/call):

| tax | per call | where |
|---|---|---|
| frame bounds+SMC+addr+delta checks | ~13 | entry 17-host frame segment, exit 14-host; one combined check each side now |
| state loads (SP/x19/x20) | ~7 | entry 3, call-site 1, return 2, exit 3 (leaf) |
| cache commits (SP/x19/x20 stores to state) | ~5 | entry 2-3, return 2, exit 3 |
| PIC ret hit (cbz/ldr/eor/cbnz/b) | 5 | slot 0; top-level 24 rets hit slot 1 (8) |
| NZCV mrs/msr | 3 | entry mrs, exit mrs+msr |
| bl (ldr x30 literal + direct b) | ~2 | per child call |
| chain/merge branches | ~3 | entry b, call b, return b.hi |
| peephole waste (mov pairs, add x29,x11,#0, limit add) | ~4 | §3.5 |
| guest work itself | 18.5 | |

Two structural facts drive the ranking:

1. **Half of all calls are leaves that do no work**: a leaf executes
   entry 26 + exit 22 = 48 host insns to return its argument.
   Leaf paths are 40.6% of all host insns.
2. **The frame is the product**: entry+exit frame segments are
   ~31 of 59 host/call. Anything that shrinks, proves, or elides
   frame traffic beats branch micro-optimization; PIC ret (5) and
   bl (2) together are only 12% and already near their floor (§3.4).

## 3. Ranked fixes

### 3.1 Leaf fast-entry (frame-light specialization) — biggest, exactness-gated

Tier-2 clone of a hot function entry, reached by patching the
direct `bl` chain target (and PIC arm target) to a guard stub:
`cmp x0,#2 / b.hs normal_entry`, leaf path returns via the normal
PIC ret sequence. Two variants with different exactness prices:

**Variant A — frame-light (exact, recommended first).** Leaf path
still performs the guest frame stores, but as one proven sequence:
load SP once, one combined bounds+SMC interval check for
`[sp-32, sp)`, `stp x29,x30 / stp x20,x19`, then exit side reloads
nothing (values still in host regs/state), restores SP by not
committing it, PIC ret. Estimated leaf cost 26+22=48 -> ~15 host
(guard 2 + SP load/sub/check ~6 + 2 stp + PIC 5). Saves ~33/leaf
= 16.5/call average = **1.07B insns, 28% of fib host total**.
Exactness: memory image, fault PC/address (guard failure replays
normal entry, which faults precisely), SMC (interval disjoint
guard, else normal entry), NZCV (guard cmp clobbers flags the guest
`cmp x0,#2` would set anyway — but only on the leaf path where
guest NZCV after entry is exactly that cmp's result; exit NZCV must
match guest exit, which is whatever the last guest flag-setter left:
entry cmp. Reconstruct or save/restore around the guard), budget
(guard+leaf must count the same guest insns as the path it replaces,
or exclude finite budget like idioms), x29/x19/x20 guest values
unchanged on leaf exit (they are restored by guest epilogue; fast
path must simply not clobber state copies — it writes frame memory
from state values, same as guest). Generality: shape is "hot entry
whose first conditional branch reaches a no-call, no-mem (except
frame) exit" — a leaf-shape template, not fib-specific; fires on
any recursive/base-case function. Risk is template-matching scope
creep; keep v1 to the exact prologue shape above.

**Variant B — full frame elision (not exact without proof).**
Skipping the stores changes guest memory: stack below SP is
readable by later guest code, observable after return, and a store
into the code span must SMC-invalidate. Elision is only sound with
(a) a proof the frame range is dead/private (no future read can
observe it — not provable in the flat-window model in general), or
(b) lazy materialization: record pending frame writes in state,
flush before any guest mem access that could overlap, any exit to
dispatcher/interpreter, SMC check, or budget stop. (b) is a new
deferred-write subsystem whose flush points are exactly the hot
paths; estimated extra saving over A is only the 2 stp + check
(~8/leaf, 7% host) for large complexity. **Reject B for now**;
revisit only if A lands and leaves still dominate.

Time estimate (A): -28% host insns, but leaf insns are partly
latency-hidden; expect fib_rec -12..-22% time (108 -> ~85-95 ms,
1.85x -> ~1.45-1.62x). Estimate, device falsifies.

### 3.2 Pin SP / x19 / x20 (pin remap, dynamic re-measure)

State loads+commits are ~12/call. Pinning SP+x19+x20 (evicting cold
pinned x11/x13-class regs) removes most: entry loads 3->0, commits
2-3->0, call-site ldr, return ldr/str pairs, exit loads/commits.
Net ~13/call after reg-reg movs = **840M insns, 22% of host**.
Already analyzed in build8-sieve-fib §7.3 (SP safest single swap,
-7/call alone); build 8 shipped cache+combine instead and the
remap was never dynamically re-measured across benches. Cross-bench
risk is the whole question: evicting x10/x11/x13 taxes straight-line
guest code that uses them as temporaries (vm/coremark). Required
evidence before committing: dynamic unpinned-access counts per bench
for candidate evictees vs SP/x19/x20/x18, from dumps + execution
counts, all 9 benches. Overlap with 3.1: leaf-light already removes
leaf state traffic; combined saving is not 28+22%.

### 3.3 Call/return superblock (trace across bl/ret)

Merge entry+first-call and return+exit into traces so cache slots
(x11=SP, x12=x19) persist across the call boundary and chain
branches disappear: saves entry chain b, call b, return b.hi
(~3/call), boundary commits/loads (entry str SP/x19, call ldr x19,
return str pair, exit ldr pair ~6/call), first-call `mov/str x20`
via const propagation (x20=0 known, return add simplifies).
Estimated ~10/call = **646M insns, 17% of host**. Costs: trace
formation machinery (opt-analysis D-D, deferred), multi-range SMC
invalidation, mid-trace precise exit guards, budget accounting per
trace, code duplication. This is the general-purpose version of
3.1/3.2's wins and the right long-term shape, but it is the largest
implementation. Rank below 3.1 (template, contained) and 3.2
(remap, measurable) — and note 3.1+3.2 capture much of the same
traffic, shrinking the trace prize on this bench specifically;
traces still win on vm-style dispatch where no template applies.

### 3.4 RAS / return prediction — rejected again, with current numbers

PIC slot-0 ret hit is 5 host (cbz budget, ldr tag literal, eor,
cbnz, b target). A translated-code RAS must push at every bl/blr
(>=2-3 host: store return host addr + bump pointer, plus overflow
guard) and pop+compare at ret (ldr, eor, cbnz, b + budget cbz = 5).
Net: ret 5->5, bl 2->4/5. **Strictly worse.** Literal-compare ret
(compare x30 against the one known return PC) is the same 5 as PIC
slot 0. The only ret saving left is the budget cbz (3.6). Do not
build RAS. (Consistent with opt-analysis D-C rejection; PIC landing
made it worse, not better.)

### 3.5 Peephole / frame-segment cleanup — cheap, do first

Visible waste in the dump, per call:
- `mov x16,x13 / mov x11,x16` writeback-temp pair in entry (2):
  frame combine should keep new SP directly in the cache slot.
- `add x29,x11,#0` for `mov x29,sp` (1): emit mov-reg when the
  source is the cached SP slot.
- `add x16,x21,#0x20` limit materialization entry+exit (2): a
  second runtime limit register or window redefinition; reg
  pressure is the blocker (build8-sieve-fib §7.6).
- `mov x12,x23` + commit for `mov x19,x0` when x19 is cached and
  the slot is committed at block end anyway (1, partly).
Estimated ~4/call = **258M insns, 6.8% of host**, low risk, no
semantics change. Land before bigger items so their ablations are
measured against the cleaned baseline.

### 3.6 Budget cbz patching (infinite-budget contexts)

PIC ret pays `cbz x8` per return even when budget is infinite
(x8=0 sentinel). Patching the cbz to nop when the context is
infinite (and restoring on finite-budget entry) saves 1/ret =
64.6M insns, 1.7% of host. Same for indirect icache sites.
Small, mechanical, already ranked R4 in build-8 docs. Watch:
budget mode transitions must re-patch all sites (incoming-list
bookkeeping exists for chains; PIC sites need the same registry).

### 3.7 NZCV mrs/msr elimination on frame checks

3/call = 194M insns (5.1%). Entry mrs protects pre-entry NZCV for
the bounds-fault stub; exit mrs+msr protects flags across the frame
load check. Options: flag-free combined interval check for the
frame range (build8-sieve-fib §7.5 selectivity rules — frame blocks
are single-access-run, the favorable case), or cold-stub NZCV
reconstruction where the flag-setter is known. Dependency-chain
length is the crc-regression lesson: measure, do not assume.
Rank after 3.5; combine with 3.1 guard design (leaf guard has the
same NZCV question).

## 4. What not to do

- **Inline the recursion / unroll fib**: bench-fitting, no general
  mechanism; the leaf template (3.1) is the general form.
- **Frame elision without materialization** (3.1B): breaks exact
  memory semantics for ~7% extra.
- **RAS** (3.4): net-negative against PIC.
- **More PIC slots**: fib ret is monomorphic in practice (slot 0 =
  recursive return, 64.6M hits; slot 1 = 24 top-level). Bimorphic
  already covers qsort shape. No evidence for wider.
- **bl budget checks**: direct bl currently pays no budget insn
  (budget counted at indirect/backedge); adding symmetry would
  cost, not save. Finite-budget exactness is preserved by ret-side
  counting; verify in test matrix, do not "fix" by adding checks.

## 5. Test matrix (per fix, differential vs interpreter oracle)

Common: full state + memory compare (idiom_diff style), checksums,
unit+smoke+harness+fuzz+kernels gate, device n=5 medians vs
build-9 baseline (108.02 ms / 1.85x), pic counters unchanged
(installs 4, demotions 0).

- **3.1 leaf fast-entry**: leaf/internal boundary n=0,1,2,3;
  SP at window top (size-16), SP below base, SP unaligned, frame
  straddling guest end (fault PC = first stp, SP writeback not
  committed), frame overlapping code span (SMC invalidation, then
  re-execution), guard-fail replay bit-identical, NZCV live-in
  across call and at leaf exit, finite budget (must not fast-path
  or must count exactly), x19/x20/x29/x30 values after leaf return,
  stack memory image after leaf return (frame stores present),
  deep recursion alternating leaf/internal, SMC of the entry block
  itself (guard stub invalidation), tier-1 entry still correct
  before reopt.
- **3.2 pin remap**: all 9 benches dynamic counts before/after;
  guests using evicted regs as hot temporaries; SP operand forms
  (add/sub/cmp sp, ldr/str [sp], writeback, sp as data Rt/Rn);
  system mode unaffected (EL0-only pin audit); trampoline
  fill/spill symmetry.
- **3.3 superblock**: mid-trace fault/SMC/budget exit precise PC +
  state, trace invalidation by SMC in any covered range, guard
  failure at every internal branch, recursion depth (trace entered
  from trace), code-cache flush with live traces.
- **3.5/3.6/3.7**: dump-diff assertions (waste sequences absent),
  budget finite<->infinite transitions mid-run, NZCV edge offsets
  for flag-free check (0, span_end-1, span_end, size-32, size-31,
  size, addr<base) vs interpreter.

## 6. Recommended order

1. **3.5 peephole cleanup** (~4/call, days-scale, cleans baseline).
2. **3.1A leaf frame-light template** (16.5/call equiv, contained,
   exact) with the §5 matrix.
3. **3.2 pin-remap dynamic measurement**, then SP-only swap if the
   cross-bench numbers support it; x19/x20 only with evidence.
4. **3.6 budget cbz patching + 3.7 flag-free frame check** as
   independent ablations.
5. **3.3 superblocks** as the general mechanism once templates and
   pinning have taken the contained wins (re-rank then; vm may
   justify it sooner than fib_rec does).

Stacked estimate if 1+2+3(SP)+4 land with overlaps discounted:
59 -> ~38-42 host/call, fib_rec 1.85x -> ~1.3-1.45x. **Estimate
only** — each step ships on its own device A/B or it does not ship.

## 7. Reproduce

```sh
cd ~/workspace/projects/arm64-dbt
# guest: llvm-objdump-23 -d bench/build/guest/fib_rec.elf (fib_rec 0x314)
# translated dump: build docs/opt-dumps/dump_cache.c per
# docs/build8-sieve-fib-analysis.md §9, then:
qemu-aarch64-static /tmp/dump_cache fib_rec   # hex cache + stats
# hex -> bin -> aarch64-linux-gnu-objdump -b binary -m aarch64 -D
# hot paths: entry 0x7b0, first-call 0x710, return-exit 0xa40,
# leaf exit 0x920, loop-call 0xc80 (offsets in this dump)
```
