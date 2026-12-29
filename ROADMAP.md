# LazyDBT expanded roadmap (user scope expansion 2026-12-22)

Phase 1 — DBT core + interpreter + correctness + benchmark IPA. DONE
pending final optimization/IPA rebuild (indirect-branch inline cache,
sieve chaining diagnosis). Harness green: 385 unit, 25 qemu smoke,
DBT guests 23/23 full-state, adapter 23/23, fuzz 1000x200, ALU 24000.

Phase 2 — Optimizing translator: superblocks/traces, better regalloc,
NZCV elision, load/store combining, constant propagation, RAS
prediction for RET. Measure host/guest ratio per optimization; harness
green after each.

Phase 3 — Full EL0 ISA: complete NEON, FP scalar, atomics/LSE, CRC,
crypto AES/SHA if feasible. Coverage matrix ~100% EL0, differential
tests vs interpreter extended in step. Remaining traps listed.

Phase 4 — System mode EL1: EL0/EL1, exception entry/return
(SVC/HVC/SMC, IRQ/FIQ, ESR/FAR syndromes), stage-1 MMU + TLB + walker
(4K then 16K granule), sysregs (SCTLR/TTBR/TCR/MAIR/VBAR/SP_ELx/DAIF/
CNTFRQ/CNTVCT), barriers, WFI/WFE, exclusive monitors. Proof: bare-metal
test kernels (MMU on, interrupts, timer, user task + syscall), then real
ARM64 Linux kernel attempt with minimal machine (RAM, PL011 UART, GIC,
generic timer, virtio-mmio stubs). UART output = proof bar.

Phase 5 — Multicore + devices: DONE as prototype 2026-12-22
(2-vCPU bare-metal SMP kernel PASS interp/DBT/qemu-system,
virtio-blk + Linux vfat mount interp, rdinit shell both engines;
Alpine /init emergency shell + Linux SMP not reached in timebox).
See DESIGN.md Phase 5 section.

Phase 6 — iOS integration: engine API/threading/memory-mapping prototype
for an iOS guest-host app; Apple device models out of scope.

Honest labeling per phase: proven / attempted / blocked-with-blocker.

## Final phase status (2026-12-22)

| Phase | Status |
|---|---|
| 1 DBT core + interp + bench IPA | proven (harness/unit/fuzz green; IPA rebuilt) |
| 2 Optimizing translator | proven locally (bench metrics 8/8); phone timing unproven |
| 3 Full EL0 ISA | proven vs interp oracle; A15 feature support not device-probed |
| 4 EL1 system mode + Linux boot | proven (kernels 15/15, Alpine to /init + rdinit shell both engines pre-inline; DBT shell re-proof after sysreg inlines pending clean rerun) |
| 5 Multicore + devices | partially proven: bare-metal SMP interp+DBT+qemu; Linux SMP interp proven, DBT both CPUs online, shell not reached; virtio-blk interp mount+cat proven, DBT mount reached; Alpine /init emergency shell attempted, blocked on nlplug-findfs scan cost |
| 6 iOS integration | attempted: DBTBench built-in JIT (pairing+LocalDevVPN+helper appex) packaged + locally verified; on-device JIT enable/timing unproven; LiveContainer cannot run appex |

## Roadmap update (2026-12-22, user direction)

- Build 7 frozen as performance baseline: geomean-8 1.2171x,
  all-9 1.2769x, iPhone 13 Pro Max / iOS 27.2.1. Builds 4/6/7
  permanent baselines (bench/BASELINES.md, incl. scalar-vs-idiom
  honesty table; scalar-only ~1.6034x).
- QEMU TCG comparison POSTPONED: user has no macOS access and the
  iOS-compatible QEMU/UTM fork build is a separate large problem
  (qemu-compare/FEASIBILITY.md). Future milestone only; no QEMU
  or macOS CI work until user reopens it.
- Immediate priorities, in order:
  1. Validate NEON fast paths thoroughly (differential matrix:
     trip/alignment/overlap/bounds/SMC/budget/NZCV/corrupted table).
  2. Investigate qsort + PIC behavior (build 7 median +15.8% vs
     build 6 in noisy session; 1 demotion, 131 misses).
  3. Finish Arch Linux ARM boot work (sys/arch/, ID sysreg gate).
  4. Continue general-purpose scalar DBT path improvements
     (intra-block register caching next candidate; pin-map
     experiment already rejected on evidence).
- Goal: correct, stable, increasingly fast on iPhone 13 Pro Max
  via existing iPhone-based workflow. Measurement-first: every
  optimization ablated, regressions reported, no speedup claims
  without reproducible device evidence.
