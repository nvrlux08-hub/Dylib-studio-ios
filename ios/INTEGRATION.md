# LazyDBT Phase 6 — iOS guest-host integration

Date: 2026-12-22. Scope: what plugging LazyDBT into an iOS app that
hosts an ARM64 guest needs — JIT memory, code cache, threading,
guest memory, SMC/icache, faults, system-mode API gaps, and (list
only) Apple device models an iOS guest would need. Prototype:
`ios/jit_harness.c` (standalone, compile-checked, not packaged).
Existing precedent: `ios/DBTBench/Sources/CBench/cbench.c` already
does MAP_JIT + dlsym'd `pthread_jit_write_protect_np` +
signal-guarded JIT probe + `sys_icache_invalidate` callbacks into
`dbt_config`, 16 MiB code cache, serial background execution.

Target device context: iPhone 13 Pro Max (A15). Host iOS version
not established in this audit — JIT route depends on it, see below.
Nothing in this doc is on-device proven; unproven items are marked.

## 1. JIT memory — getting executable pages

Apple's model: a `MAP_JIT` region is either writable or executable
per thread, toggled with `pthread_jit_write_protect_np(0/1)`, then
`sys_icache_invalidate(p,n)` before executing freshly written code
(Apple, "Porting just-in-time compilers to Apple silicon"). The
core already exposes exactly the two callbacks this needs:

```c
cfg.icache_flush  = sys_icache_invalidate;      // after emit/patch
cfg.code_writable = toggle via pthread_jit_write_protect_np;
```

cbench.c resolves `pthread_jit_write_protect_np` via `dlsym`
because the iOS SDK header gates the declaration as macOS-only;
keep that. `__clear_cache` shim routes to `sys_icache_invalidate`
(core default flush references it).

The hard part is entitlement: ordinary third-party iOS apps do not
get `dynamic-codesigning`. Routes, in order of practicality for a
sideloaded guest-host app:

1. **StikDebug / StikJIT (debugger attach).** Acts as an on-device
   debugger (pairing file + loopback VPN/developer services);
   debugger-attached processes may JIT. App needs `get-task-allow`
   (personal-team SideStore/Sideloadly signing usually provides it;
   enterprise/distribution may not). Reported floor iOS 17.4+.
   **TXM/SPTM caveat:** on A15/M2-or-newer with iOS 26, debugger
   attach alone may not make freshly written pages executable —
   secondary sources describe a StikDebug JIT script/protocol where
   the debugger authorises each 16 KiB code page, possibly with an
   execute-only region + writable alias via `vm_remap`. Verify
   against current StikDebug integration docs before implementing;
   this audit did not. Design consequence either way: **allocate
   the code cache once, at max planned size, before first
   execution; never grow/realloc it.** Page authorisation, if
   needed, is then a one-time pass over a fixed region.
2. **TrollStore.** Reported support iOS 14.0b2–16.6.1, 16.7 RC,
   17.0; not 17.0.1+. Preserves arbitrary entitlements, per-app JIT
   toggle. On A12+ / iOS 15+, `dynamic-codesigning`,
   `com.apple.private.cs.debugger`, and
   `com.apple.private.skip-library-validation` are banned without
   PPL bypass and can crash launch — so the current
   `ios/entitlements.plist` (`get-task-allow` +
   `dynamic-codesigning`) is route-dependent: fine for
   SideStore/StikDebug if preserved, potentially launch-crashing
   under TrollStore on A15. Ship per-route entitlement sets.
3. **App Store / TestFlight:** no JIT. Interpreter-only fallback
   (`dbt_interp_run`) is the only option; keep it working and
   honest about speed (orders of magnitude slower). This is also
   the fallback when the JIT probe fails — cbench.c already
   signal-guards a write/execute `ret` probe; keep that pattern
   and surface "JIT unavailable" in UI rather than crashing.

**Dual-map alternative:** writable alias + executable alias of the
same pages via Mach `vm_remap` (or `mach_vm_remap`). Removes the
per-thread toggle and lets a translator thread write while vCPU
threads execute. Cost: core currently assumes one `code_cache`
pointer for both emit and execute (`dbt_config.code_cache`), and
chain patches write through that pointer. Dual-map needs an API
change (separate `code_write`/`code_exec` bases + offset
translation in emitter patch sites) or an embedder-side guarantee
that the two aliases are at a fixed delta the core is told about.
Not needed for v1 single-vCPU; needed if TXM page authorisation
forces execute-only mappings, or for multi-vCPU. Flagged as API
gap G6 below.

**Increased memory:** `com.apple.developer.kernel.increased-memory-limit`
raises the jetsam/resident limit on supported devices (iOS 15+);
`com.apple.developer.kernel.extended-virtual-addressing` expands VA
space only, not resident limit. Sideloading may drop the
entitlement unless the App ID/provisioning includes it — verify at
runtime with `os_proc_available_memory()` and size guest RAM +
code cache to the measured budget, not the entitlement's promise.
Entitlement does not create RAM: A15 iPhone 13 Pro Max has 6 GB
total, shared with iOS. Budget hard caps regardless (below).

## 2. Code-cache sizing and flush policy

Current: bench 16 MiB, harness 8 MiB, jit_harness prototype 4 MiB.
Core: bump allocation, full flush on exhaustion
(`dbt_flush_all` semantics internally), SMC invalidation leaves
dead space until flush.

Sizing guidance:
- Host expansion is roughly 1.5–3× guest code bytes for translated
  blocks + exit stubs + chain patches (measure per guest via
  `dbt_stats.host_insns_emitted` vs `guest_insns_translated`).
- 16 MiB holds on the order of 5–10 MiB of hot guest code — ample
  for EL0 guests, tight for a kernel+userspace system guest.
  32–64 MiB is reasonable if memory budget allows; allocate once
  (TXM authorisation, §1), so err large within budget.
- Flush policy: full flush is simple and correct; cost is
  retranslation of hot blocks (visible as a hitch). Mitigations
  in order: (a) size cache so flushes are rare; (b) flush only at
  trap/budget boundaries on the vCPU thread (core already only
  flushes between blocks — embedder must not call
  `dbt_flush_all`/`dbt_invalidate_range` concurrently with
  `dbt_run` on another thread; current API says "safe between
  dbt_run invocations"); (c) future: generational/two-region cache
  or block eviction — API gap, not v1.
- SMC-heavy guests (JIT-in-guest, loaders) churn dead space;
  `stats.invalidations` + `code_cache_flushes` are the signals to
  watch in the bench UI.

## 3. Threading

- **One vCPU thread owns the `dbt_ctx`** and is the only thread
  that calls `dbt_run`, emits/patches (via core), and toggles
  `pthread_jit_write_protect_np`. The toggle is per-thread: UI or
  I/O threads must never toggle it or execute translated code.
- **UI thread** (main): SwiftUI/UIKit only; sends input/lifecycle
  events to the vCPU thread via a queue; receives framebuffer/
  console/trap notifications via dispatch to main. Never blocks on
  vCPU; vCPU never blocks on UI (bounded queues, drop/coalesce
  input).
- **I/O thread(s):** disk/network/audio completion, posting events
  into the machine model; interrupt injection is a flag/callback
  the dispatcher polls at block/budget boundaries (per
  sys/SYS_DESIGN.md §7 — no async entry into translated code).
- **Scheduling quantum:** `dbt_run(ctx, budget_backedges)` with a
  capped budget (e.g. ≤100k back-edges in system mode) bounds
  interrupt latency and gives the embedder regular trap exits for
  input, rendering, watchdog, and app-lifecycle (backgrounding:
  stop vCPU thread cleanly at a budget boundary; iOS may suspend
  or kill — persist guest state only if the product requires it).
- **Multi-vCPU:** not in v1 (one guest thread per ctx). Real
  multicore needs shared guest memory with host atomics (already
  same-ISA), per-vCPU code caches or a locked shared cache,
  dual-map or toggle discipline per thread, and exclusive-monitor
  semantics across vCPUs. API gap G5.

## 4. Guest-memory mapping

Current core: one flat contiguous window (`guest_mem`,
`guest_base`, `guest_size`), inline bounds check per access,
precise MEM_FAULT trap with fault address. Options:

| Strategy | Pros | Cons / status |
|---|---|---|
| **Flat window (current)** | fastest, precise faults, simple SMC span check | one contiguous VA range; sparse guest VA (kernel high map + low map) wastes VA or needs huge reservation; no MMIO holes |
| mmap reservation, sparse commit | guest VA layout mirrors real machine; guard pages; copy-on-write snapshots; file-backed RAM | core API supports one window only; bounds check becomes range+commit check; MMIO still needs callback |
| mmap + signal faults (guard pages) | removes inline bounds check | see §6 — not recommended v1 |

Recommendation: flat window for EL0 guests (reserve VA with
`mmap(PROT_NONE)` + commit, or plain malloc for small guests).
For system mode, sys/SYS_DESIGN.md's machine model (RAM at
0x40000000, devices at fixed PAs) maps onto a flat PA window with
bus callbacks for device ranges — API gap G2. Extended virtual
addressing entitlement helps reserve a large sparse window if
needed; resident pages are what count against jetsam.

Alignment: guest RAM base should be 16 KiB-page aligned (iOS page
size) so future guard-page/protection tricks remain possible.

## 5. SMC and icache invalidation on A15

- Guest stores to code pages: core already span-checks stores
  against translated ranges and invalidates (SMC guest passes
  interp/native/DBT). Cost is the 4-insn span check per store;
  `wrap_mask_memory` removes bounds check but not SMC logic —
  only enable for trusted guests where wrap-fault semantics are
  acceptable.
- Host writes to guest code (loader, debugger, snapshot restore):
  embedder must call `dbt_invalidate_range(ctx, addr, len)` between
  `dbt_run` calls (jit_harness.c exercises exactly this cycle).
- Host code writes (emit/chain patch): core calls
  `icache_flush` → `sys_icache_invalidate`. On A15, icache/dcache
  are not coherent for self-modifying code; the invalidate +
  barrier sequence in `sys_icache_invalidate` is required, not
  optional. Cross-thread: if a translator thread ever writes code
  another thread executes (dual-map future), invalidation must
  complete before the executing thread is told the block exists —
  publish via atomic flag + barrier, never via the chain patch
  alone.
- Guest `DC/IC` cache maintenance and `DC ZVA` trap SYSTEM today;
  for system mode they must be emulated as no-ops/invalidations in
  the runtime (COVERAGE_AUDIT.md ranked item 6).

## 6. Signal-based faults vs bounds checks

Keep **bounds checks** (current). Precise guest PC/state on fault,
portable, no signal-handler reentrancy, works identically under
qemu/CI. Signal-based guard-page faults could remove the inline
check but: recovering precise guest state from a host SIGSEGV
inside translated code requires PC→guest-PC mapping for every
host instruction (or accepting imprecise faults); host bugs become
indistinguishable from guest faults; MAP_JIT/TXM faults and
write-protect violations also arrive as signals; iOS restricts
some signal handling in sandboxed apps. Revisit only with
profiling evidence the bounds check is the bottleneck (it is
~2–3 host insns per access; SMC span check is the bigger cost).

Signals still have one legitimate use: the JIT availability probe
(cbench.c pattern) and last-resort crash reporting with guest PC
from state.

## 7. Engine API gaps for system mode

`sys/SYS_DESIGN.md` exists (Phase 4, design + machine prototype;
no system code in `src/` yet). Its §7 is the contract; gaps from
the iOS embedder's seat:

- **G1 State:** banked SPs, ELR/SPSR/ESR/FAR/VBAR, SCTLR/TTBR/TCR/
  MAIR/CPACR, DAIF+EL+SPsel, timer regs — `dbt_state` extension.
- **G2 Machine callbacks in `dbt_config`:** `system_mode` flag,
  `bus_read/bus_write` (MMIO), `irq_pending`, `tick`, timer
  backing. Embedder (iOS app) supplies devices; core must not
  hard-depend on `sys/`.
- **G3 Trap kinds:** WFI, HVC (PSCI), SMC; IRQ injection via poll
  callback/flag, checked at budget boundaries.
- **G4 Reset/entry:** `dbt_sys_reset(ctx, pc, x0_dtb)`.
- **G5 Multi-vCPU:** shared memory coherence, per-vCPU caches,
  exclusive monitor, interrupt routing. (Single vCPU v1.)
- **G6 Dual-map code cache:** separate write/exec bases (TXM
  execute-only pages, translator thread). §1.
- **G7 Host feature detection:** embedder/core must probe A15
  extensions (crypto, FP16, dotprod, BF16/I8MM, FJCVTZS…) before
  enabling re-emission of those families; today host baseline
  ARMv8.2+LSE+CRC32 is assumed. A `dbt_config.host_features`
  bitmask set from sysctl/ID-register probe.
- **G8 Debug/single-step:** interpreter single-step exists
  (`dbt_interp_step`); system-mode oracle step + breakpoint/watch
  hooks do not.
- **G9 Stats:** TLB hits/misses, walks, exceptions by EC, IRQ
  entries, WFI exits (SYS_DESIGN §7.6) — needed to tune quantum
  and cache sizes on device.
- **G10 Trap callback:** today `dbt_run` returns trap kind and
  embedder loops; fine for v1, but high-rate MMIO/syscall exits
  may want an in-run callback to avoid dispatcher re-entry cost.
  Measure first.

## 8. Apple device models for an iOS guest — categories only

Explicitly **out of scope to clone**. An iOS guest (as opposed to
a Linux/EL0 guest) would need models in these categories, none of
which exist or are planned here: SoC CPU complex + interrupt
controller (AIC), timers/watchdog, memory controller + IOMMU
(DART), storage (NVMe/ANS), display + GPU (Apple GPU command
processor), input (touch/multitouch, buttons, haptics), audio
codec/DSP, networking (Wi-Fi/BT/cellular baseband), USB/Thunderbolt
controllers, sensors (IMU, ALS, proximity, barometer), camera ISP,
Secure Enclave + boot chain (iBoot, SEP firmware, signing),
firmware/device-tree/ACPI-equivalent, power management (PMU,
thermal), and the proprietary coprocessors (ANE, AMX, ISP, media
engines). Listing only, per assignment. Realistic guest targets
remain EL0 binaries and Linux system mode (sys/SYS_DESIGN.md).

## 9. Prototype

`ios/jit_harness.c`: standalone C, exercises MAP_JIT alloc,
`code_writable`/`icache_flush` callbacks, create → run (SVC trap,
x0 check) → host-patch guest code → `dbt_invalidate_range` → rerun
→ `dbt_flush_all` → rerun → stats → destroy. Compile-checked
2026-12-22 for `arm64-apple-ios17.0` with clang 23.1.8,
freestanding (no iPhoneOS SDK headers on dev VM; Apple APIs
declared with SDK signatures). Not packaged, not run on device.
Bench app was not extended, per assignment.

## Unproven

- On-device JIT via StikDebug/StikJIT on the user's iPhone 13 Pro
  Max (iOS version unknown here; TXM behaviour on iOS 26/A15 from
  secondary sources only).
- TrollStore route applicability (depends on iOS version).
- Increased-memory entitlement survival through the user's signing
  route; actual `os_proc_available_memory()` budget.
- Full SDK build of jit_harness.c (headers unavailable on VM).
- A15 extension support per family (COVERAGE_AUDIT.md) — probe on
  device before enabling re-emission.
- Code-cache size/flush hitch and bounds-check cost on A15 silicon
  (all current numbers are qemu TCG).

## Built-in JIT (2026-12-22)

DBTBench enables JIT itself: pairing-file import (Files picker,
validated RPPairing plist, stored Documents/StikJIT/
pairingFile.plist), LocalDevVPN detect/open (localdevvpn://enable?
scheme=dbtbench, utun 10.7.0.0/16 probe), Bonjour
_remotepairing._tcp port discovery, DBTJITHelper.appex running
vendored StikJIT 1.9.0 (MPL-2.0, unmodified) attaching over
RemotePairing and running dbt-jit.js; app claims 16 MiB MAP_JIT
code cache via brk prepare, detaches, re-probes without relaunch.
Adapted from Husk/SiliconShift (GPL-2.0-or-later); license texts in
bundle legal/. External StikDebug fallback retained.
LiveContainer cannot run app extensions: card detects LC_HOME_PATH
and reports built-in JIT unavailable there; SideStore install with
extensions kept is the working route. Packaging fails on duplicate
LC_RPATH (dyld instant-kick defect, also SiliconShift v1/v2) and
asserts __LINKEDIT ends at EOF. On-device enable/timing unproven.
