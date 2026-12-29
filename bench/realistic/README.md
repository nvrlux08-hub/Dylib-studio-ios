# Realistic-workload benchmarks

Companion suite to the synthetic benchmarks in `bench/src/`. The
synthetic suite measures isolated mechanisms (dependency chains,
indirect branches, streaming); these six workloads measure shapes
closer to real application/library code, so "genuinely competitive"
can be judged on more than loops. All code original, deterministic
LCG inputs, pinned 64-bit checksums, same guest ABI / scratch
contract / one-source-three-ways model as `bench/METHODOLOGY.md`.

**Integrated into the IPA suite in build 14** (v1.10): guest blobs
via `bench/build_guest.sh`, native/DBT/interp legs in DBTBench
after the synthetic nine, format-v3 n=5 medians, separate
`geomean-realistic` in results/history — never folded into the
frozen geomean-8. They keep their own registry
(`realistic_registry`) and standalone build script for local
harness/metrics verification.

## Workloads

| bench | work | blob | scratch | stresses |
|---|---|---|---|---|
| json | 512 KiB generated JSON doc × 32 validating parses | 7267 B | 512 KiB | byte scanning, string compare, number parse, recursion, branchy control flow |
| sha256 | 1 MiB × 8 hashes (FIPS 180-4, "abc" vector self-check) | 2704 B | 1 MiB | 32-bit ALU dependency chains, rotations, schedule loads |
| lz4 | 1 MiB semi-compressible × 8 compress+decompress+verify | 2596 B | ~3.1 MiB | hash-table random access, match extension, overlapping copies |
| regex | 2 MiB log text × 8 scans (email/date/hex matchers + Horspool) | 3593 B | 2 MiB | per-byte classification, rescans, skip-table lookups |
| graph | 131072 nodes, degree 4, 32 BFS + full pointer chase | 1352 B | ~3.5 MiB | irregular dependent loads, queue/visited traffic |
| matvec | 1024×1024 FP32 × 128 products | 852 B | ~4 MiB | FP load/mul/add chains, FP register handling (suite's only FP bench) |

Work amounts calibrated so x86 host-harness native times land in the
same band as the synthetic suite (which maps to ~20–115 ms native on
the iPhone); device numbers will settle the final calibration.

matvec exactness: entries are k/16, |k| ≤ 16, so every product and
partial sum is exact in binary32; builds use `-ffp-contract=off`.
Checksums are bit-identical across x86 native, aarch64 guest,
interpreter and DBT.

Guest-code rule learned the hard way: **no pointer tables**
(`const char *names[]`) — the PIC blob gets no relocations, so stored
pointers fault. Use fixed-size char arrays (`const char names[][8]`).

## Build + verify (local, harness-only)

```sh
bench/realistic/build_realistic.sh        # guest blobs + host harness + metrics
bench/build/realistic/host/host_harness   # native checksums + determinism
qemu-aarch64-static bench/build/realistic/host/metrics            # DBT checksums + stats
bench/build/realistic/host/interp_harness  # interpreter checksums (x86-native)
```

`build_realistic.sh` mirrors `build_guest.sh` flags (plus
`-ffp-contract=off`) and reuses `bench/host/host_harness.c` /
`bench/host/metrics.c` via macro-renamed registry symbols and an
include-path-resolved `guest_blobs.h`. It writes only under
`bench/build/realistic/` and never touches `src/`, the synthetic
registry, or HISTORY. Note the metrics binary links the current
`src/` core, so stats reflect whatever core is in the tree at build
time.

Local results are **code-quality ratios only** (host/guest insns,
dispatcher entries) plus checksum verification. No wall-clock claims
from qemu execution — on-device IPA numbers are the only honest
timing, per METHODOLOGY.md.

## Local snapshot (2026-12-23, qemu-aarch64 8.2.2, shipped swift-clang guest blobs)

Native (x86 host harness, determinism double-run): all 6 checksums
match pinned values. DBT: all 6 checksums OK.

| bench | blocks | host/guest_live | dispatcher | indirect | spill ld/st (emitted) | cache_used |
|---|---|---|---|---|---|---|
| json | 178 | 10.431 | 382 | 205 | 316/224 | 108344 |
| sha256 | 50 | 8.636 | 208 | 158 | 389/363 | 38152 |
| lz4 | 63 | 9.704 | 93 | 1 | 263/216 | 46360 |
| regex | 61 | 9.630 | 94 | 1 | 154/158 | 41800 |
| graph | 32 | 10.168 | 43 | 1 | 77/114 | 33832 |
| matvec | 16 | 8.063 | 16 | 1 | 117/149 | 19688 |

Interpreter: all 6 checksums OK via the x86-native
`build/realistic/host/interp_harness` (reference interpreter is
portable C; emulating it under qemu is needlessly slow). Guest
instructions executed: json 372M, sha256 488M, lz4 280M, regex 888M,
graph 133M, matvec ~950M — comparable to the synthetic suite's
interpreter leg, so device Run All cost stays in the same band.

## IPA integration (done build 14)

1. Sources in `bench/build_guest.sh` BENCHES/SRC and the iOS app
   target (synced by `ios/build_ipa.sh`); `-ffp-contract=off` in
   guest + native (Package.swift) flags.
2. Suite policy: realistic benches reported as their own geomean
   (never folded into the frozen original-eight headline).
3. Registry entries from `bench_realistic_registry.c` (checksums
   pinned); parser computes `geomean_dbt_native_realistic` and
   preserves app-reported geomean lines. HISTORY.md rendering gains
   a realistic column on next ingest (parent-owned file).
4. Interpreter leg on device: interp n=1 as synthetic; 6 more
   benches add minutes to Run All (accepted build 14).
