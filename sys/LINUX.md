# Linux boot feasibility — artifacts verified 2026-12-22

**Verdict: artifacts obtainable, proven bootable — including under
LazyDBT (2026-12-22).** Interpreter oracle: earlycon, banner,
PSCI v1.1, arch timer IRQs, initramfs unpack, `Run /init as init
process` (`logs/interp-linux-boot.log`, `make linux-interp`).
DBT translated code (aarch64 harness under qemu-aarch64-static):
earlycon, banner, PSCI, timer, initramfs unpack, `Run /init as
init process` at guest t=197.6 s within a 260 s wall timebox
(`logs/dbt-linux-boot.log`); DBT-under-qemu-user runs slower
than the host interpreter, so guest time dilates and the
emergency shell was not reached in the timebox — not claimed. Fixes the kernel demanded, in
order: ID_AA64MMFR0 TGran4=0 (supported), TPIDRRO_EL0 writable
from EL1, MSR DAIF sysreg key, OSDLR_EL1, debug BP/WP regs RAZ/WI,
plus two pre-existing bugs it exposed (interpreter 32-bit CMP
truncating SP; MRS DAIF lsl encoding in the emitter). The
extracted Image + initramfs were booted under qemu-system-aarch64
8.2.2 `-machine virt,gic-version=2 -cpu cortex-a72 -m 512M`
(2026-12-22): Linux 6.6.134-0-virt reached `Run /init as init
process`, Alpine Init 3.10.1, and an initramfs emergency shell
(boot-media mount failed as expected: no modloop/media attached).
That proves the artifacts on this machine class, not the DBT.

## Kernel + initrd (Alpine virt, aarch64)

| Artifact | URL | Size | SHA-256 |
|---|---|---|---|
| vmlinuz-virt | https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/aarch64/netboot/vmlinuz-virt | 9,212,416 | `573d0eb4713fc7b631e7242a95fa9d048c60365993658b24d5106a69d0a0e7f2` |
| initramfs-virt | https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/aarch64/netboot/initramfs-virt | 8,791,628 | `90f5159c2cbf81b5d6ad7b14a314815589a7077d0e8fa4e8aa0403c3fef458ae` |
| modloop-virt (modules, optional) | https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/aarch64/netboot/modloop-virt | 15,863,808 | not downloaded |

Notes, verified by inspection. Artifacts are now cached locally in
`sys/artifacts/` (gitignored, ~52 MB; `sys/fetch_artifacts.sh`
re-fetches and hash-verifies, `sys/extract_image.py` extracts):
- `vmlinuz-virt` is an **EFI zboot** image (`MZ..zimg`, payload type
  `gzip` at offset 0xc970, payload size 9,152,370). QEMU `-kernel`
  may or may not accept zboot directly depending on version; the
  reliable route for both QEMU and LazyDBT is extracting the raw
  Image: gzip-decompress the payload → **34,406,400-byte raw arm64
  Image**, SHA-256
  `f8fbdc03e49084b03518c35f13c7a1295a8f7d5bc5ac47f8af1ee4b9f061fa1f`,
  header verified: magic `ARM\x64`, text_offset 0, image_size
  0x20d0000, flags 0xa (little-endian, 4K pages). Extraction is
  6 lines of Python (zlib wbits=31 on the payload slice); re-derive
  offsets from the zboot header fields at +8/+12, don't hardcode.
- `initramfs-virt` is gzip'd cpio (newc, 23.9 MB uncompressed),
  Alpine userland with busybox init — enough for a shell prompt
  proof without any block device.
- Alpine virt kernel is built for virtualization: PL011, GICv2/v3,
  virtio-mmio, arch timer all built-in (not modules) in the virt
  flavour. If a driver turns out modular, modloop-virt + Alpine's
  initramfs module loading covers it, or fall back to Debian below.

## Alternative: Debian arm64 kernel

`linux-image-6.12.107+deb13-arm64_6.12.107-1_arm64.deb` (92,902,468 B)
at https://deb.debian.org/debian/pool/main/l/linux-signed-arm64/ —
contains `boot/vmlinuz-6.12.107+deb13-arm64` (raw Image + EFI stub)
plus modules. Heavier download, same boot protocol. Note the `-16k`
variant exists in the same pool — that is the 16K-granule test target
for later; do not use it for the first boot.

## DTB — written and validated 2026-12-22

`sys/virt.dts` is hand-written to match `machine.h` (not QEMU's
dumpdtb blob: no PCIe/flash/fw-cfg/PL031, one virtio-mmio slot, one
CPU) and compiles with dtc 1.7.0 (`make dtb`, 1,816-byte virt.dtb):
memory@40000000 256 MiB, cpu@0 cortex-a72 enable-method psci,
GICv2 @08000000/08010000, pl011 @09000000 SPI 1, timer PPIs
29/30/27/26, virtio_mmio @0a000000 SPI 16, psci `method = "hvc"`,
chosen bootargs `console=ttyAMA0 earlycon=pl011,0x09000000` +
linux,initrd-start/end = 0x49000000/0x4986264c.

Validated under qemu-system-aarch64 8.2.2 with **our** DTB
(`make qemu-dtb`, log `sys/logs/qemu-dtb-boot.log`): no `-initrd`
and no `-append` — initrd placed by generic loader at 0x49000000 so
the chosen node is the kernel's only source for initrd location and
bootargs. Result: `Machine model: LazyDBT virt (EL1 system mode)`,
command line from chosen, arch_timer 62.50 MHz, PL011 ttyAMA0,
`Freeing initrd memory: 8584K`, `Run /init as init process`,
Alpine Init 3.10.1, initramfs emergency shell (boot-media mount
fails as expected). Initrd sits at 0x49000000, not 0x48000000,
because QEMU loads a `-dtb` blob at RAM-base+128 MiB and collided.

Virtio caution stands: the DTB advertises the slot, so under LazyDBT
the machine must be created with `virtio_device_id=0` (boot harness
default) until the stub grows a data path, else Linux binds a block
driver that times out.

## Boot sequence when system mode lands

1. RAM 256 MiB @0x40000000. Load Image at 0x40000000+text_offset
   (0 for Alpine; honour the header generally, 2MiB-aligned base).
2. initrd at 0x49000000; DTB at 0x47000000 (8-byte aligned).
   Implemented + unit-tested in `sys/boot_harness.{c,h}` (39 checks,
   x86_64 + aarch64): header/FDT parse, placement/overlap/chosen
   validation, PL011 TX to stdout/file, §7 core callbacks
   (bus/IRQ/tick/WFI/timer). `sys/boot_main --uart-smoke` loads the
   real artifacts and prints plan + reset state.
3. Reset EL1h, DAIF masked, MMU off, x0=DTB, x1=x2=x3=0.
4. Proof bar: PL011 output through `Run /init as init process` to a
   shell. First failure points to expect, in order: sysreg traps
   (log EC/ISS), TLBI range ops, DC ZVA, CNTKCTL gating, GIC
   priority/EOI corner, virtio probe timeout.

## Phase 5 results (2026-12-22)

Shell: Alpine `/init` emergency shell not reached in timebox
(nlplug-findfs boot-media scan very long once its SXTL SIGILL
was fixed; interp reached Mounting boot media + vda bind).
Proven instead with `rdinit=/bin/sh` (`virt-sh.dts`): prompt,
typed echo/uname, interp 89 s wall, DBT 395 s wall
(qemu-aarch64-static host), `logs/{interp,dbt}-linux-shell.log`.
Input is pattern-timed (`--input-after '~ #'` + ESC[1;1R cursor
reply for busybox lineedit). Three userland blockers fixed on
the way: STXR-to-COW must fault (musl lock spin), SSHLL/USHLL
missing (SIGILL), IRQ unmask-point polling + PL011 RT-latch
clear on FIFO drain (RX input starved/wedged otherwise).

Virtio-blk in Linux: `modprobe virtio_mmio virtio_blk` binds,
`[vda] 32768 512-byte logical blocks`. Initramfs ships no
ext2/ext4 (vfat/squashfs/overlay only), so mount proof is a
16 MiB vfat image: interp mounts /dev/vda, cats HELLO.TXT
("hello from virtio-blk vfat", 36 requests 0 errors); DBT
reaches FAT-fs mount within 600 s, cat not printed in timebox.
Bare-metal m_virtio covers ext2 superblock read + write/flush/
read-back + IRQ under interp/DBT/qemu-system.

Linux SMP not attempted; `virt-smp.dts` (cpu@1, psci) ready,
bare-metal l_smp proves 2-vCPU PSCI/IPI/atomics/TLBI shootdown.

## Final-push results (2026-12-22)

- Sys-insn profile before inlines (DBT, rdinit shell milestone):
  insn_exits 4,390,905 — SP_EL0 3,796,500, MSR DAIF 240,012,
  DAIFClr 46,939, ID_AA64ISAR0 53,928, DC ~16k
  (logs/dbt-shell-profile-before.log). After inlines, a loaded
  1200s run timed out in wait_for_initramfs at insn_exits 294,049
  with daif exits 0 and SP_EL0 absent from top encodings (timer
  CNTV_CVAL/CTL now dominate); same-milestone after-proof pending
  clean rerun (logs/dbt-shell-profile-after.log).
- Linux SMP interp: proven — `smp: Brought up 1 node, 2 CPUs`,
  shell SMPHELLO42 (logs/interp-linux-smp-shell.log, virt-smp-sh.dtb).
- Linux SMP DBT: both CPUs online in log (CPU1 booted, Brought up
  1 node, 2 CPUs), shell not reached in timebox
  (logs/dbt-linux-smp-shell.log).
- Alpine /init emergency shell: not reached. usbdelay=1 interp
  900s timeout at Mounting boot media; root=/dev/vda (vfat,
  virtio-blk) interp 900s timeout at Mounting root. Blocker:
  nlplug-findfs device scan/modprobe storm is CPU-bound under
  emulation, not a timeout wait (logs/interp-alpine-init-*.log).
  DTBs: virt-smp-sh.dtb, virt-init.dtb, virt-init-root.dtb.
