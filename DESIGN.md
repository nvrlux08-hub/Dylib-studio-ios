# ARM64→ARM64 DBT Core — Design

Name: **LazyDBT** (working name). A dynamic binary translator that runs
ARM64 (AArch64) guest code on an ARM64 host by translating guest basic
blocks directly to host ARM64 code, caching them, and chaining them
together so steady-state execution rarely returns to the dispatcher.

Scope, honestly: **user-mode (EL0) guest code first.** Privileged/system
instructions (MSR/MRS to system registers, exception-generating ops,
cache/TLB maintenance, barriers beyond DMB/DSB/ISB basics) trap precisely
to a host callback with full guest state synced. This is not kernel
emulation and does not claim to be. It is the fast core such a system
would sit on.

## Why not QEMU TCG — where the speed comes from

QEMU's TCG is designed for *any guest on any host*. That generality is
exactly what costs speed:

| QEMU TCG choice | Cost | LazyDBT choice |
|---|---|---|
| Guest → TCG IR → host, two translation steps | IR ops that don't map 1:1, lost idioms | Guest ARM64 → host ARM64 directly; most integer/FP ops are the *same instruction* |
| Guest registers live in a CPU-state struct (`env`), loaded/stored around ops | Memory traffic per instruction | 16 guest GP regs pinned in host regs across blocks (x0–x13, x29, x30); rest in a state struct at fixed offsets (L1-hot, single load/store) |
| Soft-MMU: TLB lookup helper logic inlined per access, `env` reloads | Several host insns + branches per guest load/store | Guest RAM is one flat window: `host = mem_base + (guest − guest_base)`, one unsigned bounds compare, fallthrough fast path |
| Condition flags computed lazily via `cc_op`/`cc_src`/`cc_dst` + helper to materialize | Extra state stores; materialization cost at branches | Host NZCV *is* guest NZCV when the flag-setting op translates 1:1; conditional branches consume host flags directly |
| Block chaining via `goto_tb` with patching, but exits frequently return to the main loop for interrupts/exceptions | Dispatcher round-trips | Direct `b` patching between blocks; dispatcher only on first translation, indirect-branch miss, trap, or budget expiry |
| Helpers for FP/SIMD edge cases, atomics, division corner cases | Call overhead | Same-ISA: host instruction has identical semantics incl. corner cases (div-by-zero → 0, FP rounding/NaN per FPCR) |

Same-ISA translation is the unfair advantage: the correct host code for
most guest instructions is the instruction itself, with registers
renamed. The translator's job is renaming, memory addressing, control
flow, and precision — not reimplementing semantics.

## Architecture

### Translation unit: basic block
- Translate from a guest PC until a control-flow instruction
  (branch/call/return/conditional branch), a trapping instruction, or
  64 guest instructions, whichever first.
- Each block records: guest start PC, guest end PC, host code pointer,
  exit stubs (up to 2 direct exits + fallthrough), and the list of
  guest code pages it covers (for SMC invalidation).
- Block cache: open-addressing hash table keyed by guest PC.
  Lookup on dispatch; direct exits bypass it once chained.

### Register allocation / pinning
Host register assignment inside translated code (all callee-saved where
state must survive helper calls, which spill/fill explicitly):

- `x19` — `dbt_state*` (guest register file + runtime state)
- `x20` — guest memory host base
- `x21` — guest memory size (bounds)
- `x22` — guest base VA
- `x23`–`x28` — pinned guest `x0`–`x5` (args/return/loop vars)
- `x0`–`x7` — pinned guest `x6`–`x13` (Phase 2: host caller-saved
  regs are free inside translated code, which never calls out; the
  exit trampoline spills every pinned reg before restoring the host
  frame). Measured against pinning callee-saved guest `x19`–`x22`
  instead: x6–x13 won on static host-insn count across the 8 benches
  (14,952 vs 15,518 after this step; leaf-loop temporaries beat
  callee-saved in these workloads).
- `x29`/`x30` — pinned guest `x29`/`x30` (FP/LR; host frame/link are
  saved on the stack by the trampoline and restored from there, so
  translated code may own both). `bl`/`blr` write host `x30`
  directly; `ret` reads it with no state load.
- `x8` — budget counter (trampoline fill/spill from `state.budget`;
  CASP parks it in its state slot around its pair snapshot).
- Guest `x14`–`x28`, `sp`, `pc`, `nzcv`, `v0`–`v31` live in
  `dbt_state` at fixed offsets; single `ldr/str [x19, #off]`.
- `x9`–`x17` — translator scratch (operands, address, temps, NZCV).
- FP/SIMD: guest vector regs in state; scalar FP ops load/store the
  operand regs (host `v` regs are scratch). Pinning `v8`–`v15` low halves
  is a documented later optimization, not v1.

Pinned registers are **live across chained blocks**. They are spilled to
state only on: dispatcher exit, helper/trap call, or budget expiry.
Block entry from dispatcher fills them. This is the single biggest
difference from a state-struct-per-instruction design. Per-block
allocation of hot state regs into scratches was evaluated and
rejected: global pinning of 16 regs in otherwise-free host registers
gets the same traffic reduction with zero per-block fill/writeback
and no fault-path writeback bookkeeping.

### NZCV
- Flag-setting guest ops (`adds/subs/ands/bics/cmp/cmn/tst`, `ccmp/ccmn`)
  translate to the identical host op on renamed registers → host NZCV
  is architecturally the guest NZCV.
- `adc/sbc/ngc`, `csel/csinc/csinv/csneg`, conditional branches consume
  host NZCV directly — zero materialization.
- `mrs nzcv` → host `mrs` + store. `msr nzcv` → load + host `msr`.
- Invariant: host NZCV is valid guest state at every block boundary and
  before any helper call the translator emits `mrs` to sync it into
  state if the helper could clobber flags. Helpers are written to
  preserve NZCV or the call site syncs — one rule, documented in code.

### Memory model
- One flat guest RAM window: guest VA range
  `[guest_base, guest_base + mem_size)` maps to host
  `[mem_base, mem_base + mem_size)`. No page tables in v1 (EL0 flat).
- Fast path per load/store (inline, fallthrough):
  `sub tmp, addr, x22` (skip if guest_base==0) · `cmp tmp, x21` ·
  `b.hs slow` · `add tmp, tmp, x20` · host load/store.
  When `mem_size` is a power of two and the embedder opts into
  wrap-masking, the compare+branch becomes a single `and` — faster,
  but faults wrap instead of trapping; opt-in only, never default.
- Slow path: call runtime with guest PC + fault address + access info;
  state fully synced first (pinned spilled, NZCV synced, guest PC set
  to the faulting instruction). Embedder callback decides: map more
  memory, emulate MMIO, or abort with precise state.
- Unaligned accesses: host handles them identically (SCTLR.A=0
  semantics assumed for EL0; documented).
- Atomics/exclusives: `ldxr/stxr` family and LSE atomics translate to
  the same host instructions on the translated address (same-ISA win);
  exclusivity monitor semantics are the host's. Single-threaded guest
  assumption in v1 makes this exact; multi-threaded guests need the
  monitor/futex story documented as future work.
- Barriers: `dmb/dsb/isb` pass through. `clrex` passes through.

### Control flow & chaining
- Direct branch/call target known at translate time → exit stub.
  First execution: stub calls dispatcher lookup for target PC;
  dispatcher translates if needed, then **patches the stub to a direct
  host `b`** to the target block (recording the patch site in the
  target's incoming-chain list for SMC unchaining).
- Conditional branch: host `b.cond` to a taken-exit stub, fallthrough
  to not-taken exit stub; both chain independently.
- `bl` (call): set guest `x30` = return guest PC (pinned? x30 is in
  state; write state), exit to target. Return address is a *guest* PC,
  never a host PC — guest-visible state stays guest-shaped.
- Indirect branch/return (`br/blr/ret`): inline indirect cache —
  4096-entry direct-mapped guest-PC→host-code table in runtime-owned
  memory, base pointer in a runtime slot at a fixed negative offset
  from state (`x19-48`). Translated code hashes the target
  (`idx = ((pc ^ pc>>14) >> 2) & 4095`), loads tag+host pointer,
  compares tag (`pc|1`; low bit is validity, empty=0 never matches)
  with flag-free `eor`/`cbnz` so guest NZCV in host flags survives,
  and `br`s to the host block on hit (~10 host insns, no state
  stores, pinned regs live). Miss exits to the dispatcher with
  precise state (`exit_pc`=target, `fault_addr`=branch pc); the
  dispatcher resolves/translates the target and refills the entry.
  Entries are also filled at translate time. SMC invalidation of a
  block clears its entry (only if the slot still holds that pc — a
  colliding pc's entry survives); full flush clears the whole table.
  Direct-exit stubs record their owner block's guest PC in
  `fault_addr` on the unchained path, because chained execution
  exits through stubs of blocks other than the dispatch-entry block
  and the dispatcher must patch the owner's exit (missing this cost
  sieve 1.7M dispatcher entries — see bench/METHODOLOGY.md).
- Instruction budget: counter in state, decremented in translated
  code at direct back-edges and at *every* indirect branch (before
  the cache check, so cache-hit indirect loops stay bounded;
  direction-testing indirect branches would cost a flag-clobbering
  or imm64 compare). It is a termination bound, not an exact count.
  Budget expiry exits with precise next PC; embedder may resume.

### Precise exceptions
- Every trap (unimplemented encoding, system instruction, SVC/BRK/HLT,
  memory fault, budget) syncs: pinned regs → state, NZCV → state,
  guest PC = exact faulting/next instruction. No guest instruction is
  ever half-executed visibly: memory ops check bounds *before* the
  access; writeback addressing modes apply writeback only after the
  access succeeds (translator orders it so).
- Unimplemented encodings **always** trap with `DBT_TRAP_UNIMPLEMENTED`
  + guest PC + raw encoding. Never silently misexecute. An optional
  reference-interpreter fallback can single-step such instructions and
  resume translation after them (embedder's choice).

### SMC (self-modifying code)
- Runtime keeps a bitmap of guest pages containing translated blocks.
- Store slow path (and a cheap check: stores whose target page is in
  the code bitmap — checked in slow path only when the store crosses
  into a flagged page range kept in state) invalidates overlapping
  blocks: unchain all incoming patches (restore exit stubs), remove
  from hash, mark host code dead. Code cache space is reclaimed only
  on full flush (v1), avoiding use-after-free of executing code.
- Stores to code pages from the *host/embedder* must call
  `dbt_invalidate_range()` — documented embedder contract.

### Code cache
- Bump allocator over an embedder-provided executable region
  (Linux tests: `mmap` RWX; iOS: JIT region via `MAP_JIT` +
  `pthread_jit_write_protect_np`, or dual-mapped region — allocator is
  a callback so the core stays platform-free).
- On exhaustion: full flush (unchain all, reset bump pointer,
  retranslate on demand). Simple, correct, amortized-rare.
- After emitting/patching code: `__builtin___clear_cache` equivalent
  via embedder callback (iOS needs `sys_icache_invalidate`).

### Threading
- v1: one guest thread per `dbt_ctx`; contexts are independent and may
  run on separate host threads. No shared block cache across contexts
  in v1 (documented; sharing is future work with RCU-style invalidation).

## Coverage target (v1)
Integer DP imm/reg/shifted/extended, move-wide, bitfield/extract,
multiply/divide, CRC32, conditional select/compare, branches (direct/
indirect/conditional/compare-and-branch/test-and-branch), loads/stores
(all addressing modes, pairs, literal, byte/half/word/double, sign-
extending, exclusive + LSE basics), FP scalar (arith, compare, convert,
move, min/max, sqrt, fused), SIMD common integer/FP vector ops as far
as feasible. Exact matrix in README; everything else traps precisely.

## Phase 2 optimizing translator (2026-12-22)

Implemented, each harness-green before the next (metrics in
bench/METHODOLOGY.md):

1. **Regalloc** — 16 pinned guest GP regs (above) + budget counter
   in host `x8`: back-edge/indirect budget check drops the state
   load/store pair (finite-budget stub 6→4 host insns, infinite
   3→2). Pinned-base addressing folds `mov+add` into one
   `add x13, pin, #off`.
2. **NZCV elision** — lazy restore: flags saved to `x17` once before
   the first bounds/SMC compare (always, even if dead in-block: a
   fault/SMC exit exposes precise NZCV), restored only before the
   next flag consumer or at an exit/fault stub. A run of mem ops
   between `cmp` and `b.cond` pays one `mrs` + one `msr` total.
   Eliminating `cmp` itself (cmp+b.eq → cbz) was rejected: NZCV is
   live-out at every block boundary and precise on faults, so the
   flags must be materialized anyway; the `subs` is already 1 insn.
3. **Load/store combining** — adjacent plain LDR/STR W/X, same base,
   consecutive offsets → one host LDP/STP, one combined bounds check
   (both addresses checked before either access), one SMC check.
   Precise fault fallback stub replays the first access alone then
   faults at the second PC, so final state matches uncombined code
   exactly (smoke-tested at the window edge). Disabled in wrap-mask
   mode. Static cost: ~35-word out-of-line fault stub per pair;
   dynamic saving ~7 (loads) to ~11 (stores) host insns per pair.
4. **Constant propagation / move-wide folding** — intra-block known
   constants (adr/adrp, movz/movn/movk, add/sub-imm, mov-reg) with
   conservative write-set invalidation (unanalyzed kinds clear all).
   `adrp+add` and movewide runs materialize once; `movk` on a known
   constant folds instead of preload+insert; add/sub-imm on a
   constant folds when no more expensive. A known-constant mem base
   whose address is provably in-window (checked incl. wrap: the
   exact 64-bit address must lie in `[base, base+size-access]`)
   skips the bounds compare and, for loads, the NZCV save entirely.
5. **Block layout / direct chaining** — forward direct/conditional/
   cbz/tbz exits with host NZCV already valid patch the *body
   branch itself* straight to the target block (range-checked per
   branch kind; stub `nop→b` fallback when out of range, e.g.
   b.cond beyond ±1 MiB), saving the stub hop. Back-edges keep the
   stub (budget check must not be skipped). Branch-to-next merges
   through instead of ending the block. Full superblock/trace
   formation was designed and rejected for now: chaining + direct
   patching already leaves a single branch at block boundaries;
   traces would duplicate blocks, need multi-range SMC invalidation
   and guard exits, and still pay budget checks on back-edges.
6. **RAS prediction for RET — evaluated, dropped.** The inline
   indirect cache already resolves return targets in ~10 host insns
   (tag = exact return PC, direct-mapped). A return-address stack
   must push on every BL/BLR (≥5–6 host insns with index management
   in memory; no free register for a cached top) to save ≤5 on RET,
   plus SMC/flush invalidation of cached host pointers. On fib_rec
   (~65M calls) that is net-negative. Revisit only if a register
   frees up for a cached RAS top.
7. **Bounds/SMC strength reduction** — intra-block range proof: an
   access interval already proven in-bounds for a base register
   (unchanged since, per write-set invalidation) lets later accesses
   inside it skip the compare trio; same for SMC: an interval proven
   outside the code span skips the SMC check. SMC proof is sound
   only intra-block (span changes only in the dispatcher, between
   blocks); eliding SMC from the *current* span at translate time
   for a first store would be unsound, since a block translated
   later at that address must be invalidated by the store. Range
   proofs are not recorded in wrap-mask mode (a wrapped access
   proves nothing and a proven prologue would compute an unmasked
   host address).

Not done: FP/SIMD register pinning (guest v0–v7 in host v8–v15).
The benches are scalar-integer, so it has no measured benefit here,
and it touches every FP/SIMD emission path; documented as future
work when an FP guest needs it.

## Proof plan
1. **Correctness**: hand-written asm + clang-compiled C guest programs
   run under the DBT (host code executed under qemu-aarch64 locally,
   since the dev VM is x86_64) vs a reference interpreter for the same
   subset + randomized differential testing of integer ops.
2. **Code quality**: host insns per guest insn, chaining hit rate,
   dispatcher exits per million guest insns — measured locally.
3. **Speed**: on-device iOS benchmark IPA (native vs DBT vs interpreter,
   same guest code) — the only honest wall-clock. QEMU comparison only
   with a same-device QEMU build or clearly-labeled published ranges.

## Phase 4 — EL1 system mode (2026-12-22)

Implemented per sys/SYS_DESIGN.md §7 + sys/INTERP_SYS.md. One
shared semantics file, `src/dbt_sys.{c,h}`, used by both the DBT
dispatcher slow path and the interpreter oracle so they cannot
drift: stage-1 walker (4K granule, TTBR0/TTBR1, TBI, EPD, table
permissions, AP/XN incl. AP[1]-implies-PXN, AF/HA, DBM/HD, IPS cap,
DFSC classes), exception entry/ERET (banked SP_EL0/SP_EL1, SPSR
packing, VBAR offsets), sysreg/TLBI/AT/DC-ZVA dispatch, FP-trap
(CPACR.FPEN, EC 0x07), PSCI 1.1 over HVC (VERSION/FEATURES/
SYSTEM_OFF/SYSTEM_RESET/CPU_OFF/CPU_SUSPEND/AFFINITY_INFO;
CPU_ON = NOT_SUPPORTED, single vCPU). ID registers advertise
exactly what exists (MIDR Cortex-A72 class, ASID16, 40-bit PA,
HA/HD, LSE/CRC32/crypto/dotprod/BF16/I8MM/RCPC2; no
SVE/SME/MTE/PAC/BTI/PAN/UAO, CSV2/CSV3=1 so no firmware SMC
hardening calls; GICv2 MMIO only, no ICC sysregs).

ABI: additive only. `dbt_state` EL0 offsets unchanged;
`dbt_sys_state` appended after `trap_insn`. `dbt_config` gains
`system_mode` + `sys_callbacks` (bus r/w, IRQ/FIQ pending, tick,
CNTFRQ/CNTVCT, timer CTL/CVAL/TVAL, RAM base/size) — `src/` has
no dependency on `sys/`. New trap kinds WFI/HVC/SMC/SYS_OFF/
SYS_RESET; guest exceptions never surface to the embedder.
`dbt_sys_reset(ctx, pc, x0_dtb)` flushes and resets to EL1h.
System mode requires the interpreter linked for device /
page-crossing / faulting accesses (weak symbol; without it those
trap UNIMPLEMENTED rather than misexecute) and a 4K-aligned RAM
host pointer (TLB entries carry flags in low pointer bits).

Translated-code memory: software TLB, 2048 direct-mapped 32-byte
entries {VA page, host page|PF flags, class=(ASID<<1)|EL}.
Inline hit sequence checks page crossing, tag, class, writable
(stores) / user (EL0 loads) — ~15 host insns, the honest v1 tax.
Device pages are never filled (slow path to bus via interpreter
step). Blocks are keyed (PC, EL, ASID); TTBR1 blocks use a global
class so kernel text survives context switches, while TLB entries
key on current ASID even for TTBR1 (correct refill thrash after
ASID switches, documented). Blocks stop at VA page boundaries and
record their PA page; SMC invalidation is by PA page across all
VA aliases/ASIDs. Invalidation: SCTLR/TCR/CPACR-FPEN writes flush
all, MAIR flushes TLB, TLBI VAE/ASIDE/VAAE targeted, other TLBI
forms flush all (range TLBI not advertised). Direct chaining is
class-aware; indirect cache entries carry the fill-time class.
IRQ is polled at dispatcher loop top with an internal 50k
back-edge quantum, so latency is bounded even with infinite
embedder budget; WFI surfaces to the embedder (pending IRQ, even
masked, wakes it). SCTLR.A=1 slow-paths every access for precise
alignment faults; LDTR/STTR slow-path for the EL0 permission
view; data-abort ISS has ISV=0 (no syndrome decode). EE/E0E are
forced little-endian. Interpreter oracle walks every access (no
TLB/block cache) and polls IRQ every 512 steps.

Proof (2026-12-22): 11 bare-metal kernels (hello, MMU+fault, SVC,
timer, WFI, remap+TLBI, EL0 abort, DAIF, DC ZVA, AT/PAR, CPACR
FP trap) PASS under interpreter (host), DBT (aarch64 harness
under qemu-aarch64-static, translated code executing), and
qemu-system-aarch64 reference; interp vs DBT UART byte-identical
(modulo WFI timing line). `sys/run_kernels.sh`. Alpine Linux
6.6.134 + initrd + our DTB: interpreter reaches `Run /init as
init process` (sys/logs/interp-linux-boot.log); DBT also reaches
`Run /init as init process` (guest t=197.6s in a 260s wall
timebox, sys/logs/dbt-linux-boot.log) — DBT-under-qemu-user is
slower than the host interpreter here, so guest time dilates;
emergency shell not yet reached under either, not claimed. EL0 suites
unchanged green (see PROGRESS.md).

Phase 5 (multicore) readiness: per-vCPU state/TLB/block cache or
shared cache with epoch invalidation, TLBI broadcast, real PSCI
CPU_ON/OFF, per-CPU GIC PPI/SGI state, cross-thread exclusive/
LSE coherence, WFE/SEV event registers, SMC invalidation
synchronisation. None of that exists yet; MPIDR advertises
uniprocessor.

## Phase 5 — Linux shell, virtio-blk, multicore (2026-12-22)

Profile first (DBT under qemu-aarch64-static, 60 s of Linux boot):
dispatcher 1.89M entries, sys-insn exits 1.33M of them; mem slow
138k, TLB fills 102k, block flushes 12. Optimizations, all sound
and measured by split counters (`dbt_stats.sys_insn_*`,
`sys_mem_*`): TLB 2048->4096 entries with VA>>12 tag and
PF_GLOBAL entries matching any ASID at the same EL (kernel TTBR1
pages survive context switches); indirect-cache fill class is the
block class so kernel indirect branches survive switches;
DAIFSet/DAIFClr inlined (DAIFClr clearing I/F still exits: it is
the IRQ unmask point, see below); CNTVCT/CNTPCT inlined as host
counter + epoch offset when the embedder declares `host_cntvct`
and frequencies verify equal (62.5 MHz both sides here);
dispatcher budget also counts dispatches, so exit storms return
to the embedder for deadline/input service; TLB-fill fast
re-entry only when the faulting insn is the block head.
Post-optimization DBT shell run: cntvct exits 0, mem_slow 349k
over the whole boot-to-shell run (was 52.8M in the COW-lock spin
below), dispatcher still dominated by sys-insn exits (7.24M,
mostly `other` — SP_EL0/TPIDR-class sysregs at entry/exit rate;
inlining SP_EL0 is the next lever, not done).

Bugs found by actually reaching userland (each with a regression):
STXR to a COW/read-only page must raise the data abort so the
kernel can make it writable — silently reporting monitor failure
spun musl's lock in /init forever (kernel n_excl); SSHLL/USHLL
(sxtl/uxtl) missing from decoder+interpreter SIGILLed
nlplug-findfs; IRQ polling only at dispatcher/budget points
aliases with the idle loop's masked-WFI window, so pending
UART/timer IRQs starved — DAIFClr/MSR-DAIF/ERET are now IRQ
unmask poll points in shared semantics, and DBT does not inline
DAIFClr that clears I/F; PL011 RT latch must clear when the RX
FIFO drains or the Linux handler wedges with MIS=RT, DR empty.
Interpreter LDXR read+reservation registration is atomic under
the shared monitor lock (l_smp counter lost updates otherwise).

Shell proof, honestly labelled: Alpine `/init` emergency shell
was NOT reached in the timebox — with the SIGILL fixed,
nlplug-findfs' boot-media scan runs very long under both engines
(interp reached `Mounting boot media` + virtio vda bind; DBT
reached Loading boot drivers). The shell proof uses
`rdinit=/bin/sh` (`sys/virt-sh.dts`): prompt `~ #`, typed
`echo hello; uname -a; ...` with output, under interpreter
(89 s wall) and DBT (395 s wall, qemu-user host), logs
`sys/logs/{interp,dbt}-linux-shell.log`. Input injection is
pattern-timed (`sysrun --input-after '~ #'`, leading ESC[1;1R
answers busybox lineedit's cursor query).

Virtio-blk: virtio-mmio v2 transport + blk device in
`sys/machine.c` (one queue, descriptor chains, IN/OUT/FLUSH/
GET_ID, IOERR/UNSUPP status, used ring, SPI48 IRQ, FLUSH +
VERSION_1 features, file or memory backing). Bare-metal kernel
m_virtio PASS interp+DBT+qemu-system (ext2 superblock magic
read, write/flush/read-back last sector, get-id, OOB IOERR,
6 IRQs). Linux: virtio_blk binds, `[vda] 32768 512-byte logical
blocks`; initramfs has no ext2/ext4, so the mount proof is vfat:
interp mounts /dev/vda and cats HELLO.TXT (36 blk requests,
0 errors); DBT reaches FAT-fs mount in the 600 s timebox, cat
not yet printed. Machine tests 60->94 checks.

Multicore prototype: per-vCPU dbt_ctx/interp_ctx, state, TLB and
block cache; shared guest RAM (host coherence for translated
code, atomic bus accesses for devices); real PSCI CPU_ON/OFF/
AFFINITY_INFO via embedder callbacks (`DBT_TRAP_CPU_OFF`);
GICv2 SGI/PPI banking, SPI target masks, SGIR/CPENDSGIR/
SPENDSGIR, per-CPU GICC + timer PPIs; TLBI/IC/SMC broadcast
invalidation with apply-ack (`dbt_sys_request_invalidate` /
`dbt_sys_applied_seq`, embedder waits, applying its own queue
while waiting to avoid simultaneous-broadcast deadlock);
WFE/SEV event register with embedder broadcast wake.
Coherence rules: DBT vCPUs use host exclusives/LSE atomics on
shared RAM; interpreter vCPUs use a PA-keyed reservation
registry + global lock around LSE/CAS/STXR/LDXR; mixed
DBT+interpreter vCPUs on one guest are NOT coherent — run all
vCPUs in one mode. Proof kernel l_smp (2 vCPUs): PSCI CPU_ON
with context, IPI ping-pong x100, shared counter exactly
40000 (10k LSE LDADD + 10k LDXR/STXR per CPU), TLBI shootdown
(secondary sees remapped page after `tlbi vae1is`), WFE/SEV
handshakes, CPU_OFF/AFFINITY_INFO, CPU_ON again — PASS under
interpreter (x86 threads), DBT (aarch64 threads under
qemu-user; guest threads map to host threads, timing not
representative of a phone), and qemu-system -smp 2. Linux SMP
not attempted (A+B consumed the timebox); `sys/virt-smp.dts`
(cpu@1) is ready. Kernels now 14/14 interp+DBT UART-identical
+ qemu-system PASS (original 11 preserved).

## Final push (2026-12-22): sysreg inlines, SMP, built-in JIT

Hot EL1 sysregs inlined in translated code (SP_EL0, SPSel, DAIF,
TPIDR*, ELR/SPSR/ESR/FAR/VBAR/TTBR/CONTEXTIDR slot inlines; ID-reg
constants; DC NOP; DAIF unmask exits unchained for IRQ polling).
Before-profile insn_exits 4,390,905 (SP_EL0 86%); after run under
load timed out at 294,049 exits with DAIF/SP_EL0 exits eliminated
— same-milestone re-proof pending. Linux SMP interp proven, DBT
both CPUs online. Alpine /init emergency shell blocked on
nlplug-findfs scan cost. DBTBench built-in JIT via helper appex +
StikJIT (SideStore route; LiveContainer cannot run appex).
Duplicate LC_RPATH packaging defect found via device kick and
fixed with hard verification. See PROGRESS.md/ROADMAP.md table.
