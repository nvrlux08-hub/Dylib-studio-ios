# Interpreter system-mode oracle — design

Status: **implemented 2026-12-22** as designed (shared
`src/dbt_sys.{c,h}`, memory seam, IRQ poll every 512 steps).
The interpreter boots Alpine to `Run /init`; 11/11 kernels PASS
with UART byte-identical to DBT. Original plan below. This is
the plan for extending `src/dbt_interp.{c,h}` to EL1 so
it can serve as the differential oracle for DBT system mode
(SYS_DESIGN.md §7 item 5: "The walker + exception logic should live
in one shared C file used by both DBT runtime and interpreter — do
not implement twice."). Everything below is written against the
interpreter as it exists today: 3,187-line switch-dispatch
single-stepper, flat guest window (`interp_ctx.mem/base/size`),
`mem_read`/`mem_write` as the only memory seam, precise traps via
`dbt_trap_kind`, `exec_branch_sys` owning SVC/HVC/SMC/ERET/MRS/MSR
(all currently `SYSTEM()` except SVC/BRK/HLT and
NZCV/FPCR/FPSR/TPIDR_EL0/TPIDRRO_EL0).

Why the interpreter goes first / in lockstep: it is the only place
exception semantics can be made obviously-correct one instruction at
a time, and every DBT system-mode bug class (wrong ESR, stale block
after remap, ERET DAIF, walker permission) is diffable against it.
It is also, in principle, a (slow) Linux-boot oracle: if the
interpreter + machine model boot Alpine and the DBT does not, the
bug is in translation; if neither does, the bug is in shared
sysreg/walker/machine semantics. That bisect is the point.

## 1. Shared file: `src/dbt_sys.{c,h}` (proposed, core owner creates)

One implementation, two consumers (DBT runtime slow path +
interpreter). Contents, per SYS_DESIGN.md §1–§5:

- `dbt_sys_state` — banked SPs, ELR/SPSR/ESR/FAR/VBAR, SCTLR/TTBR0/
  TTBR1/TCR/MAIR/CPACR/CNTKCTL, DAIF+EL+SPsel (PSTATE), TPIDR_EL1,
  CONTEXTIDR, PAR, ID-register constants. Lives alongside `dbt_state`
  (additive; Phase 1 embedders unaffected). Interpreter keeps it in
  `interp_ctx`; DBT keeps it in `dbt_ctx` with emitter offsets from
  `offsetof` as today.
- `sys_walk(state, callbacks, va, access, el) -> {pa, attrs} | fault`
  — the stage-1 walker (§2). Pure function over guest memory read
  through the bus callback; no TLB inside (DBT TLB fill is the
  caller's job; interpreter calls the walker every access — slow,
  obviously correct, and architecturally a TLB that always misses).
- `sys_exception_entry(state, kind, ec, iss, far, return_pc)` — the
  single entry path (§1): ELR/SPSR/ESR/FAR, DAIF mask, SP bank swap,
  PC = VBAR+offset. DBT runtime calls it from dispatcher exits;
  interpreter calls it instead of returning a trap (see §3).
- `sys_eret(state)` — SPSR/ELR restore, SP swap, DAIF restore,
  returns "check IRQ before next insn" flag.
- `sys_sysreg_read/write(state, callbacks, encoding, rt_value)` —
  the §4 table as one switch, returning handled / trap-EC-0x18 /
  embedder-trap. Includes TLBI (DBT: flush TLB+blocks via a
  callback hook; interpreter: NOP, correct because it has no TLB or
  block cache — this asymmetry is exactly why TLBI must be in the
  shared file with a hook, not duplicated), AT (-> PAR via walker),
  DC ZVA (memset through bus), DAIFSet/Clr, CNTKCTL gating, timer
  regs via machine callbacks.
- `sys_psci(state, callbacks)` or HVC dispatch hook: PSCI_VERSION/
  FEATURES/SYSTEM_OFF/SYSTEM_RESET handled, CPU_ON NOT_SUPPORTED
  (single vCPU), unknown HVC -> undef injection. SMC -> embedder
  trap. Shared so interpreter and DBT answer firmware calls
  identically.

Callback table is the one already defined in `sys/boot_harness.h`
(`boot_core_callbacks`: bus_read/write, irq/fiq_pending, tick,
next_deadline, wfi_wait, timer regs, cntfrq/cntvct). When `src/`
adopts it, the struct moves (or is mirrored) into `dbt.h` as
`dbt_sys_callbacks`; `sys/` must not become a hard dependency of
`src/` (SYS_DESIGN.md §7 item 2). The harness fills it from the
machine model today, so the interpreter oracle can be wired to the
real machine before the DBT side exists.

## 2. Interpreter changes (when core owner schedules them)

Small, because the seams are already right:

1. **Memory seam.** `mem_read`/`mem_write`/`mem_check` are the only
   guest-memory path (fetch in `interp_step` included). In system
   mode they become: for each page-sized chunk of `[addr, addr+n)`
   (accesses may cross pages — pair/structure ops up to 64 B),
   `sys_walk` (or PA=VA when SCTLR.M=0) -> bus_read/write via
   callbacks. Device pages go to the bus as single naturally-sized
   accesses, never byte-looped (PL011 DR read has side effects;
   the current byte-loop wrap path must not run in system mode).
   Alignment: SCTLR.A check + always-aligned exclusives/LSE/device.
   Fault: raise data/instruction abort through
   `sys_exception_entry` (EC 0x24/0x25, 0x20/0x21, DFSC/IFSC from
   walker, WnR, FAR) instead of `DBT_TRAP_MEM_FAULT`. EL0 flat mode
   keeps today's behaviour bit-for-bit (existing 27-guest harness
   is the regression gate).
2. **Fetch.** `interp_step` fetch goes through the same seam with
   access=exec (XN/PXN/UXN in walker). PC alignment -> EC 0x22,
   not MEM_FAULT. Undefined encoding at EL1/EL0 -> EC 0x00 entry,
   not UNIMPLEMENTED, when system mode is on.
3. **Exception-generating insns** in `exec_branch_sys`: SVC ->
   entry EC 0x15, ELR=pc+4; HVC -> PSCI hook; SMC -> embedder
   trap; BRK -> EC 0x3c; ERET -> `sys_eret`; MRS/MSR/SYS ->
   `sys_sysreg_*` (replacing the 5-register whitelist; NZCV/FPCR/
   FPSR/TPIDR stay); WFI -> return new `DBT_TRAP_WFI` to embedder
   (machine sleeps via `wfi_wait`, §5); WFE/SEV -> NOP. HINT space
   must stop blanket-NOPing WFI/WFE encodings in system mode.
4. **SP banking.** `st.sp` is already only touched via
   `get_x/set_x(sp_ok)` (2 direct uses), so banking is: `st.sp`
   stays the active SP; `dbt_sys_state.sp_el0/sp_el1` hold the
   inactive bank; shared entry/ERET/MSR-SPSel code swaps. SP
   alignment fault (EC 0x26) check where SP is used as base with
   SA/SA0 — audit `sp_ok` call sites.
5. **FP trap.** CPACR_EL1.FPEN check at the top of
   `exec_fp_scalar`/`exec_simd` dispatch in `interp_step` (EC 0x07)
   — one check per insn in the interpreter; DBT does it via block
   key / trap stub. Kernel `kernel_fpu_begin` depends on this.
6. **IRQ injection.** Between steps in `interp_run` (and before the
   first step after ERET/DAIFClr): if `irq_pending && !DAIF.I`,
   `sys_exception_entry(IRQ)` with ELR=next pc. FIQ same shape.
   `tick(now)` called at run entry and on WFI return so timer PPIs
   advance. Deterministic mode for tests: embedder injects virtual
   time explicitly (machine `sys_tick` is already injected-time),
   so kernel tests are reproducible, unlike QEMU wall-clock.
7. **Adapter.** The `dbt_interp_step` adapter side-table (exclusive
   monitor) grows to carry `dbt_sys_state` + callbacks, or better:
   system mode is standalone-API only (`interp_sys_init(ctx,
   callbacks, reset_state)`) and the adapter stays EL0. Recommend
   standalone-only: the adapter exists for EL0 differential tests,
   and a second state-ownership path is how oracle and core drift.
8. **Stats.** Exceptions by EC, walks, sysreg traps with encoding —
   the first Linux boot attempt will be debugged from these counters
   plus a trap log (pc, EC/ISS, FAR) ring buffer. Add from day one.

Explicitly not needed in the interpreter: TLB, block cache,
chaining, SMC invalidation, budget-as-interrupt-poll. Their absence
is what makes it an oracle for the DBT versions of those mechanisms.

## 3. Trap contract change (system mode only)

EL0 contract is unchanged (precise `dbt_trap_kind`, pc = trapping
insn). In system mode most former traps become guest exceptions and
execution continues at the vector; the embedder only sees:
`DBT_TRAP_WFI`, HVC/SMC embedder traps (PSCI SYSTEM_OFF/RESET =
clean exit), budget, and unimplemented-encoding-at-EL1 with no
vector progress (livelock guard: same pc+EC N times -> embedder
trap with state dump; Linux early boot will hit this and the dump
is the debugging surface). New trap kinds are additive in `dbt.h`
(SYS_DESIGN.md §7 item 3).

## 4. Test plan

Order matters: each stage's oracle is the previous stage + QEMU.

1. **Unit (host, no machine):** walker table tests — hand-built
   4-level tables in a RAM buffer, every DFSC class, AP/XN/AF
   matrix, TTBR0/TTBR1 selection, EPD, ASID, block vs page leaf,
   HA/HD descriptor update. Exception entry/ERET state snapshots
   (SPSR packing, vector offsets for EL0/EL1 x SP0/SPx, DAIF).
   Sysreg read/write matrix incl. EL0-access traps (EC 0x18 ISS
   encoding) and ID-register constants. These test `dbt_sys.c`
   directly, so DBT and interpreter inherit the proof.
2. **Bare-metal kernels (`sys/kernels/`, existing five):** run each
   `.bin` under interpreter+machine via boot harness callbacks;
   UART capture must equal the QEMU-proven expected output
   (`a_hello`, `b_mmu` fault ESR/FAR line, `c_svc`, `d_timer`
   5 ticks with injected virtual time, `e_wfi`). Exit via HLT
   semihosting trap as under QEMU. This is the first end-to-end
   EL1 proof and needs no DBT.
3. **New kernels the design calls for** (write in `sys/kernels/`
   when stage 2 passes): remap-after-TLBI (the §6 stale-block
   case — interpreter passes trivially, DBT must match), EL0 data
   abort + fixup + ERET retry, DAIF mask/unmask with pending IRQ,
   DC ZVA, AT instruction PAR check, CPACR FP trap + enable,
   WFI with masked-but-pending IRQ wake. Each kernel: QEMU first
   (ground truth), then interpreter, then DBT — same UART diff.
4. **Differential DBT-vs-interpreter system fuzz:** random EL1
   instruction streams in a mapped page with a trivial vector
   table that records ESR/FAR/ELR/SPSR and ERETs; compare full
   state (incl. sysregs) after N steps. Extends the existing
   1000x200 EL0 fuzz shape. Targeted generators for sysreg/TLBI/
   exception insns, which random bytes under-sample.
5. **Linux milestones (interpreter first, DBT second, same
   artifacts/DTB/harness):** (a) earlycon output, (b) `Machine
   model: LazyDBT virt` + GIC/timer init, (c) `Run /init as init
   process`, (d) emergency shell prompt, (e) `poweroff` via PSCI
   SYSTEM_OFF exits cleanly. Reference log:
   `sys/logs/qemu-dtb-boot.log`. Interpreter speed is unknown until
   measured — budget wall-clock generously and log insns/sec +
   exception histogram; if (c) takes hours, milestones (a)-(b)
   still bisect DBT bugs. Do not optimise the interpreter for this;
   optimise the DBT and diff.
6. **Regression:** EL0 harness (`tests/run_tests.sh`, 27 guests +
   ALU 24000 + fuzz) green after every stage; system mode is
   additive and must not move EL0 semantics.

## 5. Blockers / decisions for the core owner

- `dbt_sys_state` placement + `dbt_config.system_mode` + callback
  struct home in `dbt.h` (§7 items 1-2). Interpreter work can start
  against `boot_core_callbacks` shape before that lands.
- New trap kinds (`DBT_TRAP_WFI`, HVC/SMC) in `dbt_trap_kind`.
- Whether `sys_walk` reads page tables through bus callbacks
  (recommended: yes, S1PTW external-abort semantics fall out) —
  costs a callback per level in DBT slow path, correctness first.
- ID-register values (§4 table): freeze before Linux attempt;
  changing advertised features after kernels boot is how errata
  workarounds get inherited accidentally.
- Phase 3 EL0 completeness gates Linux userland (initramfs
  busybox): interpreter and DBT both need the same coverage;
  COVERAGE_AUDIT.md ranked list is the queue. Kernel itself is
  mostly integer + FP-for-kernel_fpu paths.
