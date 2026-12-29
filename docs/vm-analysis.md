# LazyDBT vm deep analysis (build 9, worst scalar bench)

Scope: read-only analysis, no `src/` edits, no IPA. Scalar round-2 lane
owns codegen; this doc is its vm evidence pack. Baseline device
(build 9, iPhone 13 Pro Max / iOS 27.2.1, n=5 medians,
`bench/results-build9-2026-12-23.txt`): **vm 2.02x native
(195.29 vs 96.65 ms)**, worst scalar bench (fib_rec 1.85x, sieve
1.66x, coremark 1.62x). Build 7 was 2.28x / 227.47 ms; build 8
1.97x / 214.52 ms (native session slower). Dumps in
`docs/vm-dumps/` (guest disasm, full host cache disasm, block map)
from the `docs/opt-dumps/dump_cache.c` harness + a block-map print,
built against the current tree (`src/dbt_emit.c` md5 `3cb2f738…`)
and run under real qemu-aarch64 8.2.2. Dump stats match the build-9
device profile exactly (blocks=26, dispatcher=35, indirect=12,
host_emitted=3828, mem_checks=63, mem_proven=36, smc_checks=29,
spill_ld/st=36/60, reopt=4), so the dumped code is build-9 codegen.
Dynamic counts are analytic: executed-path word counts from the dump
x exact program shape (2M iters x 31 ops = 62M dispatches; mix
ADD6 XOR5 AND4 MUL3 SUB3 OR3 SHL2 LOAD2 STORE2 DECJNZ1).
**All savings below are host-insn estimates, not time claims** —
device rerun falsifies. Conversion evidence so far: build7->9 host
insns/iter -11.2% (2176->1933, below) converted to device vm
-14.1% (227.47->195.29 ms), i.e. roughly 1:1 or slightly better,
because vm overhead is mostly independent L1 state/check traffic
that overlaps well (host IPC ~6.1 vs native ~3.6 at 3.23 GHz).

## Where build 8/9 left vm

Landed since the build-8 analysis (`docs/build8-vm-coremark-analysis.md`):
R0 icache hash fix, R1 intra-block caching (top-2 unpinned, host
x11/x12), R2 register-offset `[x13,x20]` single ld/st, R5
fallthrough merging (dispatch A+B is now one block; SUB handler
merged with dispatch). Not landed: R3 proof window, R4 budget/icache
slimming, R6 extra pin, R7 SMC mask, R8 traces.

Executed path per op now: **dispatch 41 host / 13 guest** +
**handler 17-23 host / 4-6 guest** = **1933 host vs 556 guest
insns/iter (3.48x), 62.4 host/op, 3.87B host total** (build 7:
2176/iter, 3.89x; the earlier doc's 559 guest/iter recounts to 556).

Dispatch block (guest 0x3f4, opt-2, host 7104; SUB variant at host
8976 is the same 41 with x14 cached in x12 instead of x18):

```
add x13,x23,w3,sxtw#2        ; prog[pc] addr
sub x15,x13,x22; mrs x17,nzcv; cmp x15,x21; b.hi slow
ldr w7,[x13,x20]             ; insn
and w6,w7,#0xff; cmp w6,#10; b.hi halt
and x9,x7,#0xff; str x9,[x19,#128]     ; x16 op: re-extract + commit
ubfx x6,x7,#8,#8                       ; x12 rd (pinned)
ubfx x9,x7,#16,#8; str x9,[x19,#112]   ; x14 rs commit
add x11,x22,#0x3e4                     ; x17 handler base (cached x11)
ldr x9,[x19,#128]; add x13,x4,x9       ; table addr: reload op
sub/mrs/cmp/b.hi; ldrb w12,[x13,x20]   ; x18 offset (cached x12)
add x11,x11,x12,lsl#2                  ; x17 target
asr w9,w7,#24; str x9,[x19,#120]       ; x15 imm commit
add w3,w3,#1; msr nzcv,x17
str x11,[x19,#136]; str x12,[x19,#144] ; x17/x18 commits at br
cbz x8,icache                          ; budget (infinite: taken)
eor/ubfx/ldur/add/ldp/eor/cbnz; br x14 ; icache hit = 8
```

Handler example ADD (guest 0x488, host 7520; 22 host / 5 guest):
`ldr x11,[state x14]` (rs), addr+`sub/mrs/cmp/b.hi`+`ldr x7`
(r[rs]), addr+`sub/cmp/b.hi`+`ldr x11` (r[rd] into cached x14),
`add x7`, addr again + proven `str x7`, SMC
`sub x15/ldur/sub/tbnz` (4), `str x11,[state x14]` commit,
`msr nzcv,x17`, direct-chained `b dispatch`. LOAD/STORE 23,
SHL/DECJNZ 17, SUB 19 (no `b`, merged dispatch follows).

Categories per iteration (31 ops; overlaps noted, +-1%):

| category | host/iter | share | build-7 share |
|---|---|---|---|
| guest-equivalent ops | 556 | 29% | 26% |
| mem addr+check+SMC overhead | ~651 | 34% | 37% |
| unpinned state traffic | ~231 | 12% | 18% |
| indirect icache (8) + budget cbz (1) | 279 | 14% | 13% |
| NZCV mrs/msr | 154 | 8% | 7% |
| decode duplication + handler-base adr | 62 | 3% | (in guest) |

Mem detail/iter: 152 accesses, 125 unproven checks
(`sub/cmp/b.hi` each), 27 proven (handler stores), 31 SMC checks
at 4 host each = 124. Dispatch alone is 1271/1933 = **66% of all
host insns**; handlers 662. Any vm fix that doesn't touch dispatch
is capped at ~1/3. State traffic is now dominated by dispatch
commits: 5 stores + 1 reload per op (x16/x14/x15/x17/x18), of
which only x14 (every handler) and x15 (SHL/DECJNZ/MOVI, 4/31 ops)
are ever read by the handler; x16/x17/x18 are dead after the `br`
except for precise-trap state.

## Ranked fixes (estimates, standalone unless noted)

Savings vs 1933 host/iter. Device conversion assumed ~1:1 from the
build7->9 evidence; label every number estimate until rerun.

| # | change | save/iter | % | risk |
|---|---|---|---|---|
| V1 | decode reorder: table addr from w6, commit x16 from x6 | 62 | 3.2% | low |
| V2 | commit pairing (stp x14/x15, stp x16/x17) | 62 | 3.2% | low |
| V3 | budget cbz patch-out (R4a) + icache-base elim (R4b) | 62 | 3.2% | low-med |
| V4 | handler address CSE (same r[rd] addr 2-3x) | ~31 | 1.6% | low |
| V5 | SMC-disjoint proof for proven stores | up to 124 | 6.4% | med |
| V6 | range/masked-index bounds proof (handler + table) | up to ~280 | 14% | med-high |
| V7 | extra pin guest x14 in host x16 (R6 variant) | ~93 | 4.8% | med |
| V8 | dispatch+handler traces / superblocks (R8) | ~450-560 incr. | 23-29% | high |

Cheap bundle V1+V2+V3+V4 = ~217/iter (**-11% host insns, est.
vm ~195 -> ~173 ms, ~1.79x**) with no new control-flow machinery.
V5+V6 on top reaches est. ~1.45-1.55x. V8 is the only route
toward ~1.3x and should wait until the cheap bundle is measured.

### V1. Decode reorder (kill op re-extract + reload)

Dispatch extracts op twice (`and w6` for the range cmp, `and x9`
for x16) then reloads x16 from state for the table address.
Reorder: `and w6,w7,#0xff; cmp w6,#10; b.hi; add x13,x4,w6,uxtw;
str x6,[x19,#128]` (x6 zero-extended op at that point, before
`ubfx x6` overwrites it with rd) — assembler-probed encodings
(`add x13,x4,w6,uxtw` = `8b26408d`). Saves `and x9` + `ldr x9`
= 2/op. General form: emitter CSE for repeated extract of the
same field + commit-from-live-scratch instead of store/reload;
the narrow version is a peephole on `and`+state-store+reload of
an unpinned reg within a block. Exactness: x16 state value
identical (zero-extended byte), fault order unchanged (table
access still after the same checks; the x16 commit moves before
the table bounds check — on that fault, guest x16 must already
hold op, which it now does; verify against interpreter oracle
with a faulting table access).

### V2. Commit pairing

Adjacent state commits pair into `stp`: x14/x15 (offsets 112/120),
x16/x17 (128/136) — probed `stp x9,x10,[x19,#112]` = `a9072a69`.
Dispatch commits 5 stores -> 3 (2 stp + x18 str), saving 2/op.
General: commit_cached + terminal-commit emitters sort dirty regs
and pair adjacent state slots (also helps coremark/fib_rec exit
commits). Exactness: same values, same order relative to the
terminal branch; trap stubs unchanged. Watch scratch pairing:
values must be in two host regs simultaneously (dispatch has
x9/x11/x12 live; x14/x15 commits currently go through x9
sequentially, so pairing needs one extra live scratch — x10 is
free in dispatch).

### V3. Budget/icache slimming (R4, unchanged from build-8 doc)

(a) Patch indirect/PIC budget `cbz x8` to `nop` in infinite-budget
mode via `set_budget_mode` re-patch walk: -1/op, PIC ret hit
5->4. (b) Icache-base elimination (`ldur x16,[x19,#-48]` ->
fixed-offset `add/ldp` from state): -1/op if table placement
fits ldp imm7 bias. vm indirect 9 -> 7/op with both. Risks as
documented in build-8 analysis R4 (mode-switch patching, layout
constraint). Do not simplify the hash: xor-fold prevents
16KiB-apart aliasing ping-pong.

### V4. Handler address CSE

ADD-class handlers compute `add x13,x5,w6,uxtw#3` (r[rd] addr)
twice (load + proven store) and the store's `sub x15` SMC prep
recomputes from it. Cache the guest address in a scratch across
the ALU op (x10 free; x13 itself is reused for r[rs] first —
reorder r[rd] load first or park addr in x10): -1/handler for
ALU/SHL/DECJNZ classes (~27/31 ops). General emitter CSE for
identical address formation within a block, invalidated by any
write to base/index regs. Exactness: address value identical;
proof/SMC keys unchanged.

### V5. SMC-disjoint proof for proven stores

Every handler store pays 4 host (`sub x15,x13,x22; ldur
x16,[x19,#-88]; sub x16,x15,x16; tbnz`) = 124/iter, even though
the store address was just bounds-proven and r[]/data[] sit far
above the code span. Extend the proof record: if the proven
range is disjoint from the SMC span at emit time, skip the check;
invalidate/patch those sites when the span grows into the range
(span growth already walks blocks via `dbt_update_smc_span`).
Fallback R7 mask form (2/store, saves 62) if site patching is
too invasive — but false-positive SMC exits for data right after
code make R7 strictly worse than V5 where V5 applies. Exactness
risk is the whole game: a missed span-growth invalidation is a
silent SMC correctness bug. Mitigation: proof records carry the
span generation; differential SMC tests with span growth after
proof emission (store into newly-translated page via proven
address). Estimated save assumes all 31 handler stores prove
disjoint (r[] on stack, data[] in scratch — both >> span end
0x598; generally true for heap/stack stores, false for stores
into low guest memory, which keep the check).

### V6. Range/masked-index bounds proof

125 unproven checks/iter, but most indices are provably bounded:
handler r[] index is rd/rs, both `ubfx #8` fields (<=255, offset
<=2040); data[] index is `and #0x3ff` (<=1023, offset <=8184);
dispatch table index op<=10 is proven by the dominating guest
`cmp/b.hi`. A value-range proof (known-bits from ubfx/and/cmp
dominance + base-range record: base in-window with >= max-offset
margin, guarded once per block entry or proven from base
provenance) could erase: handler checks 63/iter and dispatch
table check 31/iter, at 3 host each = up to 282/iter, plus most
handler NZCV mrs/msr (61/iter) once no flag-clobbering cmp
remains in the handler. This is the largest non-trace win and
the most general (interpreters, jump tables, masked ring
buffers). Risks: range tracking across blocks (rd/rs written in
dispatch, read in handler — needs either cross-block range
records keyed by guest reg with invalidation on write, or a
guard at handler entry: `cmp w6,#255; b.hi slow` is 2 host to
save 6-9, still net positive and much simpler); base margin
guard must be precise on fault (slow-exit to interpreter step,
exact fault addr preserved); SP-derived base (r[] = guest SP)
margin fails near window top — guard handles it. Start with
the guard form for masked indices (`and #imm` immediately
dominating the access, same block: LOAD/STORE data[] and
dispatch table), measure, then cross-block ubfx ranges.

### V7. Extra pin: guest x14 in host x16

Build-8 doc ranked x17 pin for combined vm/coremark value; for
vm alone x14 is better: dispatch commit str gone, handler
ldr+commit gone = ~3/op = 93/iter (x17 pin saves only the
dispatch commit, 31/iter; coremark prefers x17=const 12).
Conflict is real: one freed register, two benches want different
guests. Options: pin x14 and accept coremark unchanged (its
x17 traffic was partly captured by R1/R5 already), or make the
pin choice per-ctx config and A/B on device across benches.
Temp/scratch rework as in R6 (x16 sites: exit/fault/SMC stubs,
PIC tag, icache tag, SMC span, bounds add). Decide on combined
geomean, not vm alone.

### V8. Dispatch+handler traces (R8, deferred)

Trace through the `br` with a target/op guard, handler+dispatch
fused, x14/x15/x16/x17/x18 live in host regs across iterations,
commits only on side exits. Incremental over V1-V7: icache
8->guard ~2, dispatch commits 3->0, NZCV 5/op->~2, handler-base
adr + table ldrb absorbed into guard. Est. -14 to -18/op.
Highest complexity (formation, side-exit precise state,
multi-range SMC, budget charging, guard-miss demotion, code
growth: 11 handler traces x dispatch copy). The vm op sequence
is a fixed 31-op cycle, so a whole-cycle trace would guard once
per op on prog pc/op and run ~556 guest insns per trace entry —
but general guests won't be that regular; build the general
mechanism, not a vm-shaped special case. Defer until V1-V6 are
measured; they capture roughly half the trace win.

## Rejected / deferred for vm

- **Proof window widening (R3)**: vm indices vary per access;
  window/slot widening saves ~0 here (still useful for
  coremark matmul/strided guests).
- **Flag-free bounds check**: dispatch table check is the one
  place guest flags are dead, but flag-free form is 4 host vs
  `sub/mrs/cmp/b.hi` 4 — saves only the later `msr`, and the
  crc32 latency lesson says don't lengthen the serial chain
  into a dependent load (`ldrb` feeds target computation).
  V6 removing the check entirely dominates it.
- **Dead-commit elimination without traces**: x16/x17/x18
  commits look dead but precise-trap state requires them;
  reconstructing in trap stubs (x17=target, x18=offset,
  x16=op) is possible only if values survive in reserved host
  regs across the `br`, which is V8 register allocation by
  another name.
- **11-way PIC / target table for `br`**: compare chain loses
  to icache at 11 targets; a DBT-owned host-target table keyed
  by op requires knowing op is the key (guest-specific) or
  guarding guest table contents (SMC page already tracked, but
  key derivation is not general). Icache hit at 8 (6 after V3)
  is already the general answer.
- **SP pinning**: zero hot SP traffic in vm (r[] base x11 is
  pinned guest reg holding SP value, accesses are indexed).
- **Handler superblocks without dispatch fusion**: handlers
  already direct-chain back to dispatch (1 host `b`); merging
  handler+dispatch per handler (11 copies) is V8-lite — saves
  the `b` + NZCV msr/mrs pair (~3/op) at 11x dispatch code
  duplication. Only as a stepping stone if V8 formation reuses it.

## Measurement plan

1. Ablate V1, V2, V4 (low risk, one IPA), then V3, V5, V6-guard
   form; config toggle per change where feasible, device n=5
   medians vs build-9 frozen vm 195.29 ms / geomean-8 1.1574x.
   Watch coremark (V2/V5/V7 interactions), crc32 (any check-form
   change), qsort (V3 budget patching vs PIC).
2. Correctness: full-state differential vs interpreter with
   forced exits at dispatch/handler positions (table-access
   fault for V1, SMC span growth for V5, masked-index at window
   edge for V6, budget mode switch for V3); idiom_diff +
   harness + kernels gate unchanged.
3. Report dynamic host-insn estimates alongside device ratios;
   no insn-to-time conversion claims without the rerun.

## Reproduce

```sh
cd ~/workspace/projects/arm64-dbt
# build dump harness per docs/build8-vm-coremark-analysis.md recipe,
# run: qemu-aarch64-static /tmp/dump_cache vm
# dumps saved: docs/vm-dumps/{guest-vm,host-vm,block-map}.txt
llvm-objdump-23 -d bench/build/guest/vm.elf   # dispatch 0x3f4, handlers 0x3e4-0x4ec
```
