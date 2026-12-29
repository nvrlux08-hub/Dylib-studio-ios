# Interp `insmod virtio_mmio.ko` hang — diagnosis (2026-12-22)

## Verdict (ranked)

1. **Extreme slowness + SMP lock-contention convoy, compounded in the
   recorded interp run by the trace-eval workqueue oops** — not a hard
   livelock in exclusives/atomics/WFE. The finit_module path
   (device/driver registration, virtio probe, add_disk partition scan,
   sysfs/uevent, synchronize_rcu/irq, trace/BPF/kprobe module notify)
   is genuinely expensive under emulation on both engines, and interp
   pays full page-table walks per fetch/access with no TLB, at
   ~2–5 MIPS effective under host contention, with qspinlock waiters
   WFE-sleeping on the host. In the recorded interp run the
   trace-eval kworker oopsed on a poison pointer just before /init;
   if it held `trace_event_sem` (or left eval work queued), module
   load's trace notify blocks/spins behind it indefinitely.
2. **Trace-eval monopolization** (README already notes it
   "otherwise monopolizes boot"): even without the oops, eval work
   competing for both vCPUs during finit_module stretches it by
   orders of magnitude.
3. Plain per-insn interp overhead (no TLB etc.) as amplifier — see
   hotspots. Not sufficient alone: boot reached /init in 106 s guest.
4. **Ruled out / no evidence**: module signature/CRC (MODULE_SIG off),
   ftrace mcount (FUNCTION_TRACER off, no mcount section), jump
   labels/static calls/tracepoints/BTF/ddebug (no such sections in
   the .ko), LSE atomic emulation loops (direct RMW under a global
   lock), exclusive-monitor livelock (registry authoritative, peer
   stores clear only overlapping reservations), WFE/WFI indefinite
   sleep (host cond wait capped at 2 ms, SEV broadcasts wake it),
   timer/IRQ starvation (poll every 512 insns + DAIF-unmask/ERET
   points; GIC pending latched).

## Evidence

### Logs / timing (guest time = wall; cntvct is host-derived)

- Interp (`logs/interp-arch-systemd.log`, 20:45): 2 CPUs up,
  `Run /init` at guest 106.5 s, `ARCH-BOOT insmod start`, then
  nothing >10 min wall. Init script wraps insmod in `timeout 180`;
  no rc line ⇒ finit_module still in uninterruptible syscall past
  180 guest-s (SIGTERM pending), not a userspace wait.
- DBT run1 (`logs/dbt-arch-systemd-run1.log`): /init 1163 s,
  virtio_blk print 1529.9 s, insmod rc=0 ⇒ insmod leg ≈374 s.
  DBT run2: /init 1377 s, virtio_blk 2244.9 s ⇒ ≈873 s (host
  contention). So the insmod leg is 0.3–0.6× the entire kernel
  boot even on DBT — the work/wait is real, not interp-invented.
  Interp >600 s is ~6× its boot-to-init; disproportionate vs the
  ~13× interp-vs-DBT boot speedup, pointing at contention/wait
  (locks, trace-eval) rather than uniform insn slowness.
- **Anomaly**: identical cmdline (incl.
  `initcall_blacklist=trace_eval_sync,tracer_init_tracefs`) in both
  logs, but interp log has **no** "initcall trace_eval_sync
  blacklisted" line and instead oopses at 103.2 s:
  `kworker/u8:1 eval_map_work_func → trace_event_update_all →
  update_event_printk → __pi_strncmp` on `0xcccccccccccccccc`
  (poison). DBT logs have the blacklisted line, no oops. Whether
  eval work was scheduled by a non-blacklisted initcall and the
  poison is timing-dependent, or interp corrupts something DBT
  doesn't, is unresolved — verify on rerun (grep blacklisted/oops).
- Alpine interp modprobe virtio_mmio+virtio_blk binds fine
  (`sys/LINUX.md` Phase 5) ⇒ module load + virtio IO path are not
  fundamentally broken in interp; Arch differences are SMP=2,
  HZ=1000, PREEMPT(full), EVENT_TRACING/BPF/KPROBES/DEBUG_VM config,
  52 MB kernel.

### The module is trivial

`virtio_mmio.ko`: 20 KiB, .text 0xf40, 213 relocations, 34 UND
symbols, sections contain no `__mcount_loc`, `__jump_table`,
static-call, tracepoint, `__verbose` (ddebug) or `.BTF`.
Config: `MODULE_SIG` off, `MODVERSIONS` off, `FUNCTION_TRACER`
off, `UEVENT_HELPER` off. ELF parse/reloc/symbol resolution/
alternatives (24 entries) cannot account for minutes. Cost must
be in generic registration/probe/notify + waits.

### Sample-pc experiment (this lane, bounded)

```
sysrun_host --mode interp --linux arch/artifacts/pkg/boot/Image \
  arch/arch-smp.dtb arch/artifacts/initramfs-arch.cpio.gz \
  --timeout 360 --smp 2 --virtio-blk arch-root.ext4 --virtio-blk-ro \
  --sample-pc
```
Did **not** reach insmod in 360 s wall: last printk guest 52.5 s
(vgaarb), cpu0 723M + cpu1 559M insns (≈3.6 MIPS aggregate) under
heavy host contention (two DBT lanes running; cell is 1.5 shared
CPUs, load avg ~3–5). Inconclusive for insmod itself, but hot PCs
(disassembled from Image; kallsyms names extracted — 260115 syms —
address array not located, so ID by disassembly):

- `0xffff8000818aa094` count 2828 — queued-spinlock slowpath WFE
  loop (`ldarb/ands #0xff/b.ne` → sevl/wfe/ldxrb), caller
  `0x…818a988c` = `_raw_spin_lock` fastpath (casa/ldaxr-stxr →
  slowpath). Lock addr in x3/x19 (linear map), kworker name
  fragments in x16/x17.
- `0xffff80008189b5d4` count 2091 — idle `cpu_do_idle` WFI return.
- `0xffff8000818aa3dc/…a410` count 847/248 — qspinlock MCS-node
  WFE waits.

Caveat: `--sample-pc` samples on every `interp_run` return, and
WFI/WFE traps return immediately, so idle/spin-wait PCs are
grossly over-counted vs 2M-insn budget slices. Still, the only
hot sites are spinlock contention + idle — no memcpy/CRC/NEON/
kallsyms loop. Both vCPU threads were host-Runnable, not stuck
in a host lock.

### Interp hotspots (`src/dbt_interp.c`, `src/dbt_sys.c`, read-only)

- **No TLB in interp**: every fetch = `dbt_sys_fetch` full 3–4
  level walk (bus_read per level); every data access =
  `dbt_sys_mem_access` walk + bus in ≤8 B pieces. DBT has TLB
  fast path; interp never does. This is the dominant per-insn tax
  and hits page-table/sysfs/registration-heavy kernel code hardest.
- `exec_crypto()` runs its __uint128 lane-extraction prologue for
  **every** instruction before pattern-matching.
- IRQ poll + `tick` callback (mutex + `clock_gettime`) every
  512 insns; every CNTVCT read also ticks + takes machine mutex.
  HZ=1000 ⇒ timer IRQ every 1 ms wall ≈ every ~2–5k insns at
  observed rates; IRQ entry/exit + scheduler tick is a large
  fraction of total work, and each IRQ entry clears the exclusive
  reservation (`excl_clear_self`).
- CRC32 insns: bitwise, 8 iterations/byte (`crc32_update`) —
  GPT/ext4 checksums only; minor.
- NEON: `exec_simd` lane loops; kernel memcpy/memset/DC-ZVA
  (64 B via walk + 8 B bus pieces) — module copy is 20 KiB, minor.
- Exclusives/LSE: LDXR registers PA reservation; STXR checks
  registry; CAS/CASP/LSE are direct RMW under global `excl_lock`.
  No retry loop in the emulator; guest retries only under real
  contention or IRQ-between-LDXR/STXR. Every store while any
  reservation is outstanding takes `excl_lock` to clear peers.
- WFE (SMP): traps to host, `vcpu_wfi_wait` cond-waits ≤2 ms;
  SEV broadcast wakes the cond. WFI: same + irq_pending check.
  Lock handoff latency is bounded but adds convoying when the
  holder is host-starved. YIELD is a NOP (busy spin).

## Fix / next-step options (ranked)

1. **Rerun uncontended, `--smp 1` first** (arch.dtb), current DTB,
   `--sample-pc --timeout 600`, grep for `blacklisted`/oops.
   SMP1 success ⇒ contention/trace-eval, not module load. Then
   `--smp 2` to confirm convoy. Do not run while DBT lanes hog
   the 1.5-CPU cell — wall/guest dilation makes it meaningless.
2. Keep `initcall_blacklist=trace_eval_sync,tracer_init_tracefs`;
   if eval work still runs/oopses in interp, blacklist the
   scheduling initcall too or add `ftrace=off`-equivalent bootarg
   for emulation runs. Investigate the 0xcccc poison separately
   (possible interp memory corruption vs kernel timing bug) —
   it is the one interp-only anomaly vs DBT.
3. Interp perf (core owner): fetch/data TLB or at least last-page
   fetch cache; gate `exec_crypto` prologue on encoding class;
   cheaper tick/IRQ poll (pending-flag check, tick on deadline);
   CNTVCT without mutex/clock_gettime per read.
4. `--sample-pc` improvements: tag CPU, exclude WFI/WFE trap
   returns (or weight by insns), periodic dump every ~30 s so a
   hang shows progress vs same-PC/same-lock. That distinguishes
   slowness from livelock in one run.
5. Emulation bootargs: consider lower tick pressure
   (`nohz=off` is wrong direction; a custom HZ=100 kernel or
   `rcu_nocbs=all`/`workqueue` tuning are config-level). Stock
   Arch kernel: at minimum keep `mitigations=off cma=0
   cryptomgr.notests` (already set).
6. If a hard hang reproduces uncontended at SMP1: `--dump-ram`
   at timeout + sample regs (x30 chain, lock addr in x3) to name
   the waiter/holder; check whether PC/lock addr is identical
   across periodic samples (livelock) or advancing (slowness).

## Not done

- No >10 min boot; the 360 s sample run never reached insmod
  under contention, so no direct sample of the finit_module PC.
- Kallsyms address/offset array not located in Image (names
  decoded: 260115 symbols; hot PCs identified by disassembly).
- No src/ changes (read-only lane); this file is the only write.
