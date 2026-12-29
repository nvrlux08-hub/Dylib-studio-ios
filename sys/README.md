# sys/ — Phase 4/5 system mode (implemented 2026-12-22)

EL1 system mode is implemented in the core (`src/dbt_sys.{c,h}`
shared walker/exception/sysreg/PSCI, software TLB + (PC,EL,ASID)
block cache in translated code, interpreter oracle). This
directory holds the machine model, DTB, boot harness, kernels and
the `sysrun` runner. Proof: 14/14 kernels PASS under interpreter,
DBT (qemu-aarch64-static) and qemu-system, interp-vs-DBT UART
byte-identical (`./run_kernels.sh`); Alpine Linux 6.6.134
reaches a shell prompt with typed commands under both engines
via `rdinit=/bin/sh` (`virt-sh.dts`,
`logs/{interp,dbt}-linux-shell.log`) and mounts a virtio-blk
vfat image under the interpreter (DBT reaches FAT-fs mount in
timebox). Alpine `/init` emergency shell not reached in
timebox (nlplug-findfs scan) — see LINUX.md Phase 5 results.
Contents:

- `SYS_DESIGN.md` — EL0/EL1 exception model, stage-1 MMU + software
  TLB fast path, sysregs, TLBI/block invalidation keyed (PC,EL,ASID),
  QEMU contrast, Linux boot checklist, and the core API extensions
  needed from the `src/` owner (§7).
- `machine.{c,h}` — standalone machine model: RAM @0x40000000, PL011
  UART (8 KiB RX ring), GICv2 (banked SGI/PPI, SPI target masks,
  SGIR), per-CPU generic timer, virtio-mmio virtio-blk (queue,
  descriptor chains, read/write/flush/IRQ). Multicore to 4 vCPUs,
  mutex-serialised devices, atomic RAM bus. Map matches QEMU
  `virt,gic-version=2`. Host-portable C11 (x86_64 + aarch64).
- `virt.dts` / `virt.dtb` — hand-written device tree for the machine
  (256 MiB RAM, 1× cortex-a72 + PSCI hvc, GICv2, PL011 SPI1, timer
  PPIs, virtio-mmio SPI16, chosen bootargs + initrd range).
  `make dtb` (dtc). Validated: Alpine boots under qemu-system with
  this DTB only (no `-initrd`/`-append`) to the emergency shell —
  `logs/qemu-dtb-boot.log`, `make qemu-dtb`.
- `boot_harness.{c,h}` + `boot_main.c` — Linux loader: Image header
  + FDT chosen parsing, placement/overlap validation (kernel at
  RAM+text_offset, DTB 0x47000000, initrd 0x49000000), load into
  machine RAM, PL011 TX to stdout/file, reset state (EL1h, DAIF
  masked, x0=DTB) and the §7 core callback table (bus, IRQ/FIQ,
  tick, WFI wait, timer sysregs) ready for DBT integration.
  Virtio DeviceID defaults to 0 (see virt.dts caution).
- `tests/` — host unit tests: `test_machine.c` 94 checks (UART,
  GIC incl. multicore banking/SGI/SPI routing, per-CPU timer,
  virtio-blk chains/IRQ/errors), `test_boot_harness.c` 39 checks,
  `test_dbt_sys.c` 46 checks. `make test`.
- `kernels/` — fourteen bare-metal proof kernels (the original
  eleven plus l_smp 2-vCPU PSCI/IPI/atomics/TLBI-shootdown,
  m_virtio virtio-blk, n_excl EL0 COW STXR fault) with expected
  UART output. `make kernels`, `make qemu`.
- `sysrun.c` — runner: `--mode interp|dbt --kernel kernels/X.bin`
  or `--linux artifacts/Image virt.dtb artifacts/initramfs-virt
  --log logs/... [--input-after PAT --input STR] [--exit-after PAT]
  [--smp N] [--virtio-blk IMG] [--trace-undef] [--sample-pc]`.
  vCPUs run on host threads; secondaries start via PSCI CPU_ON.
  DBT leg is aarch64 (`make sysrun_a64`, qemu-aarch64-static);
  interp leg runs on host (`make sysrun_host`).
- `LINUX.md` — Linux artifacts (Alpine virt: URLs, sizes, pinned
  SHA-256), DTB validation, and the LazyDBT boot results.
- `artifacts/` — cached vmlinuz-virt + initramfs-virt + extracted
  raw Image (gitignored; `fetch_artifacts.sh` re-fetches and
  hash-verifies, `extract_image.py` does the zboot extraction).
- `INTERP_SYS.md` — design for the `dbt_interp` EL1 oracle
  (implemented as designed: shared `src/dbt_sys.{c,h}`).
- `logs/` — boot validation logs.

Next steps: Alpine /init emergency shell (nlplug-findfs scan
time), Linux SMP boot (virt-smp.dts ready), SP_EL0 inline to cut
sys-insn exits, DBT cat-after-mount within timebox. See
DESIGN.md Phase 5 section.
