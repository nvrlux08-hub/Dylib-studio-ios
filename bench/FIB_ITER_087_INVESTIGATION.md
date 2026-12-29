# fib_iter 0.87× investigation plan

Observation (build 6, iPhone iOS 27.2.1, single run per mode):
native 56.99 ms, dbt cold 52.16, dbt warm 49.74, dbt headline
49.33 ms → dbt/native 0.87×. Build 4 was 1.62× (95.31/58.86).
DBT beating native is possible but must be proven reproducible
before it is quoted; a single sample per mode cannot distinguish
real codegen advantage from measurement artifact.

## Hypotheses

1. **Tier-2 loop re-optimization (real).** Build 6 retranslates hot
   loop heads once (profile: retranslations=1 for fib_iter) with
   quad load/store combining under one check and delta-register
   addressing. If the native loop body carries spills, a wider
   dependency chain, or worse scheduling than the retranslated
   loop, DBT can legitimately win on this dependency-chain bench.
   Predicts: warm ≈ headline < native consistently; disabling
   tier-2 (build flag) moves DBT back above native.
2. **Native codegen handicap (real, but about the baseline).**
   Native is the same C at `-O2 -fno-vectorize` in-app. Check the
   native loop disassembly for: stack spills of the accumulator,
   non-folded loop increment/compare, alignment of the hot loop
   (fetch/branch-target alignment can cost several % on A15),
   and whether the volatile/anti-folding measures in guest source
   penalize native differently than guest. Predicts: native loop
   body visibly worse than translated loop body instruction-for-
   instruction.
3. **Order/thermal artifact.** Build 6 order per bench is blocked:
   native first, then cold/warm/headline DBT, then interp. If the
   phone was cooler/boosting differently, or native paid first-touch
   costs (page-in, branch predictor cold, icache) that DBT reps
   didn't, native is inflated. Native 58.86 (b4) → 56.99 (b6) moved
   −3.2% between sessions, so session variance is real. Predicts:
   interleaved order shrinks or reverses the gap; native improves
   across reps within a session.
4. **Alignment luck.** Code-cache placement (rx=0x112800000 in b6)
   vs native image placement: loop alignment modulo cacheline /
   branch-target buffer behavior. Predicts: ratio varies run to
   run / install to install with no code change; padding native
   loop alignment changes native time.
5. **Work mismatch (must exclude).** Checksums match
   (31c0f1e2450bd120) and iteration count is fixed at 100M, so
   work is almost certainly identical; still verify guest blob and
   native source compile the same loop trip count and that tier-2
   combining didn't change semantics (full-state differential
   already covers this; checksum equality on-device confirms).

## Experiment design

- **Reps:** n≥7 per mode for fib_iter specifically (cheap bench),
  format v3 samples; report median/min/variance per mode. Claim
  requires median dbt < median native with non-overlapping
  interquartile ranges, or a paired test across interleaved reps.
- **Order:** interleaved reps (native, dbt-warm alternating) plus
  one blocked session in each direction (native-first, dbt-first)
  to measure order effect size. Record order + seed in `runs:`.
- **Thermal:** start each session cool (phone idle, note battery/
  thermal state if app can read it), fixed bench order within
  session, repeat whole Run All ≥3 sessions.
- **Ablations (main builder, build flags):** tier-2 off; tier-2 on
  but combining off; native with loop alignment padding. Each
  ablation is one variable, same session protocol.
- **Disassembly:** dump native fib_iter loop and translated hot
  loop; count dynamic instructions per iteration both sides
  (host_insns_executed / guest_insns_executed counters, format v3).
  If DBT executes fewer host insns/iter than native, hypothesis
  1/2 is confirmed mechanistically, not just statistically.
- **Decision rule:** quote "beats native" only if interleaved
  medians reproduce <1.0× across ≥3 sessions AND disassembly shows
  a mechanism. Otherwise report as single-run observation,
  likely order/alignment artifact, and use warm median ratio as
  the honest number either way.
