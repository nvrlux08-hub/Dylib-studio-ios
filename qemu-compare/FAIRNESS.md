# Fair QEMU TCG comparison protocol

Applies to the post-build-7 head-to-head. Goal: identical guest
workloads, same device, reproducible evidence. No speedup claim
without this protocol.

## Workloads

- Same 8 original benches (fib_iter, fib_rec, sieve, memcpy,
  matmul, vm, crc32, qsort) + coremark, same work amounts
  (`bench/include/bench_common.h` is single source of truth),
  same deterministic inputs, same pinned checksums. A run with a
  checksum mismatch is FAILED, never timed.
- Guest code compiled with identical settings for both engines:
  clang `-O2 -fno-vectorize -fno-slp-vectorize`, freestanding PIC
  blob for LazyDBT; for QEMU softmmu the same bench C sources in a
  bare-metal aarch64 image (or static Linux binary if a kernel is
  in the loop — then LazyDBT system mode is the comparator, and
  kernel boot time is excluded from bench timing on both sides).
- Native baseline: same C compiled into the app, same flags, same
  device, same session where possible.

## Engines and configuration (record all in results)

- LazyDBT: build number, tier-2 on/off, code cache size.
- QEMU: version/fork + commit, `aarch64-softmmu`, `-accel
  tcg,tb-size=<MB>` (state it; try default and one larger size,
  report both), `-cpu max` (state model; `host` is HVF-only),
  1 vCPU (`-smp 1`), icount OFF (icount distorts wall-clock),
  MTTCG irrelevant at 1 vCPU, machine `virt`, RAM size stated,
  no display/audio/net devices beyond PL011 + virtio-blk if used.
- JIT enablement identical route for both apps: pairing +
  LocalDevVPN, debugger-prepared executable region, same session
  conditions (device cool, battery > 50%, Low Power Mode off,
  airplane-mode state recorded).

## Timing

- `mach_absolute_time` around execution only; app launch, JIT
  enable, image load excluded and reported separately if relevant.
- Per bench, per engine: **cold** (fresh translator state,
  translation included), **translation-only** where measurable
  (LazyDBT core accumulator; QEMU: cold−warm labeled estimate
  only), **warm** (cached translation blocks, execution only).
- Minimum 5 timed runs per bench/engine after 1 warmup; report
  **median, minimum, variance (or IQR)**. Headline ratio uses
  median. Interleave engines (ABAB) to cancel thermal drift;
  discard-and-note runs during thermal throttling.
- Ratios: dbt/native, qemu/native, dbt/qemu — geomean over the
  original 8, same formula as bench/HISTORY.md. Coremark reported
  separately, never folded into the 8-bench geomean.

## Threats to validity (state in every report)

1. **EL0 vs softmmu asymmetry.** LazyDBT bench mode is user-mode
   translation with flat guest RAM; QEMU softmmu pays stage-1
   MMU/TLB, exception, and device-model costs. This favors
   LazyDBT. Mitigations: also run LazyDBT system mode on the same
   bare-metal image; label EL0-vs-softmmu numbers as such, never
   as pure translator-vs-translator.
2. **Guest compiler/code differences.** Bare-metal image vs PIC
   blob may differ in code layout/alignment. Mitigate: same
   sources/flags, dump guest disassembly sizes, note differences.
3. **TCG host backend.** On-device QEMU uses aarch64 TCG backend;
   x86-host fallback numbers (README.md) use x86-64 backend and a
   different native baseline — never mix the two in one table
   without labeling.
4. **Translation cache sizing.** tb-size and LazyDBT code-cache
   size affect cold runs and eviction. State both; warm runs are
   the steady-state comparator.
5. **Thermal / DVFS.** A15 throttles under sustained load;
   interpreter legs heat the device. Order: native, DBT, QEMU
   interleaved; interpreter last or separate session.
6. **Checksum-only correctness.** Matching checksum proves the
   bench result, not full semantics. Correctness claims rest on
   the DBT correctness suite, not this comparison.

## Reporting

- Raw Copy Results text saved verbatim (like
  bench/results-build*-*.txt), ingested into history with engine
  column; per-bench delta table vs build 4/6 baselines and vs
  QEMU; regressions named, not averaged away.
- Any number quoted in chat must trace to a saved results file.
