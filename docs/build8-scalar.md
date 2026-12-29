# LazyDBT build 8 scalar lane (2026-12-22)

Baseline: build 7 frozen, geomean-8 1.2171x on iPhone 13 Pro Max /
iOS 27.2.1 (n=5 medians). Scalar benches: vm 2.28x, fib_rec 1.99x,
coremark 1.87x, sieve 1.73x, qsort 1.53x. All numbers below are
local static/dynamic counts under qemu-aarch64 (real qemu from the
cached .deb; the qemu-compare extract stub is a silent-exit-0 fake
and was not used). No device speed claim until the user reruns
build 8 (n=5, format v3).

## What shipped in this lane

1. **Intra-block register caching (EL0)** — top-2 most-used
   unpinned guest regs (x14-x28, SP) per block live in host
   x11/x12, lazy load, dirty commit before every terminal/trap
   and in every fault/SMC/slow pending stub (snapshot mask).
   Slots empty at block boundaries, direct chaining unaffected.
   Scratch pool shrinks to x9/x10; pressure evicts a non-in-use
   slot. Analysis: docs/build8-vm-coremark-analysis.md R1,
   docs/build8-sieve-fib-analysis.md.
2. **Writeback-after-access** — single/pair/frame writeback is
   computed into x16 after the access (x13 still holds the guest
   address), never into x12 before it. Fixes the NEON lane's
   `strb w17,[x17],#1` Rt==Rn ordering bug (idiom_diff now
   210/210, known-bug flag removed) and a cache-slot clobber.
3. **Frame-pair combining (all tiers)** — prologue/epilogue pair
   + pair with one writeback covering a consecutive 32B range:
   one bounds check (32B window passes with SP at window top),
   two host pairs, one SMC check, one writeback commit.
4. **Fallthrough merging** — blocks extend through up to 4
   conditional branches (b.cond/cbz/tbz) into the fallthrough
   successor; taken path exits via stub (cache commit there,
   fallthrough pays nothing); const/proof/cache/NZCV state
   carries across. After the idiom attempt, so tier-2 templates
   see the unmerged shape. EL0 only.
5. **Register-offset host addressing (R2)** — single ld/st host
   form `[x13,x20]` instead of `add x14,x13,x20; [x14]`: -1 host
   insn per single access, proven or not. EL0 non-wrap only.
6. **Icache hash fix** — inline check emitted `eor x15,src,src,
   lsl #14` instead of `lsr #14`, so the inline index disagreed
   with `dbt_icache_index` for guest code at offset >= 64 KiB
   and kernel VAs (every br/blr/ret missed to dispatcher;
   precise, just slow). One-word fix, unit-tested.
7. **Unit-test link fix** — src/Makefile unit test did not link
   the interpreter, so conservative cmp-form emission was absent
   and 2 tests failed even on pure build-7 sources (verified:
   582/2 without interp, 584/0 with). Not a window-check change.

Bugs found by gates during this lane, all fixed: writeback temp
x12 clobbering cache slot 1 operand (fib/qsort prologue trap);
scratch allocator assert when base slot + operand slot both
in-use in quad combine (qsort, harness memcpy SIGTRAP) — base
slot released after address copy; pending-stub emission leaking
scratch allocation across stubs; unassigned cache slot host regs
not usable as scratches.

## Ablation (local metrics, checksums PASS at every stage)

Static spill load/store sites, build-7 baseline -> cache stage
(confounded by bimorphic PIC + idiom alias fixes landing
concurrently; dispatcher/indirect deltas are the qsort lane's):

| bench | spill ld/st b7 | after cache | blocks b7->merged | dispatcher b7->final |
|---|---|---|---|---|
| fib_iter | 4/4 | 0/0 | 6->5 | 6->5 |
| fib_rec | 26/30 | 13/17 | 15->13 | 17->15 |
| sieve | 20/23 | 9/4 | 20->17 | 20->17 |
| memcpy | 80/60 | 21/15 | 19->16 | 17->14 |
| matmul | 44/41 | 14/14 | 28->21 | 27->20 |
| vm | 90/82 | 18/24 | 30->26 | 41->35 |
| crc32 | 54/55 | 37/31 | 16->13 | 16->13 |
| qsort | 163/94 | 115/58 | 55->40 | 73->70 |
| coremark | 553/425 | 295/220 | 50->39 | 54->42 |

Frame-pair stage: fib_rec host emitted 1246->1136, mem_checks
20->17, smc_checks 10->8; qsort emitted 4896->4788. Per-call
analysis (sieve/fib doc): frame segment was 48 host insns for 4
guest mem ops; combined form removes ~18 host insns/call.

Merging stage: blocks/dispatcher as above. Honest cost: host
code footprint grows from overlap duplication (memcpy cache_used
8456->16808, matmul 11464->26920, crc 7608->11544 bytes) and
host/guest_live is no longer comparable across the merge
boundary (denominator counts duplicated guest insns). Dynamic
benefit is fewer chain hops/commits on fallthrough paths;
device proof pending.

Register-offset stage: host emitted -60 vm, -134 qsort, -182
coremark, -90 memcpy, -114 matmul, -46 crc, -12 sieve, -10
fib_rec (static sites; dynamic is per-access).

## Correctness gate (build 8 tree, real qemu)

- unit 592/592, smoke 36/36
- harness ALL EXECUTED SUITES PASS (64/64 + fuzz 1000/1000)
- idiom_diff 210/210, 0 skipped
- kernels 15/15 interp+DBT UART-identical
- bench metrics 9/9 checksums PASS

## Not done / next

- SP pin remap, proof-window widening (R3), budget-cbz patching
  (R4a), strided-store guard idiom (sieve doc #2, idiom lane
  territory), flag-free bounds for single-access blocks (crc
  lesson: selective only). Ranked in the two analysis docs.
- Cache load/commit counters exist in the emitter
  (stat_cache_loads/commits) but are not yet exposed in stats /
  app profile.
- Device improvement unproven until user rerun vs build 7
  frozen baseline; qsort session noise means n=5 medians and
  cold/warm must be read together.
