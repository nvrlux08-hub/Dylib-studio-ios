# Guest program ABI (shared: tests + benchmarks)

One convention for every guest blob in this project, aligned with
`bench/guest/guest_main.c` / `bench/include/bench_common.h`.

## Memory layout

| Region | Guest VA | Size |
|---|---|---|
| Guest blob (code+rodata+data+bss) | `guest_base` = `0x10000000` | ≤ 64 KiB |
| Scratch | `guest_base + 0x10000` | 12 MiB |
| Stack | top of window, SP = `guest_base + guest_size - 16` | grows down |
| Whole window | `guest_base` | `guest_size` = 16 MiB (`0x01000000`) |

Blobs are position-independent (linked at VMA 0, `-fPIC`, adrp/adr only,
no relocations), so an embedder may load a blob at a different
`guest_base`; the harness and benchmarks use the layout above.

## Entry

- Entry PC = `guest_base` (blob offset 0, `_start`).
- `x0` = scratch guest address, `x1` = scratch size.
- SP = `guest_base + guest_size - 16` (16-byte aligned), set by harness.
- All other registers zero, NZCV/FPCR/FPSR zero, v0–v31 zero.
- Guest code must not rely on anything outside the window; accesses
  outside trap `DBT_TRAP_MEM_FAULT` with precise fault address.

## Exit / result

- Exit with `svc #0`. The harness sees `DBT_TRAP_SVC` with state synced
  and PC pointing at the `svc` instruction.
- Result convention (both, belt and braces):
  - `x0` = result value (tests: 0 = pass, nonzero = failing check id;
    C guests: checksum).
  - `[scratch]` = result value, `[scratch + 8]` = status (0 = ok).
- `brk #n` is also a valid exit for trap tests (harness expects
  `DBT_TRAP_BRK`); normal guests use `svc #0`.
- Before `svc`, set `x8 = 9999` (invalid Linux syscall number) so the
  same blob can run natively under qemu-aarch64 Linux for the native
  comparison leg: the `svc` returns `-ENOSYS` and execution falls
  through to a `ret`. Under DBT/interpreter the `svc` traps and the
  fallthrough is never reached. The test runtime
  (`tests/guest/guest_runtime.c`) does this; hand-written asm tests
  that want a native leg must do it too and preserve callee-saved
  registers / balance SP like a normal function.

## Building guests

```
clang --target=aarch64-linux-gnu -O2 -nostdlib -ffreestanding -fPIC \
  -fno-stack-protector -mno-outline-atomics -c guest.c
ld.lld -T tests/guest/guest.ld --no-undefined -o guest.elf runtime.o guest.o
llvm-objcopy-23 -O binary guest.elf guest.bin
```

`-mno-outline-atomics` keeps atomics inline (LSE/exclusives) instead of
calling libgcc helpers that would read TPIDR_EL0 / use futexes.
Baseline `-march=armv8-a` unless a test explicitly targets an extension
(LSE tests use `armv8.2-a+lse`); everything a guest emits must be in the
DBT/interpreter coverage matrix or trap precisely.

Native-execution note: the harness calls `_start` with x30 = return
address (AAPCS). Guests that use `bl`/`blr` must save/restore x30
themselves; under DBT/interpreter the exit SVC traps first, but
natively the SVC returns -ENOSYS and execution falls through to `ret`.
