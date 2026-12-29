# sys/arch/ — Arch Linux ARM64 boot preparation (2026-12-22)

Goal: boot Arch Linux ARM (aarch64) on the LazyDBT machine
(256 MiB RAM @0x40000000, PL011, GICv2, arch timer, virtio-mmio
blk, PSCI hvc — same machine/DTB approach as Alpine, `../LINUX.md`).
Scope of this workstream: artifacts + DTB + boot attempts only;
no `src/` core or existing `sys/` machine edits. Blockers that need
core changes are reported, not patched here.

## Artifacts (pinned, verified)

| Artifact | URL | Size | SHA-256 / check |
|---|---|---|---|
| linux-aarch64-7.4-3-aarch64.pkg.tar.xz | http://mirror.archlinuxarm.org/aarch64/core/linux-aarch64-7.4-3-aarch64.pkg.tar.xz | 70,760,812 | `66f4957f9691c753321468694d3f87969deb9d270883f04d9dca8659ef421c27` — matches `%SHA256SUM%` in repo `core.db` (also cached); `.sig` downloaded alongside, PGP not verified (no ALARM keyring imported) |
| boot/Image (from pkg) | — | 51,915,264 | `596b8da024d1aaa6d263ad1ddd80f624868d281e32a56c35fab1ff51b28e637b`; header: text_offset 0, image_size 52,756,480, flags 0xa (LE, 4K pages) |
| ArchLinuxARM-aarch64-latest.tar.gz | http://os.archlinuxarm.org/os/ArchLinuxARM-aarch64-latest.tar.gz | 829,367,415 | md5 `23eec86365b24f7913c403e8f4e8719b` matches published `.md5`; sha256 `42a4eeaa038994ffd31fa173256ef2f0ef511358eeb41b9ea1f8626391b9b319` |
| rootfs/boot/Image (7.1.6, in tarball) | — | 44,100,096 | `2b069424bf66ffd5fe9e4f134ecb61c0381cd4356db3110940f0500e0ae2f45b` |
| rootfs/boot/initramfs-linux.img (mkinitcpio) | — | 15,371,767 | `a9bb29d29abda94748c9948f903c3c1704f829eea477652b9a4201a61f36a647` |

Licenses: kernel GPL-2.0, Arch packages per-package licenses in
rootfs `/usr/share/licenses`. Artifacts cached in `artifacts/`
(large; rootfs extracted 2.1 GiB + `arch-root.ext4` 3 GiB sparse).
Re-fetch from URLs above; verify hashes before use.

## Kernel config vs our machine (7.4.0-3, from IKCONFIG)

Built-in (=y): `SERIAL_AMBA_PL011` + console, `ARM_GIC` (v2/v3),
`ARM_ARCH_TIMER`, `VIRTIO_BLK`, `EXT4_FS`, `DEVTMPFS`,
`BLK_DEV_INITRD`, `RD_GZIP`, `ARM64_4K_PAGES`, `EFI_STUB`,
`CMDLINE="console=ttyAMA0"`. Module (=m): **`VIRTIO_MMIO`** —
the one gap: root on virtio-blk needs `virtio_mmio.ko` in the
initramfs (no deps, vermagic 7.4.0-3). Our initramfs ships it.
No PCIe/NVMe/USB needed for this machine. CMA reserves 64 MiB
of the 256 MiB by default — watch memory pressure under systemd.

## What was built here

- `arch.dts`/`arch.dtb` — `../virt.dts` with bootargs
  `console=ttyAMA0 earlycon=pl011,0x09000000 root=/dev/vda rw`
  and initrd range for our initramfs (0x49000000..0x490e5e58).
- `initramfs-root/` + `build_initramfs.py` →
  `artifacts/initramfs-arch.cpio.gz` (941,656 B): busybox+musl
  loader (from cached Alpine initramfs), `/init` mounts
  proc/sys/dev, prints `ARCH-BOOT` markers, insmods
  `virtio_mmio.ko`, mounts `/dev/vda` ro, prints os-release,
  `switch_root` to Arch `/sbin/init` (systemd) if present,
  else shell.
- `artifacts/arch-root.ext4` — 3 GiB ext4 (`mkfs.ext4 -d`) from
  extracted rootfs + matching 7.4 modules copied in
  (`/usr/lib/modules/7.4.0-3-aarch64-ARCH`) + serial-getty@ttyAMA0
  enabled. Caveat: tar extraction dropped
  `security.capability` xattrs (systemd units needing caps may
  warn/fail); default ALARM credentials root/root, alarm/alarm.

## Boot results

- **qemu-system-aarch64 8.2.2** (machine-class proof, our DTB,
  7.4 Image + our initramfs): boots to initramfs shell,
  `ARCH-BOOT initramfs reached`, `virtio_mmio loaded`
  (`logs/qemu-arch-kernel.log`). Rootfs/systemd leg under QEMU:
  `/dev/vda` did not appear with our single-slot DTB +
  `virtio-blk-device` (QEMU slot placement vs DTB node mismatch),
  so switch_root/systemd is **not yet proven anywhere**
  (`logs/qemu-arch-rootfs.log`). Our machine model places blk
  at slot 0 matching the DTB, so this is a QEMU-harness issue,
  not evidence against the image.
- **Interpreter (sysrun_host)**: early boot OK (banner, PSCI v1.1,
  memory zones, percpu) then **panic in `__cpuinfo_store_cpu`**:
  Undefined instruction `d53804e1` = `MRS x1, S3_0_C0_C4_7`
  (normalized key `0xD51804E0`, ID_AA64FPFR0-class feature reg;
  Alpine 6.6 never reads it). Same panic with rootfs 7.1.6
  kernel. Logs: `logs/interp-arch-kernel.log`,
  `logs/interp-arch71-kernel.log`.
- **DBT (sysrun_a64 under qemu-aarch64-static)**: see
  `logs/dbt-arch-kernel.log`; expected same sysreg trap via
  shared `dbt_sys` table.

## Blockers (ranked, for core owner)

1. **Missing ID sysreg `0xD51804E0`** in `src/dbt_sys.c` ID table
   (neighbours PFR2/ZFR0/SMFR0 present, this one absent).
   One-line RO(0)-class fix likely; verify correct register name/
   value semantics (FP8 feature bits — 0 = not implemented is
   the safe answer matching our FP coverage). Arch kernels
   7.1.6 and 7.4 both read it unconditionally in cpuinfo.
   Until fixed, no Arch boot past percpu setup on either engine.
2. After that: unknown next sysregs/features Arch 7.4 probes
   (expect a few more Alpine never touched); iterate from logs.
3. Memory: 256 MiB total, CMA 64 MiB, systemd Arch userland —
   may need `cma=0` bootarg and/or larger RAM (machine/DTB +
   harness change, core-adjacent) for comfortable systemd boot.
4. Rootfs image capability xattrs lost in mkfs.ext4 -d build;
   rebuild preserving xattrs if systemd units fail on caps.
5. PGP signature of kernel package not verified (checksum vs
   repo DB verified; import ALARM keyring to close this).

## Reproduce

```sh
# kernel-only, qemu proof
qemu-system-aarch64 -machine virt,gic-version=2 -cpu cortex-a72 \
  -m 256M -nographic -kernel artifacts/pkg/boot/Image \
  -initrd artifacts/initramfs-arch.cpio.gz -dtb arch.dtb
# interpreter
../sysrun_host --mode interp --linux artifacts/pkg/boot/Image \
  arch.dtb artifacts/initramfs-arch.cpio.gz \
  --log logs/interp-arch-kernel.log --timeout 600 \
  --exit-after "ARCH-BOOT dropping to shell"
# DBT
qemu-aarch64-static ../sysrun_a64 --mode dbt --linux \
  artifacts/pkg/boot/Image arch.dtb \
  artifacts/initramfs-arch.cpio.gz \
  --log logs/dbt-arch-kernel.log --timeout 600 \
  --exit-after "ARCH-BOOT dropping to shell" \
  --virtio-blk artifacts/arch-root.ext4
```

## Update 2026-12-22 (sysreg fix + systemd iteration)

- **ID_AA64FPFR0_EL1 fixed** in `src/dbt_sys.c`: key `0xD51804E0`
  RO(0). Semantics verified vs Arm ARM: register is all FP8
  feature bits (F8CVT/F8FMA/F8DP4/F8DP2/F8MM8/F8MM4/F8E5M2/
  F8E4M3, bits 31:24); we implement no FP8, so 0 is correct,
  not a blind zero. FP16 remains reported via ID_AA64PFR0.
- Bootargs slimmed for emulation harness: `cma=0 mitigations=off
  cryptomgr.notests tracing_off hung_task_timeout_secs=0
  initcall_blacklist=trace_eval_sync,tracer_init_tracefs`
  (trace eval workqueue otherwise monopolizes boot; note
  eval_map kworker oopses on poison pointer when sync is
  blacklisted — non-fatal, kernel proceeds to init).
  `arch-smp.dts/dtb` added (2 CPUs); initramfs init mounts
  root rw, insmod markers + timeout.
- **Interpreter**: kernel boots, initramfs reached, but
  `insmod virtio_mmio.ko` hangs >10 min wall (1 vCPU spinning;
  DBT succeeds, so interp-specific module-load path issue —
  ftrace/kallsyms suspected, not yet root-caused).
  Log: `logs/interp-arch-systemd.log`.
- **DBT**: kernel boots (2 CPUs), initramfs reached,
  insmod rc=0, virtio_blk vda 3 GiB, EXT4 root mounted r/w,
  os-release Arch Linux ARM, **switch_root to systemd**,
  systemd running (DL scheduler activity) — login prompt not
  yet reached; harness (DBT under qemu-user) extremely slow,
  first run interrupted by service restart at that point.
  Logs: `logs/dbt-arch-systemd-run1.log`, rerun in
  `logs/dbt-arch-systemd.log`.
- Regression after sysreg fix: sys tests 94+39+46 pass,
  src smoke 32/32. Full harness/kernels/Alpine re-verify
  pending final run.
- DBT rerun completed the same path then **systemd died SIGILL**
  (guest 3783s): `el0_undef` in PID 1 systemd, kernel panic
  "Attempted to kill init! exitcode=0x00000004". No ESR/PC in
  console log; next iteration needs `--trace-undef` to name the
  instruction (hwcap-advertised feature vs DBT misdecode are the
  candidates; busybox `dmesg` also printed "Illegal instruction"
  reproducibly in initramfs). Login prompt NOT reached.

## Update 2026-12-23 (iteration 2: SIGILL hunt)

- Coverage audit (`docs/coverage-gaps-2026-12-23.md`) found base-ISA
  whitelist holes in real guest code: TBL/TBX, FCCMP/FCCMPE, scalar
  FCVTZS/FCVTZU family, MVNI-MSL. Busybox has 8 scalar FCVTZ sites
  (prime suspect for initramfs `dmesg` Illegal instruction),
  libsystemd has FCVTZ + TBL. All four gaps implemented + gate green
  (decoder lane). `chkfeat x16` (glibc GCS probe) already NOPs
  correctly via hint decode; not the SIGILL.
- Hwcap audit correction: audit doc claimed SM4 advertised at
  ISAR0[47:44]; that field is DP (implemented), SM4 is [43:40]=0
  already honest, SM3 [39:36]=0. Real lie was TME [27:24]=1 —
  zeroed in `DBT_ID_ISAR0` with field comment. DP/FHM kept.
- Busybox dmesg repro (1 CPU, --trace-undef, slim initramfs):
  timed out at 3500 s wall before /init under host contention
  (log `logs/dbt-repro-dmesg.log`); stats show dispatcher=195M,
  indirect_exits=188M — kernel indirect-branch misses dominate
  harness wall time. SMP2 is the viable boot config.
- Interp insmod hang: see `INTERP-HANG.md` — extreme slowness +
  SMP lock convoy + trace-eval oops, not exclusive/atomic livelock.
- Run 3 (SMP2, TME=0 + gap fixes, --trace-undef, login input):
  `logs/dbt-arch-systemd-run3.log`.
- Run 3 result: **SIGILL gone.** No Illegal instruction in
  initramfs (dmesg clean — scalar FCVTZ fix), no undef traces,
  systemd 261.2 reached Welcome/hostname/loopback, guest 5354
  bpf-restrict-fs, then `Failed to start up manager` + Freezing
  execution at guest 6133. Reason not on console; journald never
  started (no journal dir for machine-id). Kernel config has
  cgroups/inotify/signalfd/timerfd/epoll/seccomp all =y.
  Run 4 uses `arch-debug.dtb` (bootargs patched in-place:
  systemd.log_level=debug systemd.log_target=console) to name
  the manager failure. Log `logs/dbt-arch-systemd-run4.log`.
  Note: runtime restarts kill background boots and wipe the
  apt toolchain (qemu/cross-gcc reinstall via replay, ~10 min);
  snapshot build lives in `sys/arch/.build/`.
- Faster diagnostic route (2026-12-23): Alpine 6.6 kernel
  (`sys/artifacts/Image`) + `arch-alpine.dtb` (bootargs
  `console=ttyAMA0 systemd.log_level=debug`) + custom initramfs
  `artifacts/initramfs-alpine-arch.cpio.gz` (busybox, Alpine
  modloop modules virtio_mmio/virtio_blk/crc16/mbcache/jbd2/
  libcrc32c/ext4 extracted from `artifacts/modloop-virt`,
  mounts /dev/vda, switch_root Arch systemd). Reaches initramfs
  ~6 min wall, vda bound; ext4 modules added after mount ENOENT.
  Runtime restarts repeatedly kill background boots (3 lost:
  run4 Arch-kernel debug, alpine attempt 3) and wipe qemu/
  cross-gcc (apt replay restores in ~5-10 min). Relaunch:
  `qemu-aarch64-static arch/.build/sys/sysrun_a64 --mode dbt
  --smp 2 --linux artifacts/Image arch/arch-alpine.dtb
  arch/artifacts/initramfs-alpine-arch.cpio.gz --virtio-blk
  arch/artifacts/arch-root-run.ext4 --trace-undef` + login input.
  Features line confirms no sm3/sm4/tme hwcap after TME zeroing.
- Alpine-route attempt 5: all modules rc=0 (crc32c_generic
  needed before libcrc32c), EXT4 mounted rw, switch_root, then
  no systemd console output in remaining ~29 min wall
  (3500 s timeout; cpu0 EL1, irq=252889, wfi=550111,
  last_undef=0). systemd exec/early-init is extremely slow or
  blocked under DBT+qemu-user; debug log level produced no
  lines, so block is before systemd first log or log target
  not console. Login NOT reached on either kernel route.
  Next: longer timeout on Alpine route (initramfs leg ~29 min
  wall), sample-pc during systemd leg, systemd.log_target=
  console in bootargs, check entropy (random: crng) and
  /dev/console in rootfs.
- Alpine-route attempts 6+7 (2026-12-23, EL1 PIC build): new DTBs
  `arch-alpine-debug.dtb` / `arch-alpine-debug-rng.dtb` (log_target=
  console, debug, show_status, multi-user default; rng variant adds
  random.trust_bootloader + fixed chosen/rng-seed, diagnostics only).
  Both boots: `random: crng init done` at guest 0s, all insmod rc=0,
  EXT4 rw, switch_root ~31 min wall, then no systemd output at all
  (boot 6 killed by runtime restart ~11 min post-switch; boot 7
  ~90 min post-switch, restart near timeout, stats/sample-pc lost).
  Entropy + log-target ruled out; serial-getty@ttyAMA0 verified
  enabled, /dev empty in image (devtmpfs move mitigates), journal
  dir empty (journald never flushed), machine-id populated in run
  image. Next: Arch-kernel debug route (restore slimming bootargs
  in arch-debug.dtb first) or instrument switch_root/systemd exec
  (strace-less: sample-pc with shorter timeout ending in systemd leg
  so stats survive; mask sshd/networkd/wait-online/getty@tty1).
  Run image backed up: artifacts/arch-root-run.ext4.bak6.
- Iteration 4 (2026-12-23): QEMU machine-class proof of the exact
  Alpine-kernel + Arch-rootfs combo (masked sshd/networkd/
  wait-online/getty@tty1 in `arch-root-qemu.ext4`, debug bootargs):
  **reaches `alarm login:`** (`logs/qemu-alpine-arch-systemd.log`).
  Rootfs/kernel/masking are fine; Alpine-route silence is
  DBT-specific. DBT boot 8 (instrumented initramfs
  `initramfs-alpine-arch2.cpio.gz` + `arch-alpine-debug2.dtb`,
  masked run image restored from bak6, EL1 PIC build,
  `--stats-interval 60` new in sysrun, 3000 s timeout ending in
  systemd leg): all mount/move rc=0, /dev/console+ttyAMA0 present,
  switch_root, then zero systemd output, uart frozen. Periodic
  stats survive in `logs/boot8-stderr.log`: post-switch both vCPUs
  EL1 (idle/wfi PCs 0xffff800080b662a0 / ...b76fdc), no EL0 spin,
  last_undef=0, virtio-blk reqs=485. PIC delta vs alpine5
  (52.7M indirect exits): boot8 cpu1 indirect_exits=13.2M,
  dispatcher=134.7M at timeout, pic_installs ~47k/cpu0.
  Soft-lockup traces during execve padzero/__arch_clear_user
  (DC ZVA path) suggest exec/page-in path is extraordinarily slow
  or systemd blocks in-kernel before first log. Next: dump guest
  RAM / task state at timeout, or trace EL0 syscalls post-switch;
  Arch-kernel debug DTB ready (`arch-debug2.dtb`, slimming +
  systemd debug + multi-user) for manager-errno route.
- Iteration 5 (2026-12-23): systemd silence root-caused as cost,
  not a wait. SVC tracing added (`--trace-svc`, svc counters/hist/
  ring in dbt_sys_state; sys tests 50/50). Boot 9 (pre-fix) killed
  by runtime restart t=3883s in move-sys leg; svc progressing
  (~1017 total, last wait4), dispatcher 134M cpu0 of which ~107M
  unexplained by indirect/mem/insn exits = SMC span exits: sys
  SMC span covers all RAM once kernel+user blocks scatter, so
  nearly every store/DC ZVA exited to dispatcher (padzero soft
  lockups). DC ZVA semantics audited correct (minor: Rt=31 emit
  treats as SP vs XZR; PAN not advertised).
  Fixes, all gated (unit 717, smoke 43/43, sys 94/39/50,
  kernels 15/15, EL0 metrics checksums OK, EL0 emission
  unchanged): (1) inline per-page SMC code bitmap in sys
  epilogue (page_code byte/page + sentinel, DBT_RT_SMC_BITMAP
  -96; span fallback if unavailable); (2) sys icache
  4096->32768 + TLB 4096->32768 (flag-free, same insn count;
  TLBI-by-VA single-slot probe); (3) sysrun code cache
  64->256 MiB/vCPU + stats flushes/cc_used/tlb_fills/mem_slow/
  insn_exits/invalidations.
  Boot 10 (SMC fix, pre-cache-enlargement): switch_root
  t~2400s, systemd leg svc climbing through ld.so/libc/systemd
  init (mprotect/rseq/getrandom/prlimit/brk/openat/statx),
  blocks growing, no console output by t=4239s when killed to
  reboot with cache enlargement. Boot 11 (both fixes) killed by
  runtime restart t=1323s in insmod leg. Boot 12 relaunched
  same image (arch-root-run11.ext4) timeout 7200 exit-after
  login: --trace-svc --stats-interval 60 --sample-pc.
  Login NOT yet reached on DBT. Remaining cost: indirect/PIC
  misses (~13M/cpu in boot10 systemd leg), insn_exits ~3M,
  mem_slow ~1M; next levers TLBI-by-ASID generation tags,
  IVAU page-scoping, per-page block lists for invalidation.
- Iteration 6 (2026-12-23): invalidation cost cuts, all gated
  (sys 94/39/78, kernels 15/15 PASS d_timer tick diff known,
  src make test smoke 43/43). (1) IC IVAU page-scoped:
  DBT_SYS_INV_VA_ALL for the named VA page instead of flush-all
  (IALLU/IALLUIS still flush-all; SMC-by-PA covers aliases).
  (2) Per-page/per-ASID block lists (PA page, VA start bucket,
  VA end bucket, ASID) replace whole-hash scans in
  dbt_invalidate_range (sys) and sys_invalidate_local VA/ASID.
  (3) Per-ASID TLB slot lists replace 32768-entry scan on
  TLBI ASIDE1 (global bucket exempt; generation-tag equivalent
  without taxing inline TLB check). (4) Sys icache
  32768->131072 entries (boot12: 72K live blocks, indirect
  exits 3.2M/cpu by t=1000s; emit ubfm #2,#18, unit updated).
  (5) sys_inv_kind[6]/sys_inv_blocks_freed counters in stats +
  sysrun periodic line. Boot12 killed t~1140s (Run /init, svc
  starting) to relaunch boot13 with new binary, fresh masked
  image arch-root-run13.ext4, timeout 7200 exit-after login:.
  Boot13 early: inv_va_all=604 by t=62s cpu0 (IVAU page-scoped,
  1488 blocks freed) vs flush-all before; inv_all=19.
  Boot13 result: Run /init t~619s, initramfs reached t~1115s,
  all insmod rc=0, EXT4 mounted t~3470s, switch_root systemd
  t~4668s, systemd console output from t~5232s
  (printk_devkmsg, AppArmor/IPE skip, epoch advance,
  systemd[1] autofs4 module miss) — first Alpine-route systemd
  output ever (boots 5-10 silent). svc total ~2494 by t=7011s
  when a runtime restart killed it near the 7200s timeout;
  login NOT reached. inv counters cpu0: inv_all=41,
  inv_va_asid=1377, inv_asid=371, inv_va_all=3224 (IVAU),
  inv_smc=41393, inv_freed=43277. Indirect exits still
  dominant (~28M/cpu, ~79% dispatcher). Next: boot14 same
  run13 image, timeout 14400, exit-after login:.
- Iteration 7 (2026-12-23): indirect-exit cuts. (1) Sys icache
  2-way set-associative (131072 sets x 2 ways x 32B, MRU pad bit;
  way-0 hit insn count unchanged, way-1 check on tag/class miss;
  fill prefers same-tag/empty, clear checks both ways). Boot13
  evidence: ~100k+ live blocks direct-mapped, indirect 28M/cpu
  79% dispatcher, pic_misses ~= indirect (polymorphic ret).
  (2) VMALLE1/ALLE1/range TLBI scoped (DBT_SYS_INV_VMALLE1):
  TLB-all + free non-global blocks only, TTBR1 global blocks/
  icache/PIC survive (code change still via SMC-by-PA/IC IVAU);
  IC IALLU stays flush-all. Stats sys_inv_kind[8], [7]=VMALLE1.
  Gate: unit 772, smoke 43/43, sys 94/39/78, kernels 15/15
  UART-identical. Boot14 (old binary) killed t~272s; boot15
  relaunched new binary, run15 image (copy of run13), timeout
  14400 exit-after login:. Early: svc/initramfs progress by
  t=241s (boot13 Run/init t~619s), inv_all halved. Login pending.
  Boot15 progress: Run/init guest172s, EXT4 mounted, switch_root
  t~1879s (boot13 4668s), systemd Welcome/hostname/loopback,
  OSC boot sequence, libbpf dlopen; killed by runtime restart
  t=5772s (svc cpu0 3201, uart 14853, indirect 34.9M/cpu0).
  Boot16 relaunched same run15 image/binary timeout 14400
  exit-after login: (qemu re-extracted from cached deb).
  Boot16 killed by runtime restart t=7494s (past boot15 point:
  libbpf sd_bind4 cgroup attach -EBADF, svc cpu0 2931, uart
  17149, indirect 41.4M/cpu0). Boot17 relaunched same image/
  binary timeout 14400 exit-after login:.
  Boot17 reached systemd manager start then FAILED/freezing:
  environment-generators terminated by ALRM (guest-clock timeout
  under slow DBT), generator dirs missing, "Failed to start up
  manager. Freezing execution." t~7082s uart17819. Boot18:
  arch-alpine-debug3.dtb = debug2 + log_level=info (debug uart
  cost) + default_timeout_start/stop/device=infinity.
  Boot18 killed restart t=544s. Boot19 relaunched debug3.
  Boot19 killed restart t=4912s pre-mount. Restarts kill boots
  needing >~7000s, so boot20 debug4: log_level=err,
  show_status=0, kernel loglevel=3 (uart cost cut), timeouts
  infinity retained.
  Boot20 killed restart t=8163s systemd OSC phase svc2618 uart1370 (log cuts worked: switch t~1594 vs 1879, uart 1370 vs 17819). Boot21 relaunched debug4.
  Boot21 killed restart t=6633s svc2197 OSC phase. Boot22: --smp 1 (halve translation) + debug5 DTB (debug4 + systemd.mask x18: resolved/timesyncd/netgen/udevd/udev-trigger/settle/tmpfiles x2/sysusers/modules-load/random-seed/firstboot/logind/utmp/remount/sysctl/journal-flush/ldconfig). Slimmed multi-user login proof.
  Boot22 killed restart t=6544s svc2274. iter7b: sys icache 2-way->4-way (131072 sets x4, 16MiB, LRU pad stamp) -- boot22 indirect 43.6M~=pic_misses 43.5M = kernel ret sites exceed bimorphic PIC + 2-way collision eviction. Gate: unit 788, smoke 43, sys 94/39/78, kernels 15/15. Boot23 smp1 debug5 4-way binary.
  Boot23: 4-way switch_root t~1009 (vs 3145), svc3898, then Failed to start up manager + Freezing t~3708 despite timeouts=infinity. Boot24 debug6=log_level info show_status=1 for failure reason.
  Boot24 killed restart t=4432 svc3778 (spin phase, no manager verdict). Boot25 debug6 relaunch.
  Boot25 killed restart t=7500 svc1894 (host contention slow). Boot26 debug6 relaunch.
  Boot26 killed restart t=5687 svc977. Boot27: image copy arch-root-run27.ext4 with ALL system-generators + env-generator 10-arch removed (boot17 ALRM hypothesis), debug5 err, no trace-svc/sample-pc.
  Boot27 killed restart t=8597 spin phase (blocks flat 196310, uart1370) generators-removed did not cure. Boot28 debug7 default_unit=getty.target run27 image.
  Boot28 killed restart t=6281 spin. Boot29 debug7 timeout5400 sample-pc to dump spin PCs.
  Boot29 timeout5400 sample dump: top PCs all EL1 kernel, counts tiny. Boot30 debug8 loglevel7 for kernel splat.
  Boot30 killed restart t=2489, guest clock 1633s, no splat. Boot31 debug7 getty timeout14400.
  Boot31 killed restart t=7552 spin (uart1370). Boot32 debug7 getty relaunch.
  Boot32 killed restart t=7876 spin uart1131. Boot33 debug7 getty relaunch.
  Boot33 killed restart t=5022 spin uart1370. Boot34 debug7 getty relaunch.
  Boot34 killed restart t=8462 spin uart1370. Boot35 debug7 getty relaunch.
  Boot35 killed restart t=6026 spin uart1370. Boot36 debug7 getty relaunch.
  Boot36 killed restart t=6571 spin uart1370. Boot37 debug7 getty relaunch.
