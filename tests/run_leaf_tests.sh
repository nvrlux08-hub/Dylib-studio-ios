#!/bin/sh
# Leaf template differential suite: build aarch64 static, run under qemu.
set -eu
cd "$(dirname "$0")"
ROOT=..
BUILD=build
mkdir -p "$BUILD"
CLANG=${CLANG:-clang}
QEMU=${QEMU:-qemu-aarch64-static}
"$CLANG" --target=aarch64-linux-gnu -march=armv8.6-a+lse+crc -O2 \
    -nostdlib -nostdlibinc -ffreestanding -fno-math-errno \
    -DFREESTANDING -fno-stack-protector \
    -I freestanding -I"$ROOT/src/freestanding" -I"$ROOT/src" \
    -fuse-ld=lld -static \
    -o "$BUILD/leaf_diff" leaf_diff.c \
    "$ROOT/src/dbt_interp.c" "$ROOT/src/dbt_decode.c" \
    "$ROOT/src/dbt_emit.c" "$ROOT/src/dbt_runtime.c" \
    "$ROOT/src/dbt_sys.c" "$ROOT/src/dbt_trampoline.S"
timeout 300 "$QEMU" "./$BUILD/leaf_diff"
