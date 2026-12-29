# LazyDBT frozen performance baselines

Frozen 2026-12-22 per user direction. Builds 4, 6, and 7 are permanent
baselines: never deleted from `bench/history.json`, never re-based,
never substituted. Headline geomean is locked to the original eight
benches (fib_iter, fib_rec, sieve, memcpy, matmul, vm, crc32, qsort);
all-bench geomean is reported separately. See `bench/METHODOLOGY.md`.

| Baseline | Date | Device / iOS | Geomean-8 dbt/native | All-bench | IPA sha256 |
|---|---|---|---|---|---|
| build 4 (v1.1) | 2026-12-22 | iPhone 13 Pro Max / 27.2.1 | 2.5567x | 2.5567x | c6c8c180… (results: results-build4-2026-12-22.txt) |
| build 6 (v1.2) | 2026-12-22 | iPhone 13 Pro Max / 27.2.1 | 2.0703x | 2.0473x (9 benches) | cd1a3d50cc3bad4bdde528ec9c8f5ea024d2fb9f8731aca421843181782c575b |
| **build 7 (v1.3) — current performance baseline** | 2026-12-22 | iPhone 13 Pro Max / 27.2.1 | **1.2171x** | **1.2769x** (9 benches) | `735ffb5e2ea8f61360407f0af884467285180b21e827e0bed8ba7afc21b1a6b4` |

Build 7 archive (survives overwrite of the deliverable IPA):
- `bench/baselines/DBTBench-v1.3-build7.ipa` (2,083,305 B, sha256 above, verified)
- `bench/baselines/results-build7-2026-12-22.txt` (verbatim on-device Copy Results, format v3, n=5 interleaved medians)
- Mirror: `~/workspace/your_files/arm64-dbt/baselines/DBTBench-v1.3-build7.ipa`

Build 7 contents: CRC cmp-form bounds-check fix, monomorphic PIC
ret/blr, five NEON loop idioms (fill-byte/zero, copy, fill-stp,
matmul MLA, crc32+FNV), results format v3. Correctness at freeze:
unit 584 + smoke 32, harness ALL PASS + fuzz 1000/1000, kernels 15/15,
bench checksums 9/9.

## Scalar-vs-idiom honesty table (build 7)

The headline 1.2171x includes NEON idiom wins that vectorize scalar
guest code (`-fno-vectorize`); matmul 0.39x and memcpy 0.83x beat
native partly for that reason. Never quote the headline without this
breakdown being available:

| Slice | Geomean dbt/native | Benches |
|---|---|---|
| Headline geomean-8 | 1.2171x | all original eight |
| Excluding matmul | 1.4324x | 7 |
| Excluding matmul + memcpy | 1.5699x | 6 |
| Scalar-only (excl. matmul, memcpy, crc32 idiom) | ~1.6034x | fib_iter, fib_rec, sieve, vm, qsort |

General-purpose scalar DBT quality is the ~1.60x slice; idiom wins
are real but workload-specific. Future builds report both.

Known open item at freeze: qsort median +15.8% vs build 6
(97.80 -> 113.27 ms) in a noisy session segment (native rep spiked
to 111 ms, dbt reps 92-116, cold median 98.59, 1 PIC demotion,
131 PIC misses). Unresolved — clean rerun / PIC policy check owed
before calling it regression or noise.

## Build 9 candidate (not frozen, 2026-12-23)

Build 9 geomean-8 1.1574x beats frozen build 7 (1.2171x), but
coremark +22.5% vs build 8 is unexplained (tight reps falsify
session variance; instruction math favors build 9). Per freeze
rule, build 9 is archived
(`bench/baselines/DBTBench-v1.5-build9.ipa`, sha256
`b3d71e7dbfdd15bce244548d26376c3c88f8389c2838dcabc236e9ff9d3610cb`)
but NOT frozen as baseline until build 10 rerun resolves
coremark. Build 7 remains current performance baseline.

## Build 13 frozen as current performance baseline (2026-12-23)

Build 13 (v1.9) geomean-8 **1.1318x**, all-9 **1.1359x**, all
checksums OK on device, beats build 7 (1.2171x), build 9 (1.1574x)
and build 11 (1.1634x, thermal session). Coremark anomaly resolved:
131.92 ms (1.17x) vs build 8 149.65 / build 9 183.31 — build 9/10/11
coremark elevation did not persist; leaf template + vm bundle +
alias fix landed. Known open item carried: fib_iter 55.85 ms vs
build 7 49.73 (+12.3%, loop shape/placement, documented since
build 9; ratio still 0.98x). No other unexplained regression vs
build 7/9/11. Build 13 is the current performance baseline; builds
4/6/7 remain permanent historical baselines.

Archive: `bench/baselines/DBTBench-v1.9-build13.ipa` (2,092,391 B,
sha256 `a68bc9d202be53a75466ed34141f9d134705d101654a9c816de786404c9c36c1`,
verified) + `bench/baselines/results-build13-2026-12-23.txt`; mirror
`~/workspace/your_files/arm64-dbt/baselines/DBTBench-v1.9-build13.ipa`.

Scalar-vs-idiom honesty (build 13): headline 1.1318x / excl. matmul
1.3220x / excl. matmul+memcpy 1.4344x / scalar-only ~1.4681x.

## Build 14 frozen as current performance baseline (2026-12-23)

Build 14 (v1.10) geomean-8 **1.1269x** (parser recompute matches
app-reported), realistic-six **2.1795x** (reported 2.1796x), all-15
1.4699x (reported 1.4698x); all checksums OK on device. Beats build
13 (1.1318x); per-bench vs build 13 all faster except memcpy
15.40 vs 15.27 ms (+0.9%, native also drifted 18.85->18.67, ratio
0.82x both) — no unexplained regression. Realistic suite first
device numbers: json 2.15x, sha256 2.39x, lz4 1.95x, regex 1.71x,
graph 1.48x, matvec 4.20x (FP regs live in state; build 15 target).
Build 14 is the current performance baseline; builds 4/6/7 remain
permanent historical baselines.

Archive: `bench/baselines/DBTBench-v1.10-build14.ipa` (2,116,276 B,
sha256 `f841b1b36c46a7b20714fb7f1766b396d63ee7dc195bf454703a15148d607b70`,
verified) + `bench/baselines/results-build14-2026-12-23.txt`; mirror
`~/workspace/your_files/arm64-dbt/baselines/DBTBench-v1.10-build14.ipa`.

## Build 17 candidate (not frozen, 2026-12-23)

Build 17 (v1.13, tier-2 loop regalloc P0+P1) device geomean-8
parser **1.1279x** (app-reported 1.1280x), realistic **1.5508x**
(reported 1.5509x), all-15 1.2793x; all checksums OK. Realistic
is a large win vs build 15 1.7023x / build 16 1.7136x: sha256
88.75 -> 61.00 ms (1.43x), coremark 182.66 -> 123.54 ms (build 16
+41% regression gone, best coremark yet), lz4 58.67, json 49.56.
But headline geomean-8 does not beat build 16 (1.1234x) and the
session shows thermal/native drift (vm native median 108.15 vs
~93 cool, sha native 42.78, graph native reps 45.23 -> 52.86,
sieve native variance 3.13, fib_rec dbt 106.75 vs 101.88 cool).
Per freeze rule build 17 is archived
(`bench/baselines/DBTBench-v1.13-build17.ipa`, sha256
`90fc2018982ab91beb541da8c21dafd9d37a24e9208ae0b9d0ae2616836d1b29`)
but NOT frozen until a cool+unplugged rerun (build 18 session)
distinguishes thermal from tier-2 cost on fib_rec/vm/qsort.
Build 14 (1.1269x) remains current frozen performance baseline;
build 16 headline must still be quoted with its coremark
regression attached.

## Build 18 frozen as current performance baseline (2026-12-23)

Build 18 (v1.14, tier-2 loop regalloc + hardening CSDB/UCI)
cool-device geomean-8 parser **1.1182x** (app-reported 1.1181x),
realistic **1.5519x**, all-15 1.2736x; all 15 checksums OK.
Beats frozen build 14 (1.1269x) and build 16 headline (1.1234x,
whose coremark +41% regression is gone: 123.48 ms, 1.10x).
Per-bench vs build 14: fib_rec 101.69, sieve 66.42, matmul 8.59,
crc32 106.31, qsort 86.71 all faster; vm 179.09 vs 174.71
(+2.5% ms, ratio 1.90x both sessions, native drifted, one
248.20 ms outlier rep, median unaffected); memcpy 15.51 vs
15.40 (+0.7%, ratio 0.82x both). No unexplained regression.
Realistic: sha256 56.83 (1.55x), json 43.24 (2.12x, native
20.44 cool), lz4 53.00, regex 80.71, graph 62.80, matvec
124.27 (1.05x). Build 18 is the current performance baseline;
builds 4/6/7 remain permanent historical baselines.

Archive: `bench/baselines/DBTBench-v1.14-build18.ipa`
(2,119,747 B, sha256
`fb8a62b1060076188e81835287b90bd881ed4126b80f2f6d5aa0b9f716176f22`,
verified; note an earlier handoff sha suffix was copied from
build 17 — this is the packaged file's actual sha) +
`bench/baselines/results-build18-2026-12-23.txt`; mirror
`~/workspace/your_files/arm64-dbt/baselines/DBTBench-v1.14-build18.ipa`.

## Build 19 device run — warm, NOT frozen (2026-12-23)

Build 19 (v1.15, loop-carried entry-guard mem proofs) device
19:18 CET: geomean-8 parser **1.1232x** (app-reported 1.1231x),
realistic **1.5873x**, all-15 1.2883x; all 15 checksums OK.
Warm session (native json 21.74 vs 20.44 cool build 18, matvec
native 123.24 vs 118.36, graph native 43.00 vs 42.06, late-session
drift regex/lz4/graph/matvec dbt up) — headline does not beat
frozen build 18 (1.1182x) and conditions are not cool-comparable,
so **not frozen**; build 18 remains current baseline. vm improved
179.09 -> 171.76 ms (1.88x, loop proofs), fib_iter 55.88,
coremark 124.99; json 44.87 (native drifted, ratio 2.06x vs
2.12x), sha256 57.48. Archived
`bench/baselines/DBTBench-v1.15-build19.ipa` (sha256
`028588826a10aa8b455bcd2963a57982027acad46d2b838e156f4d981d2ecfc6`)
+ `bench/results-build19-2026-12-23.txt` (verbatim, 29,720 B).
Cool rerun would be needed to judge loop proofs on headline;
vm gain is the cleanest signal.
