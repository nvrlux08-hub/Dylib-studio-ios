#!/bin/sh
# LazyDBT correctness harness runner.
#
#   ./run_tests.sh [suite ...]
#
# Suites: unit guests random (host x86_64 interpreter legs),
#         native dbt fuzz (aarch64 harness under qemu-aarch64-static).
# Default: all suites available in this environment. Skipped legs are
# reported explicitly and do not count as passes.
#
# Exit code: 0 iff every executed check passed.
set -u
cd "$(dirname "$0")"
ROOT=..
BUILD=build
mkdir -p "$BUILD"
CLANG=${CLANG:-clang}
QEMU=${QEMU:-qemu-aarch64-static}
RANDOM_COUNT=${RANDOM_COUNT:-24000}
FAIL=0

say() { printf '%s\n' "$*"; }

# --- build guests + random vectors -------------------------------------
say "== building guests =="
python3 build_guests.py || { say "BUILD FAIL guests"; exit 2; }
say "== generating random ALU vectors ($RANDOM_COUNT) =="
python3 gen_random.py "$RANDOM_COUNT" || { say "BUILD FAIL random"; exit 2; }

# --- host harness (interpreter oracle on x86_64) ------------------------
say "== building host harness =="
"$CLANG" -O2 -Wall -I"$ROOT/src" -o "$BUILD/harness_host" \
    harness.c "$ROOT/src/dbt_interp.c" "$ROOT/src/dbt_sys.c" -lm || { say "BUILD FAIL host"; exit 2; }

HOST_SUITES=""
QEMU_SUITES=""
if [ $# -eq 0 ]; then
    HOST_SUITES="unit guests random"
    QEMU_SUITES="native dbt fuzz"
else
    for s in "$@"; do
        case "$s" in
            unit|guests|random) HOST_SUITES="$HOST_SUITES $s" ;;
            native|dbt|fuzz|loop) QEMU_SUITES="$QEMU_SUITES $s" ;;
            *) say "unknown suite: $s"; exit 2 ;;
        esac
    done
fi

for s in $HOST_SUITES; do
    say "== host suite: $s =="
    "./$BUILD/harness_host" "$s" || FAIL=1
done

# --- aarch64 harness under qemu (native + DBT + adapter + fuzz) ---------
if [ -n "$QEMU_SUITES" ]; then
    if ! command -v "$QEMU" >/dev/null 2>&1; then
        say "SKIP qemu suites ($QEMU_SUITES): $QEMU not found"
        FAIL=1
    else
        CORE_SRC=""
        HAVE_CORE=""
        if [ -f "$ROOT/src/dbt_runtime.c" ] && [ -f "$ROOT/src/dbt_trampoline.S" ]; then
            CORE_SRC="$ROOT/src/dbt_decode.c $ROOT/src/dbt_emit.c $ROOT/src/dbt_runtime.c $ROOT/src/dbt_sys.c $ROOT/src/dbt_trampoline.S"
            HAVE_CORE="-DHAVE_CORE"
        else
            say "SKIP dbt/fuzz legs: translator core sources not present"
        fi
        say "== building aarch64 harness (core: ${HAVE_CORE:-none}) =="
        # shellcheck disable=SC2086
        "$CLANG" --target=aarch64-linux-gnu -march=armv8.2-a+lse -O2 \
            -nostdlib -nostdlibinc -ffreestanding -fno-math-errno \
            -DFREESTANDING -fno-stack-protector $HAVE_CORE \
            -I freestanding -I"$ROOT/src/freestanding" -I"$ROOT/src" -fuse-ld=lld -static \
            -o "$BUILD/harness_a64" harness.c "$ROOT/src/dbt_interp.c" $CORE_SRC \
            || { say "BUILD FAIL aarch64"; exit 2; }
        for s in $QEMU_SUITES; do
            case "$s" in
                dbt|fuzz|loop)
                    if [ -z "$HAVE_CORE" ]; then
                        say "SKIP $s: no core"
                        continue
                    fi
                    ;;
            esac
            say "== qemu suite: $s =="
            timeout 600 "$QEMU" "./$BUILD/harness_a64" "$s" || FAIL=1
        done
    fi
fi

if [ "$FAIL" -eq 0 ]; then
    say "ALL EXECUTED SUITES PASS"
else
    say "FAILURES PRESENT (see above)"
fi
exit "$FAIL"
