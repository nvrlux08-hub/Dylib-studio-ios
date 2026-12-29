# LazyDBT — ARM64→ARM64 dynamic binary translation for iOS

LazyDBT runs ARM64 (AArch64) guest code on an ARM64 host by translating
guest basic blocks directly to host ARM64 code, caching them, and chaining
them so steady-state execution rarely returns to the dispatcher. Same-ISA
translation is the point: for most guest instructions the correct host code
is *the same instruction* with registers renamed — identical semantics
including corner cases (divide-by-zero, FP rounding/NaN, atomics) — so the
translator's job is register allocation, memory addressing, control flow,
and precise exceptions, not reimplementing semantics through a
cross-architecture IR.

It ships two iOS apps built on the same core:

- **DBTBench** — on-device benchmark harness (native vs translated vs
  interpreter, interleaved reps, checksums on every run).
- **LazyVM** — a system-mode virtual machine: Alpine Linux booting to a
  shell on an iPhone, with a persistent virtio-blk disk.

## Measured results (iPhone 13 Pro Max, iOS 27.2.1)

Every number below is from a recorded on-device run in `bench/`; ratios are
translated/native from medians of 5 interleaved reps, checksums verified.

| Metric | Result |
|---|---|
| Geometric mean overhead, original 8 benchmarks (frozen baseline, build 18) | **1.1182×** |
| Geometric mean overhead, 6 realistic workloads (JSON, SHA-256, LZ4, regex, graph BFS, matvec) | **1.5519×** |
| First measured geometric mean (build 4) | 2.5567× |
| LazyVM v0.1: Alpine Linux 6.6.134 boot to shell on-device | **10–15 s** |
| LazyVM v0.2: 2 vCPU + persistent disk boot to ready | 74 s (phase-logged; module load + SMP broadcast cost, addressed in v0.3) |

Honesty notes, because they matter:

- The headline geomean includes NEON loop idioms (memcpy/matmul) that
  vectorize scalar guest code; scalar-only overhead is higher and is
  reported separately in `bench/BASELINES.md`.
- No same-device QEMU comparison exists yet, so no faster-than-QEMU claim
  is made. That comparison is a planned milestone (`qemu-compare/`).
- Regressions are documented, not hidden: see
  `docs/coremark-regression-build16.md` for a build that removed host
  instructions and still got 41% slower on one benchmark.

## What it does

**User mode (EL0)**

- Direct block translation, 16 pinned guest registers, host NZCV = guest
  NZCV, flat-window memory fast path with precise traps (exact guest PC
  and fault address; unimplemented encodings trap cleanly).
- Direct chaining, inline indirect-branch cache, bimorphic PIC for
  `ret`/`blr`, self-modifying-code invalidation.
- Optimizer: register allocation, NZCV elision, constant propagation,
  load/store combining, proof cache, tier-2 adaptive re-optimization with
  loop register remapping and entry-guard memory proofs, NEON loop idioms
  (fill/copy/matmul/crc32) with exact-semantics guards and scalar tails,
  FP register pinning (guest v0–v7 in host v0–v7).
- ~89% of ARMv8 EL0 instruction families implemented (~98% excluding
  SVE/SME/MTE/PAuth/BTI/MOPS), validated against a reference-interpreter
  oracle with differential fuzzing.

**System mode (EL1)** — `sys/`

- Stage-1 MMU (4K granule) + software TLB, exceptions/ESR/FAR, sysregs,
  TLBI/AT/DC-ZVA, CPACR FP trap, PSCI 1.1 over HVC.
- Machine model: GICv2, PL011 UART, generic timer, virtio-mmio/blk,
  own device tree, 2-vCPU SMP.
- Boots Alpine Linux to init/shell; Arch Linux ARM work in progress
  (`sys/arch/`).

**iOS integration** — `ios/`

- Built-in JIT via a vendored StikJIT helper appex (pairing file +
  LocalDevVPN, SideStore route), dual-map RW/RX code cache
  (`brk`-prepared), 64 MiB code-cache claim proven on-device.
- DBTBench and LazyVM SwiftUI apps with serial console, stats overlay,
  and boot-to-ready timing.

## Repository layout

| Path | Contents |
|---|---|
| `src/` | DBT core (C, embeddable, no dependencies) + interpreter oracle |
| `sys/` | System-mode machine, bare-metal kernels, Arch/Alpine boot work |
| `ios/` | DBTBench + LazyVM apps, JIT helper, packaging tools |
| `bench/` | Benchmarks, methodology, verbatim device results, baselines |
| `tests/` | Harness guests, differential/fuzz tests, app-sequence regression |
| `docs/` | Design and regression analyses |
| `rust-eval/` | Rust emitter evaluation (bit-exact, throughput parity) |
| `qemu-compare/` | Planned same-device QEMU comparison (not yet run) |

Large binaries are intentionally not in this repo: IPAs, guest disk
images, Alpine/Arch root filesystems, the Xcode SDK bundle, and the
vendored StikJIT xcframework are excluded. Fetch scripts and build notes
in `sys/` and `ios/INTEGRATION.md` describe how to obtain them.

## Correctness discipline

- Reference interpreter as oracle; full guest-state differential tests.
- App-sequence regression test replicating the on-device harness order —
  a failed checksum anywhere fails the gate.
- Every optimization A/B measured on-device before it is kept; a baseline
  freezes only when it beats the previous frozen baseline with no
  unexplained regression. Cool, unplugged phone for measurement runs.

## License

LazyDBT's own code is MIT-licensed (see `LICENSE`). Third-party components
keep their own licenses: StikJIT (MPL-2.0), Husk (GPL-2.0-or-later),
idevice (MIT), and the rppairing crates — full texts in
`ios/Resources/legal/`. Alpine Linux and Arch Linux ARM guest images are
not redistributed here.
