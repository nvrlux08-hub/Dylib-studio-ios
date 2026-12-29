# LazyVM (iOS prototype, v0.1)

Alpine Linux (`rdinit=/bin/sh`) booted on-device in LazyDBT system
mode: DBT core (`src/`) + machine model (`sys/machine.c`) + boot
harness (`sys/boot_harness.c`), 1 vCPU, 256 MiB guest RAM, PL011
serial console in SwiftUI. Bundle `com.lazy.arm64dbt.vm`.

Build: `../build_lazyvm_ipa.sh` (syncs core/machine copies into
`Sources/CVM/`, gzips `sys/artifacts/Image`, xtool build, signs via
`../tools/package_lazyvm_ipa.py`, delivers
`~/workspace/your_files/arm64-dbt/LazyVM.ipa` + notes there).

Hand-written here: `Sources/CVM/vm_jit.c` (JIT claim, 64→32→16 MiB
ladder, both-ends execute self-test), `vm_runner.c` (sysrun adapted:
vCPU thread, UART ring, zlib Image inflate), `include/cvm.h`,
`Sources/LazyVM/LazyVMApp.swift` (console UI). JIT Swift files are
adapted copies of DBTBench's; the helper appex source is shared
(`../DBTJITHelper/`, re-identified at packaging).

Synced copies in `Sources/CVM/` (`dbt_*`, `machine.*`,
`boot_harness.*`) are overwritten every build — edit `src/`/`sys/`,
never the copies. DBTBench build/packaging are untouched.
