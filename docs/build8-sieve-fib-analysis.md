# LazyDBT build 8 scalar lane: sieve + fib_rec hot-loop analysis

Read-only analysis, no `src/` edits. Baseline: build-7 device results
(iPhone, iOS 27.2.1, medians of n=5: sieve 72.40 ms / 1.73x native,
fib_rec 117.12 ms / 1.99x) plus translated-code dumps from the tree
as of 2026-12-22 ~21:46 UTC (bimorphic PIC already in tree; PIC is
owned by the qsort lane and is **not** proposed on here — ret cost is
counted as-is). Guest: `bench/build/guest/{sieve,fib_rec}.elf`
(clang -O2, `-fno-vectorize`), guest_base `0x10000000`, guest_size
16 MiB (pow2), infinite budget, scratch at guest+0x10000, SP at
guest+size-16.

**Concurrent-work note:** while this analysis ran, an intra-block
register-cache lane landed in `src/dbt_emit.c` (host x11/x12 slots,
top-2 unpinned regs per block, commit at terminals/stubs). Dumps and
counts below are the pre-cache snapshot unless stated; §6 quantifies
what that cache does to these two benches (short version: almost
nothing on sieve, insn-neutral but load-port-positive on fib_rec).
Rankings in §7 are therefore *beyond* the cache.

Method: guest disassembly (`llvm-objdump-23`), translated cache dump
via `docs/opt-dumps/dump_cache.c` built against current `src/` and
run under `qemu-aarch64-static` (stats/checksums real, no timing),
hot blocks identified by guest-PC literals in exit stubs and chain
targets, dynamic counts computed exactly from the algorithms
(sieve mark/scan counts by simulation; fib call counts closed-form).
Host-insn savings are exact arithmetic; time estimates are ranges
calibrated in §2.3 and must be falsified on device.

Register map reminder: guest x0-x5 -> host x23-x28, x6-x13 -> host
x0-x7, x29/x30 -> host x29/x30 (pinned across chained blocks);
guest x14-x28 + SP state-resident via scratches. Runtime: host x19 =
state*, x20 = host-guest delta, x21 = guest_size-64, x22 =
guest_base, x8 = budget, x13 = guest addr, x14 = host addr, x15 =
bounds offset, x16 = stub/SMC temp, x17 = saved NZCV.

## 1. Sieve: guest and translated hot loops

`SIEVE_N=4,000,000`, `SIEVE_REPS=6`. Compiler shape
(`bench_run_sieve`, guest PCs are blob offsets):

- x0 = array base (pinned, host x23), x2 = i (x25), x3 = j / temp
  (x26), x9 = N (host x3), x12 = 1 (host x6), x1 = 2i+1 (x24),
  x18 = i*i (unpinned), x17 = count (unpinned), x16 = weighted
  (unpinned), x13/x14/x15 = mix constants (x13 pinned, x14/x15 not).

### 1.1 Mark loop (the hot loop)

Guest, block at `0x2e4` (entry from `0x2e0: mov w3,w18` once per
prime p<2000):

```asm
2e4: strb w12, [x0, x3]     ; is_composite[j] = 1
2e8: add  x3, x3, x2        ; j += i   (variable stride = prime)
2ec: cmp  x3, x9            ; j < N ?
2f0: b.lo 2e4
```

Translated steady state (tier-2 copy, cache offset 0xdc0 in the
dump; backedge `b.lo` direct-chained to itself, infinite budget so
no budget stub):

```asm
add  x13, x23, x26          ; guest addr = base + j
sub  x15, x13, x22          ; offset = addr - guest_base
mrs  x17, nzcv              ; save guest NZCV before bounds cmp
cmp  x15, x21               ; offset vs guest_size-64 (64B window)
b.hi slow_stub              ; conservative -> interp-step one insn
add  x14, x13, x20          ; host addr = guest + delta
strb w6, [x14]              ; the actual store
ldur x16, [x19, #-88]       ; SMC span-end offset
sub  x16, x15, x16
tbnz x16, #63, smc_stub     ; offset < span_end -> SMC exit
add  x26, x26, x25          ; guest add
cmp  x26, x3                ; guest cmp (host x3 = guest x9 = N)
b.lo mark_block             ; direct chain
```

**13 host insns per mark byte for 4 guest insns.** Tax = 9:
address formation 1 (`add x13`), bounds 4 (`sub/mrs/cmp/b.hi`),
delta 1 (`add x14`), SMC 3 (`ldur/sub/tbnz`). No unpinned/SP state
traffic at all — every operand is pinned. NZCV: 1 `mrs` per mark,
0 `msr` (the guest `cmp` at loop end redefines flags; the `mrs`
exists only so a bounds-slow/SMC exit exposes precise pre-store
NZCV, which is the previous iteration's `cmp` result).

### 1.2 Scan + increment loops

Guest scan block `0x2bc`, increment block `0x2a4`:

```asm
2bc: ldrb w3, [x0, x2]      ; is_composite[i]
2c0: cbnz w3, 2a4           ; composite -> increment
     ; fallthrough to prime block 0x2c4
2a4: add  x2, x2, #1        ; i++
2a8: add  x3, x1, #2
2ac: add  w18, w18, w1      ; i*i maintained incrementally
2b0: cmp  x2, x9
2b4: mov  x1, x3
2b8: b.eq done              ; fallthrough -> scan
```

Translated scan (9 host, 10 on prime fallthrough):

```asm
add x13, x23, x25 / sub x15, x13, x22 / mrs x17, nzcv /
cmp x15, x21 / b.hi slow / add x14, x13, x20 / ldrb w26, [x14] /
msr nzcv, x17 / cbnz w26, incr_block   ; + b prime_block if prime
```

Tax 7 over 2 guest: addr 1, bounds 4, delta 1, `msr` 1. The `msr`
is emitted at `cbnz` (`nzcv_ensure_host`) to keep the exit
direct-chainable and the block-boundary invariant "host NZCV =
guest NZCV", even though `cbnz` does not consume flags and the
increment block's `cmp` redefines them before any use.

Translated increment (9 host for 6 guest):

```asm
add x25, x25, #1 / add x26, x24, #2 /
ldr x9, [x19, #144]         ; guest x18 from state
add w10, w9, w24 / str x10, [x19, #144]   ; x18 commit
cmp x25, x3 / mov x24, x26 / b.eq done / b scan_block
```

Tax 3: x18 state load+store (2) and the fallthrough-exit `b` (1;
the fallthrough patch word, chained to the scan block).

### 1.3 Prime block and zero loop

Prime block `0x2c4` (7 guest: `mul/add x17/madd x16/mul w4/cmp/
ccmp/b.hi`) translates to 12 host (+1 fallthrough `b` to mark-entry
for p<2000). State traffic: x17 load+store+load (3), x16
load+store (2) — the only place intra-block caching helps sieve
(-1, §6).

Zero loop `0x284` (`subs x16 / strb wzr,[x17],#1 / b.ne`, x16/x17
unpinned) is already a tier-2 NEON fill idiom: guard once per rep,
`st1 {v16-v19.2d},[x14],#64 / sub / cbnz` = 3 host per 64 B, scalar
tail <64 B. ~1.13M host insns total; not a target.

## 2. Sieve dynamic accounting

Exact counts (simulated): marks/rep = 8,892,904 (sum over 303
primes p<2000 of floor((N-1-p²)/p)+1), scan iterations/rep =
3,999,998, primes < N = 283,146/rep.

| loop | executions (x6 reps) | host/exec | host total | guest/exec |
|---|---|---|---|---|
| mark | 53,357,424 | 13 | 693.6M | 4 |
| scan | 23,999,988 | 9 (+1 prime) | 217.7M | 2 |
| increment | 23,999,988 | 9 | 216.0M | 6 |
| prime | 1,698,876 | 12 | 20.4M | 7 |
| zero idiom | 6 reps | — | 1.1M | — |
| **total** | | | **≈1,149M** | ≈417M |

DBT 72.4 ms => ~15.9 host GIPS average; native ~417M guest insns
in 41.8 ms (~10 GIPS; native zero loop vectorizes). Overhead is
~732M host insns, decomposed:

| tax | per exec | dynamic |
|---|---|---|
| mark bounds (`sub/mrs/cmp/b.hi`) | 4/mark | 213M |
| mark SMC (`ldur/sub/tbnz`) | 3/mark | 160M |
| mark addr+delta | 2/mark | 107M |
| scan bounds+addr+delta+`msr` | 7/iter | 168M |
| incr x18 state + fallthrough `b` | 3/iter | 72M |
| prime state (x16/x17) | 5/prime | 8.5M |

State traffic by register (dynamic): **x18: 48.0M** state ops
(load+store per scan iteration — the single biggest unpinned cost,
but one RMW per block entry, so intra-block caching cannot help);
x17: 5.1M; x16: 3.4M; x14/x15: per-rep only; SP: 0 hot.
NZCV: `mrs` 53.4M (mark) + 24.0M (scan), `msr` 24.0M (scan).
Stack mem ops: 0 hot. Bounds checks executed: 53.4M + 24.0M;
SMC checks: 53.4M. All pass (array is in-window, far above the
code span at guest+0..~0x2f4; scratch at +0x10000).

### 2.1 Why the proof cache never hits here

`mem_proven=0` for sieve (build-7 profile and dump agree). Three
independent reasons, each sufficient:

1. **Proofs are intra-block only** (`emit` memset per block in
   `dbt_emit_block`). Mark, scan blocks each contain exactly one
   memory access, so there is no second access in the block to
   prove. The proof recorded after the mark store dies at the
   backedge.
2. **Key includes the index register** `(base=x0, index=x3,
   option, shift)` and the interval is in offset space of the
   expression `x0+x3`. The recorded interval is `[0,64)` (64B
   conservative window). Even if proofs survived the backedge,
   `add x3,x3,x2` is a write to the index register:
   `note_write` invalidates any slot whose base or index is
   written. Variable stride is exactly the case the keying cannot
   express: the *address* moves by a runtime stride, so an
   offset-space interval says nothing about the next address.
3. Same for scan (`x0+x2`, x2 written in the increment block).

An absolute-address window cache (remember `[lo,hi)` proven,
check next addr inside) would hit only when stride < window:
marks with p<64 are ~2/3 of marks, but the check itself
(load lo/hi, two compares, branch) costs ~4-5 to save bounds+SMC
7, and misses pay both. Whole-range hoisting (§7.2) is the right
shape; per-access proof caching is not.

### 2.2 What the checks are buying

Bounds: conservative 64B-window check (`offset <= size-64`), failure
exits to interpreter slow-step for precise fault/last-64B semantics.
SMC: flag-free prefix-span check (`offset < span_end`), failure
exits to dispatcher, which invalidates overlapping blocks (or
resumes if false positive below `smc_lo`). Both are exactness
machinery; any hoisting must preserve fault PC/address, NZCV,
partial-store, and SMC-invalidation semantics (§7).

### 2.3 Insn-to-time calibration

Extra host insns are partly hidden under native latency (wide
issue, independent checks). Two device data points:
PIC ret 12->5 saved 7 x 64.6M = 452M insns, fib_rec
146.2->117.1 ms (-29 ms, ~15.6M insns/ms marginal, branch-critical
path). NEON zero idiom removed ~400M insns from sieve,
93.3->72.4 ms (-21 ms, ~19M/ms). Average throughput is
15.9M/ms (sieve) but fib_rec averages 43M/ms (5.07B host insns /
117 ms) because native fib is latency-bound and DBT check insns
fill issue slots. Time estimates below use insn savings as the
primary number and give time as a discounted range; treat any
single-number ms claim as unproven until device A/B.

## 3. fib_rec: guest and translated frame/call

Compiler-transformed recursion (one `bl` site, loop over
n, n-2, n-4...): `fib_rec` at guest `0x314`, called from
`0x2cc` (return `0x2d0`) and recursively `0x33c` (return `0x340`).
fib(30) x 24 reps: calls/rep C = 2*F(31)-1 = 2,692,537, leaves
L = F(31) = 1,346,269, internal I = 1,346,268. Total calls
64,620,888. x19 = n (unpinned), x20 = accumulator (unpinned),
x0 = arg/return (pinned host x23), x29/x30 pinned.

Guest blocks:

```asm
314: stp x29, x30, [sp, #-32]!   ; entry block (6 guest)
318: stp x20, x19, [sp, #16]
31c: mov x19, x0
320: cmp x0, #2
324: mov x29, sp
328: b.hs 334                    ; internal
32c: mov x20, xzr                ; leaf block, b 350
334: mov x20, xzr                ; internal block (3 guest)
338: sub x0, x19, #1             ; loop-call block (2 guest)
33c: bl 314
340: sub x19, x19, #2            ; return block (5 guest)
344: add x20, x0, x20
348: cmp x19, #1
34c: b.hi 338
350: add x0, x19, x20            ; exit block (4 guest)
354: ldp x20, x19, [sp, #16]
358: ldp x29, x30, [sp], #32
35c: ret
```

Translated entry block: **33 host** for 6 guest. First `stp`
(14 host): `ldr x13,[x19,#248]` (SP from state), `sub x12,x13,#32`
(writeback value), `sub x13,x13,#32` (addr), `sub x15,x13,x22`,
`mrs x17,nzcv`, `add x16,x21,#48` (limit = size-16, materialized
per stack access — see below), `cmp x15,x16`, `b.hi slow`,
`add x14,x13,x20`, `stp x29,x30,[x14]`, `str x12,[x19,#248]`
(SP commit), SMC `ldur/sub/tbnz`. Second `stp` (13 host):
`ldr` SP again, `add x13,#16`, `ldr x9,[x19,#160]` (x20),
`ldr x10,[x19,#152]` (x19), bounds 4, delta, `stp`, SMC 3.
Then `mov x9,x23 / str x9,[x19,#152]` (x19=n commit), `cmp x23,#2`,
`ldr x9,[x19,#248] / add x29,x9,#0` (SP loaded a third time),
`b.hs`.

Translated exit block: **29 host** for 4 guest: `ldr` x19, `ldr`
x20, `add x23` (3); first `ldp` 11 host (SP load, addr, bounds
incl. second `mrs`, delta, `ldp`, store x20, store x19 to state);
second `ldp` 10 host (SP load again, addr, bounds, delta, `ldp`,
SP commit, `msr nzcv,x17`); ret PIC slot-0 hit 5
(`cbz x8 / ldr x16,[lit] / eor / cbnz / b target`).

Other blocks: internal 6 host (`mov/str x20, ldr x19, sub x23,
ldr x30,[lit], b`), loop-call 4 (`ldr x19, sub, ldr lit, b`),
return 9-10 (`ldr x19, sub, str x19, ldr x20, add, str x20,
ldr x19, cmp, b.hi` + fallthrough `b`), leaf 4 (entry fallthrough
`b` + `mov/str x20, b`).

Note the stack-access window: `mem_window_hint = access` (16) for
rn=29/31, so the conservative check is exact-access
(`offset <= size-16`) and the limit `x21+48` is materialized with
an `add` on **every** stack access. This is deliberate: with a 64B
window, frames within 64B of guest end (SP starts at size-16)
would slow-exit to the interpreter on every shallow call. The
price is +1 insn/access forever to protect the top-of-stack case.

Proof cache here: `mem_proven=1` static (one site in the whole
bench). Entry second `stp` is not proven: first check records
range `[-32,-16)` relative to old SP (window=access=16), then
writeback `note_write(31)` invalidates slots keyed on SP anyway.
Exit second `ldp` similarly rechecked. SMC proof also misses
(interval recorded `[-32,32)` relative to old SP, invalidated by
writeback; second access offset +16 relative to new SP).

## 4. fib_rec dynamic accounting

Per rep (x24 for totals):

| block | executions | host/exec | guest/exec |
|---|---|---|---|
| entry | C = 2,692,537 | 33 | 6 |
| exit (incl. PIC ret 5) | C | 29 | 4 |
| leaf extra | L = 1,346,269 | 4 | 2 |
| internal (first call) | I = 1,346,268 | 6 | 3 |
| return | C-1 | 9 (+1 fallthrough x I) | 5 |
| loop-call | C-1-I = 1,346,268 | 4 | 2 |
| **total/rep** | | **211.4M host** | **49.8M guest** |

**78.5 host insns/call vs 18.5 guest.** Total 5.07B host insns in
117.1 ms. Tax decomposition per call (average):

| tax | per call | notes |
|---|---|---|
| stack bounds checks | 16 | 4 accesses x (`sub/add-limit/cmp/b.hi`) |
| stack SMC checks | 6 | 2 stores x 3 |
| stack addr formation | 9 | SP load + add/sub per access |
| delta adds | 4 | `add x14,x13,x20` x4 |
| SP state loads/commits | 5 loads + 2 commits | entry loads SP 3x, exit 2x |
| x19 state ops | ~8 | entry 2, call-site 1, return 3, exit 2 |
| x20 state ops | ~5.5 | entry 1, internal/leaf 0.5, return 2, exit 2 |
| NZCV `mrs`/`msr` | 3 | entry `mrs`, exit `mrs`+`msr` |
| `bl` (ldr lit + b) | ~2 | per call |
| ret PIC hit | 5 | counted, not proposed on |
| fallthrough `b`s | ~1 | leaf/return-exit |

Stack segment alone (entry 27 + exit 21 = 48 host) implements 4
guest mem ops. Bounds+SMC+addr+delta = 35 of the 78.5.

## 5. Cross-cutting observations

1. **Single-access blocks dominate both benches.** Mark, scan,
   entry/exit stack pairs: every hot memory access pays full
   bounds (+SMC) because proofs cannot cross block boundaries and
   index-write invalidation kills stride loops. The proof machinery
   earns ~nothing here (`mem_proven` sieve 0, fib 1 static); quad
   combine and idiom guards are where checking is amortized today.
2. **NZCV save/restore is per-access-block, not per-flag-use.**
   Mark `mrs` 53M, scan `mrs`+`msr` 48M, fib 3/call = 194M, all
   to preserve flags that are dead in the guest program at that
   point but observable on precise exits.
3. **Unpinned cost is cross-block, not intra-block.** Sieve x18
   (48M ops) and fib x19/x20/SP (~20.5/call) are each touched
   once or twice per block but live across blocks/calls. Anything
   that resets at block boundaries cannot capture them.
4. **Address formation is 2-3 insns/access** (`add` guest addr,
   `sub` offset, `add` delta) because base/index/SP are guest
   values and no host pointer is carried across iterations.

## 6. Effect of the landing intra-block cache on these benches

Measured by rebuilding the dump harness against the tree with the
cache (x11/x12 slots, top-2 unpinned with >=2 uses, commit at
terminals and in fault/SMC/slow stubs):

- Sieve: mark/scan unchanged (no unpinned operands). Increment:
  x18 cached but load+commit = same 2 state ops. Prime: 13 -> 12
  host (x17 second load eliminated). Dynamic saving ~1.7M insns
  total. **Sieve will not move measurably from the cache.**
- fib_rec: entry 33 -> 34 host (SP+x19 cached; state loads 5->3
  but +2 `mov`s and terminal commits), exit 29 -> 29 (slots go to
  x19/x20 on a uses tie, SP not cached), return 9 -> 9 (loads
  3->2). Net dynamic host insns ≈ +1/call, state **loads**
  ≈ -3/call. Whether that is a time win depends on load-port
  pressure vs mov issue; device A/B will tell. Static spill counts
  drop (spill_ld 26->13) but that metric no longer counts cache
  loads/commits — do not read it as dynamic savings.
- Tuning notes if it stays: tie-break SP above x19/x20 (exit block
  would cache SP: loads 2->1); profitability gate — caching a reg
  whose uses are one load + one commit is insn-neutral at best and
  adds movs when the slot is also a writeback temp victim
  (slot 1 flush on writeback). Require >=3 uses or an RMW+reuse
  pattern, or measure first.

## 7. Ranked scalar optimizations (beyond cache, no PIC changes)

Savings are dynamic host insns; time ranges discounted per §2.3.
Overlaps are noted — savings do not simply add.

### 7.1 Frame-pair combine: prologue/epilogue quad generalization [fib, all call-heavy guests]

Extend tier-2 quad combining (`emit_quad_ldst`, currently mode-2
pairs only, no writeback) to the frame patterns:

- `stp a,b,[rn,#-32]!` + `stp c,d,[rn,#16]` (contiguous 32B frame)
- `ldp c,d,[rn,#16]` + `ldp a,b,[rn],#32`

One bounds check (window 32, limit `x21+32`), one SMC check
(stores), one SP load, one SP commit, both pairs from `x14`/`x14+16`.
Entry stack segment 27 -> 15 host, exit 21 -> 15. **-18/call =
-1.16B insns (23% of fib host total).** Also fires on every
32B-frame function in real guests; larger frames with contiguous
saved-reg pairs at `[sp,#off]`/`[sp,#off+16]` already combine via
existing quad when both are mode-2.

Exactness risks (the work is here, not the matching):
- Fault precision: combined check failure must replay the first
  pair alone (bounds + SMC + SP writeback commit) and then fault/
  slow at the second insn, exactly as uncombined. Existing type-2
  combine-fault stub replays a single access; it needs a pair
  variant (rt/rt2, access 16, writeback commit ordering: guest SP
  updates after first `stp` even if second faults).
- SMC: both stores execute before the single SMC check, resume PC
  after second insn (quad precedent). If first store overwrites
  code, second guest insn still executes from its translated
  block — same semantics as quad today; dispatcher invalidates
  before any re-execution of overwritten code.
- Aliasing: rt/rt2 = rn (SP as data), rt = rt2, load dest = rn
  writeback conflict (existing `dst_reg_scratch` cases), x29/x30
  pairs. Restrict first version: rn=31, no rt=31, load dests
  distinct and != 31.
- Conservative window: check exact 32B (limit size-32) so
  top-of-stack frames do not slow-exit; failure goes to replay
  stub, not plain mem-slow, or shallow-call performance regresses
  catastrophically (the reason for exact-access stack windows).
- Tier-2 only (hot blocks), EL0 only, wrap-mask excluded, like
  quad. Entry/exit blocks are backedge/call targets; reopt trigger
  already retranslates hot loop heads — verify fib entry/exit
  blocks actually reach tier 2 (they are reached via `bl` chain /
  PIC, not only backedges; dump shows tier-2 copies exist).

Cheaper 60% version if combine-fault work is too much: proof
widening + SP-delta proof survival. First entry check uses window
32, record `[-32,0)`; on writeback by known delta, shift proof
intervals keyed on that reg instead of invalidating; second `stp`
(offset 16, in `[0,32)` rel new SP) is bounds+SMC proven.
Saves 7/entry, no fault-replay change. Exit side does not work
symmetrically (first `ldp` at +16 cannot prove `[0,16)` below it
without an extra base check). Total -7/call vs -18.

Time estimate: insns -23%, but check insns are independent and
partly hidden; expect -8..-18% fib_rec time. Falsify on device.

### 7.2 Strided-store loop: whole-range proof hoisting (mark idiom) [sieve]

Tier-2 template for the self-loop block shape: single reg-offset
store `strb Rt,[Rb,Ri]`, `add Ri,Ri,Rs`, `cmp Ri,Rlim`, `b.lo`
backedge, all regs pinned/distinct, Rt/Rb/Rs/Rlim loop-invariant.
Emit like NEON idioms: guard once, fast loop, scalar copy as
fallback/tail (reuse `idiom_fail` plumbing). Guard (flag-free or
NZCV saved once): stride > 0, index0 < limit, no wrap
(limit + stride does not overflow; index/limit bounded by the
range check below), whole range `[Rb+index0, Rb+limit)` inside
guest window (idiom_guard_range) and disjoint from SMC span
(idiom_guard_smc, exact interval, not prefix false-positive).
Fast loop with host-pointer induction (host base+index0+delta in
x14, stride in its pinned reg):

```asm
fast: strb wRt, [x14]
      add  x14, x14, xStride
      add  xIndex, xIndex, xStride
      cmp  xIndex, xLimit
      b.lo fast
```

**13 -> 5 host/mark, -8 x 53.4M = -427M insns (37% of sieve host
total).** Guest state exact at exit: index = first value >= limit,
NZCV from final `cmp`, all other regs untouched. Guard failure =
zero partial effects, scalar copy replays with exact fault/SMC/
NZCV behavior. Finite budget: exclude (guard `cbnz x8` to scalar),
like NEON idioms. Entry from dispatcher at loop head (budget/SMC
resume) re-runs guard — correct, just slower; internal backedge
jumps to fast loop head past the guard.

Risks: template generality vs bench-fitting (keep it shape-based:
any byte/half/word store, any pinned regs, stride reg or imm);
wrap/overflow guard completeness (index sequence must stay in
`[index0, limit+stride)` without 64-bit wrap — require
`limit <= UINT64_MAX - stride` and range check on
`[Rb+index0, Rb+limit)` with overflow-checked address arithmetic,
or restrict index0/limit/stride < guest_size and Rb in-window,
which covers array loops and is simpler to prove); SMC span can
grow between guard and later iterations? No — span changes only
in dispatcher, and fast loop never exits to dispatcher except via
loop exit; but a store in the fast loop cannot hit code because
guard proved the whole range disjoint from the span at guard
time, and no new blocks are translated while running. Budget
exactness excluded as above. Self-modifying stride/limit/base
regs excluded by template (only index written in loop).

Generalization path: same guard machinery for strided load loops
and unit-stride scan loops (§7.4), and for `add Ri,Ri,#imm`
variants. This is the single biggest sieve win available without
vectorizing the mark loop (stride makes NEON scatter inapplicable
anyway).

Time estimate: sieve host 1,149M -> 722M; at observed marginal
rates expect 72 ms -> ~46-52 ms (1.73x -> ~1.15-1.25x). The
remaining tax is then scan+increment.

### 7.3 Cross-block pinning: SP and/or x19/x20 (pin remap re-measure) [fib, sieve x18]

The unpinned costs that matter are cross-block: fib SP 7/call,
x19 ~8/call, x20 ~5.5/call; sieve x18 2/scan-iter = 48M.
Options:

a) **Pin remap**: swap cold pinned guest regs for hot unpinned.
   Candidates to evict: x13 (host x7; sieve mix constant per rep,
   fib unused), x11 (host x5; sieve prime `ccmp` operand 1.7M
   exec, fib unused), x10 (host x4; sieve rep counter). Candidates
   to pin: SP, x19, x20 (fib -20.5/call state ops, minus a few
   movs: `mov x19,x0`, `mov x29,sp` become reg-reg), or x18
   (sieve -48M, memcpy also uses x18 unpinned; matmul x19).
   DESIGN.md records pinning x19-x22 measured worse than x6-x13
   on static count in Phase 2 (pre-idiom, pre-cache, static not
   dynamic). That measurement should be redone dynamically per
   bench before committing: the bench suite now has idioms
   removing memcpy/matmul spill sensitivity, and call-heavy
   benches (fib_rec, qsort, coremark) favor callee-saved + SP.
   Risk: real guests use x9-x15 as hot temporaries in straight-line
   code; evicting x10/x11/x13 taxes those. SP is the safest single
   swap (accessed by every frame/local access in real code, never
   a compiler temp): **pin SP instead of x13** = fib -7/call,
   sieve 0, frames everywhere gain. Trampoline fill/spill count
   unchanged (swap), but every SP operand path (`src_reg`/
   `dst_reg` sp_ok, `load_base_x13` rn=31, `commit_writeback`,
   add/sub sp imm, cmp sp) must route to the pinned reg; system
   mode SP banks stay state-resident (EL0-only pin, sys emitter
   must not use it — audit `e->sys` paths).
b) **Extended pins in x11/x12**: conflicts with the landing
   intra-block cache which owns those slots; do not stack both
   without a unified design.
c) **Inter-block cache with commit-on-exit**: keep x18/x19/x20/SP
   in scratches across chained blocks, commit in exit/fault/SMC/
   budget stubs. This is pinning with extra bookkeeping and
   block-boundary versioning (successor must agree on slot
   assignment or commit/reload at edges — fib entry->internal->
   return->exit would need consistent assignment across the call
   graph, i.e. a global assignment = pin remap). Not recommended
   as a separate mechanism.

Overlap with §7.1: frame combine already removes ~4 SP state ops/
call; combined + SP/x19/x20 pinning stack segment is 25 host vs
48 today (not 48-18-20.5). Rank pinning after combine, measure
incrementally.

### 7.4 Scan+increment: superblock / range-hoisted scan [sieve]

Scan+increment tax is 10/iter (168M + 72M). Whole-range guard for
`[x0+2, x0+N)` plus host-pointer induction and x18 in a register
would take composite iteration from 18 host to ~7
(`ldrb/cbnz/add ptr/add i/add x18/cmp/b` shape), saving
~6-8/iter = 144-192M insns. But the prime path exits mid-loop
and re-enters at increment, and x1/x18 must be exact at prime
exit (they are derivable from i: x1=2i+1, x18=i², but a general
template cannot know that). Realistic shapes:

- Trace/superblock merging scan+increment with internal backedge
  past a whole-range guard, prime exit to existing prime block
  with state committed (x18 commit on prime exit only, 283k/rep),
  re-entry at increment scalar block. Requires trace formation
  machinery (deferred in opt-analysis D-D) or a scan-loop template
  as specific as §7.2 but with a conditional exit — more exactness
  surface (NZCV at prime exit, x3 temp value, budget).
- Cheaper partials: (i) fallthrough-`b` elimination by layout
  (place scan block after increment fallthrough in tier-2 reopt,
  or duplicate scan head at increment fallthrough): -1/iter =
  -24M, low risk, also helps leaf/return fallthroughs in fib
  (~1/call). (ii) Flag-free bounds check (§7.5): -1/scan-iter.
  (iii) x18 pinning (§7.3): -2/iter. Stacked partials: -4/iter =
  -96M without trace machinery.

Rank below §7.2/7.1; revisit if sieve still matters after mark
idiom lands (scan+increment becomes the dominant tax then).

### 7.5 Flag-free bounds / combined bounds+SMC interval check [sieve, fib NZCV]

Current store check sequence (mark): `sub` offset, `mrs`, `cmp`,
`b.hi`, store, `ldur` span-end, `sub`, `tbnz` = 7 check insns
(+addr/delta). Two flag-free replacements, both exact for
guest_size < 2^63 and span_end <= size-64 (else fall back):

- Loads: `sub x15,addr,base / sub x16,x21,x15 / orr x16,x16,x15 /
  tbnz x16,#63,slow`. Pass iff offset <= size-64 (sign analysis:
  offset>limit<2^63 makes the subtraction negative; offset>=2^63
  sets the orr sign bit). 3 check insns vs `cmp/b.hi` 2, but no
  `mrs`/`msr` around it. Scan: 9 -> 8 host, -24M insns and
  -48M NZCV ops. Mark is a store, see next.
- Stores (combined interval): fast path iff
  `span_end <= offset <= size-64`:
  `sub x15,addr,base / ldur x16,span_end / sub x16,x15,x16 /
  sub x17?,...` — needs a second temp for `(size-64)-offset`;
  temps available are x15/x16 plus scratches x9-x12 (allocatable
  in mem prologue? currently hard-coded; audit). Sequence:
  `sub` offset, `ldur`, `sub a=offset-span_end`, `sub b=x21-offset`,
  `orr`, `tbnz` = 6 vs 7 today, no `mrs`. Cold stub rechecks to
  distinguish SMC hit (`lo<=offset<span_end`: SMC exit, resume
  next), false positive (`offset<lo`, in bounds: resume next
  inline, saving today's dispatcher round-trip), bounds slow
  (interp-step), each with precise PC/NZCV (host NZCV untouched,
  so no restore needed). Mark: 13 -> 12 host, -53M insns,
  -53M `mrs`.

Selectivity is essential: build-7 crc regression showed flag-free
checks lose when NZCV is live across multiple accesses and
mrs/msr amortize (crc: 2 loads/iter, live flags). Apply flag-free
only when the block has a single mem access with no NZCV consumer
after it (mark, scan), or NZCV is dead-after; keep cmp form for
multi-access runs (fib entry/exit: flag-free there is insn-neutral
+2 check -2 NZCV, dependency chain longer — skip). Emitter needs
mem-run/NZCV-use lookahead beyond current `live_after` bool.

Risk: sign-trick proof must be machine-checked against edge
offsets (0, span_end-1, span_end, size-64, size-63, size,
2^63, 2^64-1, addr<base) in unit tests vs interpreter; span_end
runtime value changes as blocks translate — combined check reads
it fresh per access (`ldur`), width condition span_end<=size-64
must be revalidated when span grows (dispatcher updates slot;
emitter baked the sequence, so if span_end exceeds size-64 the
fast interval is empty and every store cold-exits — correct but
slow; add dispatcher-side guard/flush if that ever occurs, code
span is bounded by guest code size in practice).

### 7.6 Smaller items

- **Limit materialization** (`add x16,x21,#48` per stack access,
  4/call fib): frame combine halves it. Window-64 stack checks
  would remove it but slow-exit top frames (rejected above).
  Redefining x21 to size-16 breaks mark/scan `cmp` (would need
  `sub`). A second runtime limit reg needs a free host reg —
  none without evicting a temp (x15/x16 audit is the same work
  as §7.5 temps).
- **SMC span-end `ldur` per store** (53M sieve, 2/call fib):
  hoisting into a reserved reg has the same reg-pressure problem;
  combined interval check (§7.5) still loads it. It is an L1 load
  from state prefix, likely dual-issues; low priority alone.
- **Addr formation folding**: mark/scan `add` guest addr + `sub`
  offset + `add` delta. Subsumed by pointer induction in
  §7.2/7.4. Without templates, no reg exists to cache
  base+delta across blocks.
- **Dead-NZCV reconstruction in cold stubs**: mark/scan fault
  stubs could recompute NZCV from the loop `cmp` operands instead
  of `mrs` per iteration, but only sound for tier-2 loop versions
  entered via a guard (arbitrary dispatcher entry at loop head can
  carry any NZCV). Subsumed by §7.2/7.4/7.5; do not do standalone.
- **Proof-cache persistence across blocks**: rejected (§2.1) —
  check cost vs stride distribution, invalidation on index write
  is fundamental.
- **RAS / return prediction**: already rejected in opt-analysis;
  PIC owns ret now.

## 8. Recommended order and measurement

1. **§7.1 frame-pair combine** (fib + all call-heavy guests,
   -18/call) — or proof-widening lite (-7/call) if fault-replay
   work blocks. Verify tier-2 reachability for entry/exit blocks.
2. **§7.2 strided-store mark idiom** (sieve -427M insns) reusing
   NEON idiom guard/fallback plumbing.
3. **§7.5 flag-free single-access checks** (sieve scan+mark
   -77M insns, -101M NZCV ops; cheap, selective) with edge-offset
   unit tests. Independent of 1/2, can land first as a probe of
   mrs/msr cost on device.
4. **§7.3 SP pin remap** (swap x13), then re-measure x19/x20/x18
   pinning dynamically across all benches before swapping more.
5. **§7.4 partials** (fallthrough layout, x18 pin) ; full scan
   superblock only if sieve remains a priority after 2.

Measurement per step: device n=5 medians (build-7 methodology),
host-insn accounting from dumps (this doc's tables as prediction),
`mem_proven`/spill counters only as static sanity (they do not
count cache/check dynamic executions). Correctness: differential
vs interpreter on frame straddling guest end (SP at size-16,
size-32, below base), SMC store into code span via frame pair,
mark loop with stride 0/1/huge, index near limit, range crossing
guest end, range overlapping code span, finite budget (idiom must
not fire), guard-fail partial-effect checks (memory + full state
compare, not checksum only).

## 9. Reproduce

```sh
cd ~/workspace/projects/arm64-dbt
llvm-objdump-23 -d bench/build/guest/sieve.elf   # bench_run_sieve 0x1e0
llvm-objdump-23 -d bench/build/guest/fib_rec.elf # fib_rec 0x314
# translated dump (docs/opt-analysis.md recipe, explicit bench srcs):
clang --target=aarch64 -O2 -nostdlib -ffreestanding -static \
  -fno-stack-protector -fno-vectorize -I bench/host/shim \
  -I bench/include -I bench/build -I src \
  -o /tmp/dump_cache docs/opt-dumps/dump_cache.c \
  bench/src/bench_runner.c bench/src/bench_registry.c \
  bench/src/bench_fib.c bench/src/bench_sieve.c bench/src/bench_mem.c \
  bench/src/bench_matmul.c bench/src/bench_vm.c bench/src/bench_crc.c \
  bench/src/bench_qsort.c bench/src/bench_coremark.c \
  src/dbt_decode.c src/dbt_emit.c src/dbt_runtime.c \
  src/dbt_interp.c src/dbt_sys.c src/dbt_trampoline.S \
  -fuse-ld=lld -Wl,-m,aarch64elf
qemu-aarch64-static /tmp/dump_cache sieve    # hex cache + stats
qemu-aarch64-static /tmp/dump_cache fib_rec
# hex -> bin -> aarch64-linux-gnu-objdump -b binary -m aarch64 -D
```

Dump stats at snapshot: sieve blocks=20, mem_checks=10,
mem_proven=0, smc_checks=9, spill_ld=20, spill_st=23, reopt=5;
fib_rec blocks=15, mem_checks=20, mem_proven=1, smc_checks=10,
spill_ld=26, spill_st=30, reopt=3 (static emitted-site counts,
not dynamic executions).
