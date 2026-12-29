# LazyVM — VM-on-phone plan (2026-12-23)

User asked when we test our DBT on VMs. Answer: system mode
already boots Alpine to a shell and Arch/systemd partway on this
VM (qemu-wrapped harness, correctness only, hours). The real test
is a phone app: LazyVM embedding the sys machine + Alpine
kernel/initramfs, JIT dual-map code cache, serial console UI.
This doc is the plan; prototype lane builds v0.1 IPA.

## What already exists (proven)

- Core system mode: EL0/EL1, stage-1 MMU 4K + software TLB,
  exceptions/ESR/FAR, sysregs, TLBI/AT/DC, PSCI HVC, EL1
  indirect PIC (high-VA), inline per-page SMC bitmap.
- Machine (`sys/machine.c`): RAM @0x40000000, GICv2, PL011 UART
  (TX callback + RX ring), generic timer, virtio-mmio/blk,
  up to 4 vCPUs, thread-safe devices.
- Boot harness (`sys/boot_harness.c`): Image header/FDT parse,
  placement (kernel RAM+text_offset, DTB 0x47000000, initrd
  0x49000000), reset EL1h DAIF masked x0=DTB, UART RX inject,
  tick from host monotonic time.
- Alpine 6.6.134 `rdinit=/bin/sh` (`sys/virt-sh.dts`, 256 MiB
  RAM): shell prompt + typed commands under DBT (qemu harness).
  `/init` emergency shell and virtio-blk vda also reached in
  various legs; Arch+systemd is the long pole (boot17 running,
  iteration-7 indirect-exit cuts, login not yet reached).
- iOS JIT: DBTBench built-in JIT (StikJIT helper appex,
  LocalDevVPN, pairing) claims brk-prepared dual-map
  (rx/rw alias via vm_remap, self-test 42), core writes via
  `dbt_config.code_write_cache`. SideStore + keep extensions;
  LiveContainer cannot run the appex.

## v0.1 prototype shape

- `ios/LazyVM/` cloned from DBTBench: bundle
  `com.lazy.arm64dbt.vm`, display LazyVM, v0.1 build 1,
  minos 17.0/sdk 27.1, same helper appex + JIT coordinator UI.
- C target: `src/dbt_*.c` + trampoline (Mach-O adapted as in
  `ios/build_ipa.sh`) + `sys/machine.c` + `sys/boot_harness.c`
  + vm_runner adapted from `sys/sysrun.c` (no CLI/files/signals:
  vCPU pthread, budget loop `dbt_run(ctx, 200000)`, tick,
  stop flag, stats snapshot).
- Resources in .app: Alpine raw `Image` (33 MiB; gzip ~9 MiB +
  zlib inflate if size matters), `initramfs-virt` (8.4 MiB),
  `virt-sh.dtb`. Loaded via Bundle path, copied into guest RAM
  by boot harness. IPA est. 12-45 MiB depending on compression.
- Console UI: JIT card (reuse), Start/Stop VM, scrolling UART
  text (TX callback -> ring -> SwiftUI, batched), input field
  + Send (RX inject, append \n; busybox lineedit may want the
  ESC[1;1R cursor reply sysrun sends), stats line (elapsed,
  blocks, dispatcher, indirect exits, UART bytes, cc_used).
- 1 vCPU first. SMP later (2-vCPU Linux proven in harness;
  phone thermals + code-cache per vCPU argue for 1 first).

## Blockers / risks (ranked)

1. **Code-cache size.** Bench JIT claim is 16 MiB; sysrun uses
   256 MiB/vCPU because kernel+systemd blew 64 MiB (390k blocks
   by switch_root, flush-all retranslate). Alpine shell working
   set is far smaller but unmeasured in cc_used terms; boot17
   Arch cc_used was ~40-48 MiB at t=543s (insmod leg). v0.1 must
   try the largest brk-prepared claim that succeeds (64 MiB
   target, fallback 16 MiB) and surface cc_used/flushes in UI.
   Flush-all on overflow is correct but slow; if 16 MiB is the
   cap, expect retranslation churn during kernel boot.
2. **Guest RAM 256 MiB** + code cache + resources: jetsam limit
   on iPhone 13 Pro Max (6 GiB) should allow it, but RAM is
   touched sparsely; consider 128 MiB DTB variant if jetsam
   kills. DTB RAM size must match machine ram_size.
3. **Timer/IRQ pacing.** Harness ticks from host monotonic;
   on phone the vCPU thread must not starve UI or spin WFI.
   sysrun budget loop + cond wait on WFI is the model.
4. **UART input timing.** Pattern-timed inject in sysrun;
   interactive typing needs RX IRQ delivery while vCPU runs
   (machine lock + PL011 RT latch already fixed for shell).
5. **No virtio-blk media in v0.1** (DeviceID=0, initramfs-only
   shell). Arch rootfs (3 GiB ext4) is a later step: file in
   app container, attach via sys_attach_virtio_blk.
6. **Thermals/battery.** Sustained DBT boot will heat the phone;
   boot-time measurement must note thermal state, same as bench
   cool/unplugged rule for comparable numbers.
7. **Licenses.** Alpine kernel/initramfs GPLv2/musl/busybox:
   keep source-offer notes in bundle legal/ like helper licenses.

## Proof bar for v0.1 (phone)

SideStore install (keep extensions) -> LocalDevVPN -> Enable
JIT -> Start VM -> UART banner -> `Run /init` -> shell prompt
`~ #` -> typed `uname -a` / `echo` replies. Report: time to
prompt, cc_used/flushes, stats. That is the first real
VM-on-phone speed number (vs qemu-harness hours, no claim yet).

## After v0.1

- 2 vCPU SMP, virtio-blk Arch image, `/init` full Alpine,
  code-cache sizing/flush policy from cc_used data, indirect
  PIC miss cost on device, then Arch login on phone.

## v0.1 phone result (2026-12-23 19:52 CET) — SUCCESS

User, verbatim: "I mean yeah it's running smooth it took like
10-15s to boot liek load idk", followed by the console paste:
LazyVM v0.1 header, kernel Image.gz 9152370 -> 34406400,
initrd 8791628, dtb 1832, code cache 64 MiB brk-prepared
dual-map, Alpine 6.6.134 boot, `Run /bin/sh as init`,
`can't access tty, job control off`, `~ # help` with builtins
listed, back to `~ #` prompt.

- **~10-15 s to shell, running smooth** — first VM-on-phone
  number; proof bar above met (banner -> shell -> typed
  command reply).
- **64 MiB claim proven**: the top of the 64->32->16 MiB
  ladder claimed on device via brk-prepared dual-map, so
  blocker/risk #1 (code-cache size) is resolved for the
  Alpine shell working set. cc_used/flush stats at prompt
  were not in the paste — still worth capturing next run.
- Log: `sys/lazyvm-phone-boot1.log` (reconstructed from the
  user paste with elisions marked; full verbatim paste was
  not in the records lane's context and no copy was found in
  the workspace agents dir — missing kernel lines are not
  fabricated).
- IPA archived: `bench/baselines/LazyVM-v0.1-build1.ipa` +
  `your_files/arm64-dbt/baselines/` copy, 19,939,397 B,
  sha256
  `04db245a1b54814bff7747d3bebd7e6e3ed1d46a10e69321f29c2b2283ae605d`
  verified on source and both copies.

### Owed -> v0.2

- **Job-control tty**: shell runs without a controlling tty
  ("can't access tty, job control off") — give the guest a
  proper tty/session (console device as controlling terminal
  for rdinit shell) so job control (^C/^Z, fg/bg) works.
- Then the "After v0.1" list: 2 vCPU SMP, virtio-blk,
  `/init` full Alpine, cc_used/flush data, Arch on phone.
