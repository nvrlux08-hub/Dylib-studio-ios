# qemu-compare — QEMU TCG comparison preparation

Prep lane only (2026-12-22). No IPA shipped; comparison runs after
build 7. Main builder owns `src/` and bench history.

- `FEASIBILITY.md` — verdict, cross-build attempt evidence,
  user-mode vs softmmu, JIT, licensing, next steps.
- `FAIRNESS.md` — identical-workload protocol, timing, threats to
  validity.
- `logs/` — configure attempt logs + fallback run output.
- `fallback/` — x86-host fallback harness (below).
- `src/qemu-9.2.0.tar.xz` — upstream source used for the attempt
  (sha256 in FEASIBILITY.md).
- `bin/`, `cross-ios.txt` — wrapper scripts / cross file from the
  attempt.

## Fallback results (NOT same-device, sanity range only)

Identical bench sources (`bench/src/bench_*.c`, gcc `-O2`
no-vectorize both sides), best of 3, checksums all match pinned
values. Native = x86_64 host binary; QEMU = `qemu-aarch64-static`
8.2.2 TCG (x86-64 host backend) running static aarch64 binary.
Different host ISA, different TCG backend, different native
baseline from the iPhone numbers — **do not compare directly with
DBTBench ratios.**

| bench | native x86 ms | qemu-aarch64 ms | qemu/native |
|---|---|---|---|
| fib_iter | 133.12 | 504.37 | 3.79x |
| fib_rec | 117.03 | 903.22 | 7.72x |
| sieve | 108.76 | 431.62 | 3.97x |
| memcpy | 36.05 | 202.00 | 5.60x |
| matmul | 46.53 | 338.42 | 7.27x |
| vm | 192.15 | 1905.54 | 9.92x |
| crc32 | 200.41 | 334.25 | 1.67x |
| qsort | 240.09 | 400.90 | 1.67x |
| coremark | 202.13 | 534.84 | 2.65x |

Geomean qemu/native: **4.36x** (original 8), 4.13x (9 benches).
For context only: LazyDBT build 6 on-device geomean dbt/native
2.07x (8 benches, A15). The fallback suggests TCG overhead is
materially higher, but the fair proof requires the same-device
UTM-fork route in FEASIBILITY.md.

Reproduce:

```sh
cd ~/workspace/projects/arm64-dbt
B=bench/src
SRCS="$B/bench_fib.c $B/bench_sieve.c $B/bench_mem.c $B/bench_matmul.c \
$B/bench_vm.c $B/bench_crc.c $B/bench_qsort.c $B/bench_coremark.c"
gcc -O2 -fno-tree-vectorize -fno-tree-slp-vectorize -Ibench/include \
  -o qemu-compare/fallback/bench_x86 qemu-compare/fallback/main.c $SRCS
aarch64-linux-gnu-gcc -O2 -fno-tree-vectorize -fno-tree-slp-vectorize \
  -static -Ibench/include \
  -o qemu-compare/fallback/bench_a64 qemu-compare/fallback/main.c $SRCS
./qemu-compare/fallback/bench_x86 3
qemu-aarch64-static ./qemu-compare/fallback/bench_a64 3
```
