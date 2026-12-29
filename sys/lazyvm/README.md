# sys/lazyvm — LazyVM v0.2 guest artifacts

Rebuild/verify everything with:

    python3 sys/lazyvm/make_guest.py            # rebuild
    python3 sys/lazyvm/make_guest.py --verify   # check only

Inputs: `sys/artifacts/initramfs-virt` (Alpine busybox userland),
`sys/arch/artifacts/modloop-virt` (ext4 module stack — the stock
initramfs has no ext4), `sys/virt-sh.dts` / `sys/virt-smp-sh.dts`
(machine templates). Sizes + sha256 of all outputs are pinned in
`manifest.json`; `ios/build_lazyvm_ipa.sh` verifies against it.

## Bundle resources (exact names, staged by build_lazyvm_ipa.sh)

| resource | source | notes |
|---|---|---|
| `Image.gz` | `sys/artifacts/Image` gzip -9 -n | runner inflates via zlib |
| `initramfs-lazyvm` | `sys/lazyvm/initramfs-lazyvm` | gzip'd cpio; load at 0x49000000 |
| `virt-lazyvm.dtb` | `sys/virt-lazyvm.dtb` | 1 CPU, `rdinit=/init` |
| `virt-lazyvm-smp.dtb` | `sys/virt-lazyvm-smp.dtb` | 2 CPUs, `rdinit=/init` |
| `rootdisk.ext4.gz` | `sys/lazyvm/rootdisk.ext4.gz` | 64 MiB ext4 seed, label `LAZYVM` |

v0.1 resources (`initramfs-virt`, `virt-sh.dtb`) are removed by the
build script, not kept. Swift: `Bundle.main.path(forResource:
"virt-lazyvm", ofType: "dtb")`, `"virt-lazyvm-smp"/"dtb"`,
`"initramfs-lazyvm"` (no extension), `"rootdisk.ext4"/"gz"`,
`"Image"/"gz"`.

Both DTBs' chosen `linux,initrd-start/end` = `0x49000000` ..
`0x49000000 + len(initramfs-lazyvm)` exactly. Never pair a DTB with a
different initramfs; rerun `make_guest.py` after any guest change
(it regenerates `sys/virt-lazyvm*.dts/.dtb`).

`rootdisk.ext4.gz` is a seed: inflate to a writable copy (Documents)
before attaching as virtio-blk, so guest writes persist across runs
and the bundle stays pristine.

## Guest behaviour

`/init` (pid 1 supervisor; Alpine original kept as `/init.alpine`):
mounts proc/sys/devtmpfs/devpts, `mdev -s`, loads
virtio_mmio/virtio_blk (modprobe, insmod fallback) and the injected
ext4 stack (crc16/mbcache/jbd2/ext4 via insmod by path), mounts
`/dev/vda` ext4 on `/mnt` if present (prints a note if no disk),
hostname `lazyvm`, prints `LAZYVM_READY` + `uname -a`, then respawns
a setsid shell on `/dev/ttyAMA0` (this busybox has no cttyhack;
exec'ing setsid from pid 1 would panic). `lazyvm-test` on PATH runs
the smoke test and prints `LAZYVM_TEST_OK`.

## Validation (2026-12-23)

QEMU (`virt,gic-version=2`, cortex-a72, 256 MiB, our DTB + initrd via
generic loader at 0x49000000): 1-CPU and 2-CPU boots reach
`LAZYVM_READY`, shell has job control, `lazyvm-test` prints
`LAZYVM_TEST_OK`, nproc 1/2 respectively. QEMU assigns
`virtio-blk-device` to the LAST mmio slot (0x0a003e00), not slot 0
(0x0a000000) that our machine implements, so the /dev/vda ext4 mount
proof used a throwaway test DTB with an extra node at 0x0a003e00:
`[vda] 131072 512-byte logical blocks`, `EXT4-fs (vda): mounted`,
README/hello.txt readable, write+sync OK. On LazyDBT's machine the
disk is at slot 0 as the shipped DTBs describe.

LazyDBT interp (`sysrun_host --mode interp`, shipped
`virt-lazyvm.dtb` + `initramfs-lazyvm` + rootdisk copy as
`--virtio-blk`): full pass in 260.5 s wall — `[vda] 131072 512-byte
logical blocks`, `EXT4-fs (vda): mounted`, `LAZYVM_READY`, injected
`lazyvm-test` -> `LAZYVM_TEST_OK`, virtio-blk 12 requests 0 errors,
exit 0. DBT-mode and on-device runs are the runner lane's proof.
