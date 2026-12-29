#!/bin/sh
# App-sequence regression (build 12 memcpy/coremark checksum failure):
# replicates DBTBench order (native warmup, cold+warm session, fresh
# headline session, shared guest/cache/scratch). Default: the two
# failed benches, 1 rep. Pass "full" for all 15 benches (synthetic
# nine + realistic six, build 14) x 5 reps.
set -eu
cd "$(dirname "$0")/.."
mkdir -p tests/build
clang --target=aarch64 -O2 -nostdlib -ffreestanding -static \
    -fno-stack-protector -fno-vectorize \
    -I bench/host/shim -I bench/include -I bench/realistic/include -I bench/build -I src \
    -ffp-contract=off \
    -o tests/build/app_sequence tests/app_sequence.c \
    bench/src/bench_runner.c bench/src/bench_registry.c \
    bench/src/bench_fib.c bench/src/bench_sieve.c bench/src/bench_mem.c \
    bench/src/bench_matmul.c bench/src/bench_vm.c bench/src/bench_crc.c \
    bench/src/bench_qsort.c bench/src/bench_coremark.c \
    bench/realistic/src/bench_realistic_registry.c \
    bench/realistic/src/bench_json.c bench/realistic/src/bench_sha256.c \
    bench/realistic/src/bench_lz4.c bench/realistic/src/bench_regex.c \
    bench/realistic/src/bench_graph.c bench/realistic/src/bench_matvec.c \
    src/dbt_decode.c src/dbt_emit.c src/dbt_interp.c \
    src/dbt_runtime.c src/dbt_sys.c src/dbt_trampoline.S \
    -fuse-ld=lld -Wl,-m,aarch64elf
if [ "${1:-}" = full ]; then
    timeout 1800 qemu-aarch64-static tests/build/app_sequence
else
    timeout 300 qemu-aarch64-static tests/build/app_sequence memcpy --reps1
    timeout 300 qemu-aarch64-static tests/build/app_sequence coremark --reps1
fi
