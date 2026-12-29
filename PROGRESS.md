# Progress

- 2026-12-22: DESIGN.md + src/dbt.h API contract written by coordinator.
  Three builders spawned in parallel: translator core, reference
  interpreter + correctness harness, benchmarks + iOS proof IPA.
  qemu-aarch64 install attempted via apt (dev VM is x86_64; generated
  ARM64 host code needs qemu locally, real timing on iPhone).
- 2026-12-22 (bench/IPA builder): 8 benchmarks written (fib_iter,
  fib_rec, sieve, memcpy, matmul, vm, crc32, qsort), guest blobs build
  PIC/nostdlib, checksums pinned from x86 host harness (deterministic,
  poison-tested). Guest ABI defined in bench/METHODOLOGY.md (svc exit,
  result block in scratch) pending tests/GUEST_ABI.md. metrics.py +
  host/metrics.c (qemu stats, no wall-clock) ready; static fallback
  numbers recorded. iOS DBT Bench app (SwiftUI+CBench, MAP_JIT probe,
  bundle signing w/ 16KB-page CodeDirectory rewrite) written;
  Darwin SDK had been wiped, reinstalled from Xcode_27.1.xip.
  Interpreter standalone API (dbt_interp.h) adopted by bench runner.
- Translator core builder: read DESIGN.md/dbt.h; qemu-aarch64-static confirmed present. Verified encodings for integer/FP/SIMD/load-store/atomics against clang aarch64 assembler + llvm-objdump probes before writing decoder. Design: same-word re-emission with register renaming, pinned x0-x5, NZCV in host flags with x17 save around bounds/SMC compares, out-of-line exit/fault/SMC stubs, direct chaining via patchable nop->b, incoming-chain lists, SMC span check after stores + page refcounts.
- 2026-12-22 (bench): interpreter checksum check under qemu (metrics
  --interp): fib_rec/sieve/qsort run without trapping (>20s under qemu,
  unfinished); memcpy/matmul/vm/crc32 trap DBT_TRAP_UNIMPLEMENTED on
  32-bit logical-immediate insns, e.g. memcpy pc+0x234 `mov w12,
  #0x3ffff8` (ORR imm, 0x321d4bec), matmul AND imm 0x1200096d, vm ORR
  imm 0x321801b2, crc32 0x7200011f. Looks like sf=0 logical-imm decode
  missing in interpreter. Guest blobs are plain clang -O2 output; DBT
  core will hit the same encodings. Flagging for interp/core owners.
- 2026-12-22 (interp+harness): src/dbt_interp.c + dbt_interp.h written
  (standalone interp_ctx API + dbt_interp_step/run adapter). Adapter
  needs `const dbt_config *dbt_get_config(dbt_ctx*)` from core (weak
  symbol; without it adapter traps UNIMPLEMENTED, standalone API fine).
  CORE REQUEST: please add dbt_get_config (one-liner: return &ctx->cfg).
  Tests in tests/: 13 asm guests + 10 C guests, manifest-driven,
  randomized ALU differential vs Python model (24000 vectors).
  qemu-aarch64-static 8.2.2 available.
- 2026-12-22 (bench): metrics harness now links real core
  (decode/emit/runtime/trampoline + interp) and runs under qemu.
  fib_iter DBT: blocks=5 host/guest=6.964 dispatcher=6 chain_patches=4
  but checksum MISMATCH (got 29d983077a05c06e want 31c0f1e2450bd120).
  Dispatcher count proves loop chaining works; chain_hits=0 appears to
  be uncounted-by-design. Core correctness still in progress upstream.
- Translator core DONE (src/dbt_decode.c, dbt_emit.c, dbt_runtime.c,
  dbt_trampoline.S, dbt_internal.h, Makefile, COVERAGE.md,
  dbt_unit_test.c, dbt_smoke.c, guest_blob.h, freestanding/ shims).
  Same-word re-emission with renaming; pinned x0-x5 in x23-x28; NZCV in
  host flags with x17 save/restore around bounds/SMC compares (liveness
  analysed); direct chaining via patchable nop->b + incoming lists;
  flat-memory bounds check + precise fault stubs; SMC span check after
  stores + page refcounts + dbt_invalidate_range; back-edge budget
  in-code + indirect budget in dispatcher; bump code cache, full flush
  on exhaustion. Coverage: see src/COVERAGE.md (generated from decoder
  table). Traps precise for everything else incl. FP16 SIMD, crypto,
  SVE/SME, DC ZVA/system, LD2/3/4, single-lane structure, CASP.
  Proof: x86 unit tests 344 pass (decoder vectors from clang assembler
  probes, emitter word checks, cache/chain/SMC bookkeeping). qemu-
  aarch64-static smoke 25 pass: hand asm routines (sum/fib/FP/SIMD/
  call/NZCV-across-load/atomics/SMC/budget/faults) + clang -O2 compiled
  C guest blob (loops/array/switch/FP/CRC32, linked at guest base;
  recipe: clang --target=aarch64 -march=armv8.6-a+crc -O2
  -ffreestanding, ld.lld -T script .text+.rodata at 0x10000000,
  llvm-objcopy -O binary). Compiled guest caught a real bug: MOVK dest
  preload (insert semantics) — fixed, regression test added; also
  SADALP/UADALP accumulate preload.
  NOTE: qemu-aarch64-static vanished from /usr/bin mid-task (env reset
  lost apt install); re-extracted from cached .deb in
  /var/cache/apt/archives to /tmp/qemu-extract for final test run.
  `make test QEMU=<path>` if it is not on PATH.
  Known limits: chain_hits stat not counted (would tax fast path);
  no inline indirect-branch cache; host must have LSE+CRC32;
  chain_hits=0 documented in COVERAGE.md.
- 2026-12-22 (bench/IPA): ALL 8 guest checksums PASS under DBT locally
  (qemu metrics; table in bench/METHODOLOGY.md). Interpreter memcpy
  checksum OK locally; remaining interp verification in-app. Real-core
  DBTBench.ipa built+verified: 110,541 B, sha256 393df59b..., minos
  17.0/sdk 27.1, bundle signing 16KB pages/adhoc/CodeResources,
  entitlements get-task-allow+dynamic-codesigning. Notes:
  your_files/arm64-dbt/BUILD-NOTES.md. Container reset wiped qemu+SDK
  mid-task; both reinstalled. Sieve dispatcher=1.7M (direct exit not
  chaining?) flagged for core owner.
- 2026-12-22 (interp+harness, final): run_tests.sh full run:
  unit 20/20, guests-interp 23/23, random ALU vs Python model
  24000/24000 (seed 0x1A2B3C4D), native-under-qemu 17/17,
  DBT full-state vs interp 19/23, fuzz interp-vs-DBT 1000x200 match.
  DBT gaps found: memory check8 misexecute; CASP unimplemented;
  FMOV vector-imm (cmode 1111) unimplemented (simd+fp_test).
  Adapter leg 0/23 BLOCKED: core still lacks dbt_get_config
  (weak-symbol trap; standalone interp API unaffected). One-liner
  requested above. Details: tests/RESULTS.md.
  Note: qemu-aarch64-static vanished in env reset; restored via
  dpkg -i cached .deb in /var/cache/apt/archives.
- 2026-12-22 (core gap fix): memory check8 root cause = LDRSW-literal
  emitter used size11/opc10 = PRFM (no dest write) instead of
  size10/opc10 LDRSW; fixed + regression unit test. CASP/CASPA/
  CASPL/CASPAL (W/X pairs) implemented: operands snapshotted to even
  scratch pairs x8/x9+x10/x11 (pinned x23-x28 shift pair parity),
  bounds before host CASP, Rs commit after (precise fault), SMC
  checked, odd Rs/Rt traps. FMOV vector imm (cmode1111, 2S/4S/2D)
  implemented, reserved Q0 D-lane traps; mod-imm dest preload only
  ORR/BIC. dbt_get_config added to dbt.h/runtime (addition only,
  bench/iOS compatible) — adapter unblocked. Unmasked next: AdvSIMD
  structure LD/ST completed (multi LD1-4/ST1-4, lane LD1-4/ST1-4,
  replicate LD1R-4R, post imm/reg) after simd trapped at LD2; then
  FPSR.QC oracle bug (interp didn't set bit27 on saturating
  SQXTN/UQADD; DBT/native 0x08000010) fixed in interpreter helpers
  + inline saturating sites. COVERAGE.md regenerated.
  Proof: src make test 385 unit (was 344) + 25/25 qemu smoke;
  tests/run_tests.sh full ALL PASS: interp unit 20/20, guests-interp
  23/23, random 24000/24000, native 17/17, DBT 23/23, adapter 23/23
  (46/46 checks), fuzz 1000/1000x200. Details: tests/RESULTS.md.
  Remaining known divergences: interp structure oracle (traps valid
  LD2-4 lane + LD1 H-lane, LD2R-4R post-imm one element, accepts
  reserved FMOV-1D/LD2-4-1D); host atomics/CASP alignment-fault on
  unaligned guest addr where interp permits.
- 2026-12-22 (optimization pass): inline indirect-branch cache
  (4096-entry direct-mapped PC->host, tag=pc|1, base at state-48,
  flag-free eor/cbnz check, ~14 host insns/hit incl. budget; miss ->
  dispatcher refill; SMC invalidate clears entry, flush clears all;
  budget counted in-code at every indirect branch). Sieve diagnosis:
  NOT budget (infinite) and not SMC -- chain-owner bug: dispatcher
  patched entry block's exit[xi] while chained execution exited via
  another block's stub (1,697,060 DIRECT exits to loop head from
  prime block's b.hi, patch silently skipped). Fix: unchained stub
  stores owner pc in fault_addr, dispatcher patches owner. Results
  (qemu metrics, checksums all OK): fib_rec dispatcher
  32,310,470->16 (indirect 32.3M->3), vm 62,000,029->39 (62M->12),
  sieve 1,697,078->21, qsort 4,541,654->66 (indirect 112,689->4),
  matmul 1,563->28; fib_iter/memcpy/crc32 unchanged-small. Table in
  bench/METHODOLOGY.md. Proof: src make test 398 unit (was 385) +
  28/28 smoke (was 25; +icache loop dispatcher=6/10k br iters,
  +budget bounds cache-hit loop, +chain-owner sieve-shape
  dispatcher=8); tests/run_tests.sh full ALL PASS (unit 20/20,
  guests-interp 23/23, random 24000/24000, native 17/17, DBT 23/23,
  adapter 23/23, fuzz 1000x200). stats.indirect_exits now counts
  cache misses; new stats.indirect_cache_fills appended.
- 2026-12-22 (coverage audit + iOS integration, in progress): enumerating
  EL0 trapping families vs COVERAGE.md; adding differential guests for
  NEON three-different/by-element/across-lanes, FP converts/FRINT,
  structure ld/st variants, atomics; fixing interpreter oracle bugs
  found (structure single-lane/replicate decode known-divergent);
  writing COVERAGE_AUDIT.md + ios/INTEGRATION.md + ios JIT harness.
- 2026-12-22 (Phase 4 sys foundation, parallel track, new files in sys/
  only): SYS_DESIGN.md (EL0/EL1 exceptions ESR/FAR, stage-1 4K MMU +
  software-TLB fast path w/ host-pointer entries, sysregs, TLBI/block
  invalidation keyed (PC,EL,ASID), QEMU contrast, Linux checklist,
  core API extensions list in §7). Machine model sys/machine.{c,h}:
  RAM@0x40000000, PL011, GICv2 (SGI/PPI/SPI, priority/PMR/IAR/EOI,
  edge/level), CNTV/CNTP timer PPI27/30, virtio-mmio stub; map =
  QEMU virt,gic-version=2. Host tests 60/60 pass (x86_64; aarch64
  compile-checked). Five bare-metal kernels sys/kernels/ (hello,
  MMU identity+high map+fault ESR/FAR, SVC from EL0, timer+GIC 5
  ticks, WFI wake) ALL PASS under qemu-system-aarch64 8.2.2
  (apt qemu-system-arm; note /tmp tmpfs is full from other work,
  kernel Makefile logs locally). Linux artifacts verified: Alpine
  v3.20 aarch64 vmlinuz-virt (EFI zboot, 9.2MB) -> raw Image
  34,406,400B + initramfs-virt 8.8MB (URLs/hashes sys/LINUX.md);
  booted under qemu virt/gicv2 to Alpine init + emergency shell
  (Linux 6.6.134). No LazyDBT system boot claimed; DTB still to
  write, core integration per SYS_DESIGN §7.
- 2026-12-22 (Phase 2 optimizing translator): landed regalloc
  (16 pinned guest GP regs x0-x13/x29/x30 in host x23-x28/x0-x7/
  x29/x30, budget counter in host x8, pinned-base addressing;
  alt pin set x19-x22 measured worse 15,518 vs 14,952 static host
  insns, rejected), NZCV lazy restore (one mrs+msr per mem-op run),
  direct body-branch chaining for forward exits (range-checked,
  stub fallback) + branch-to-next merging, constant propagation
  (adr/movewide/add-imm/mov-reg, adrp+add + movewide-run folding,
  const-base bounds elision), intra-block bounds/SMC range proofs
  (SMC proof intra-block only; translate-time span elision unsound),
  adjacent LDR/STR combining into LDP/STP with precise fault
  fallback stub (smoke-verified at window edge). Dropped with
  analysis in DESIGN.md: RAS (push cost >= RET saving vs inline
  indirect cache, net-negative on fib_rec), full traces/superblocks
  (direct chaining leaves 1 branch; multi-range SMC + guards not
  worth it), cmp elimination (NZCV live-out/precise), FP pinning
  (scalar benches, no measured benefit). Metrics (qemu stats only):
  static host insns total 16,460 -> 14,914 (-9.4%), per-bench table
  + dynamic per-execution savings in bench/METHODOLOGY.md;
  dispatcher/indirect unchanged O(blocks), checksums 8/8. Proof:
  418 unit (was 398), 30/30 smoke (was 28), full harness original
  23 guests all legs + ALU 24000 + fuzz 1000x200 pass; 4 new
  Phase-3-track guests fail interp+DBT legs (coverage gaps there,
  not Phase 2). IPA rebuilt after this entry; see BUILD-NOTES.

## 2026-12-22 Phase 3 coverage audit + Phase 6 iOS integration (done)

- COVERAGE_AUDIT.md: 72 EL0 families, 42 implemented / 8 partial /
  22 trapping = ~64% family coverage (~71% excl. SVE/SME/MTE/PAuth/
  BTI/MOPS/newer; >90% dynamic for ordinary EL0 code). Trapping
  table with encodings + A15 same-ISA feasibility (not device-probed),
  ranked next list (whitelist fixes > crypto > FP16/dotprod/FCMA/
  BF16/I8MM > NEON completion > FJCVTZS/LDLAR/LDAPUR > DC ZVA/sysregs).
- 4 differential guests added (neon_diff, fp_convert, struct_ldst,
  atomics2): guests 23->27. Full harness green: unit 20/20,
  interp 27/27, random 24000/24000, native 21/21, dbt+adapter
  27/27 (54/54), fuzz 1000x200.
- Interpreter oracle fixes (dbt_interp.c only): structure LD/ST
  rewrite, LDAPR opcode, ADDHN family, SADDLV/UADDLV + scalar
  FADDP/FMAXP/FMINP, FRINT IXC + explicit frint_mode (nearbyint/
  fesetround broken freestanding), PMULL 128, FCVTXN round-odd +
  FCVTL fixes, FMULX sign, mod-imm reserved/ORR-BIC Q0, SQDMULH
  scaling, vector FCVT-int opc26/27.
- Core bugs reported, NOT fixed (optimizer owns core): B1 across
  whitelist (SMINV opc26/FMINV/FMAXNMV/FADDP-D trap), B2 fixed-point
  scale check, B3 by-element opc3/4/7/10/11, B4 ADDW/SUBW/ABDL/ABAL,
  B5 FCVTMU vector, B6 INS-element lane corruption after scalar FP
  (highest priority; guests work around via LD1 setup), B7 reserved
  across encodings accepted (FMAXV Q0, size3, opc11; SIGILL native).
  Excluded guest forms have NOTE comments pointing at audit.
- ios/INTEGRATION.md + ios/jit_harness.c (standalone, compile-checked
  arm64-apple-ios17.0 freestanding, not packaged; bench not extended):
  MAP_JIT/toggle/dual-map, StikDebug/TXM + TrollStore routes,
  increased-memory, cache sizing/flush, threading, guest memory,
  SMC/icache A15, bounds-check vs signals, system API gaps G1-G10
  (from sys/SYS_DESIGN.md, which now exists), Apple device-model
  categories listed only. Unproven: on-device JIT/iOS version/TXM,
  entitlement survival, full SDK build, A15 feature probe.
- 2026-12-22 (Phase 4 prep, sys/ only, no src/ edits): DTB written
  sys/virt.dts (hand-written to machine.h: 256MiB RAM@0x40000000,
  cortex-a72+PSCI hvc, GICv2 0x08000000/0x08010000, PL011 SPI1,
  timer PPI 29/30/27/26, virtio-mmio SPI16, chosen
  console=ttyAMA0+earlycon, initrd 0x49000000..0x4986264c),
  dtc 1.7.0 (apt device-tree-compiler) -> virt.dtb 1816B.
  VALIDATED under qemu-system-aarch64 8.2.2 with OUR DTB only
  (no -initrd/-append; initrd via generic loader at 0x49000000 so
  chosen is authoritative; 0x48000000 collided with QEMU's -dtb
  placement): Machine model LazyDBT virt, Linux 6.6.134, PL011
  ttyAMA0, arch_timer 62.5MHz, Run /init, Alpine Init 3.10.1,
  emergency shell. Log sys/logs/qemu-dtb-boot.log, `make qemu-dtb`.
  Artifacts cached sys/artifacts/ (gitignored; fetch_artifacts.sh +
  extract_image.py): vmlinuz-virt 9212416 sha256 573d0eb4...,
  initramfs-virt 8791628 sha256 90f5159c..., extracted Image
  34406400 sha256 f8fbdc03... (all match LINUX.md pins).
  Boot harness sys/boot_harness.{c,h}+boot_main.c: Image/FDT
  parse, placement/overlap/chosen validation (kernel RAM+text_off,
  DTB 0x47000000, initrd 0x49000000), PL011 TX stdout/file, reset
  state EL1h/DAIF/x0=DTB, SYS_DESIGN §7 callbacks (bus/IRQ/tick/
  WFI/timer), virtio ID default 0. Tests 39/39 + machine 60/60 on
  x86_64 AND aarch64 (gcc-aarch64-linux-gnu static +
  qemu-aarch64-static); boot_main --uart-smoke loads real artifacts.
  sys/INTERP_SYS.md: dbt_interp EL1 oracle design (shared
  src/dbt_sys.{c,h} walker/exception/sysreg, memory seam, trap
  contract, kernel/Linux test plan). Blockers for DBT Linux boot:
  core system mode itself (§7: dbt_sys_state, callbacks in dbt.h,
  WFI/HVC traps, walker+TLB, sysregs), Phase 3 EL0 coverage for
  busybox userland, virtio data path or DeviceID=0 (harness
  default), PSCI SYSTEM_OFF. No LazyDBT Linux boot claimed.
- 2026-12-22 (Phase 3 implementation): B1-B7 fixed (B6 root cause:
  copy decoder ignored U bit, INS-element imm4==0 aliased DUP
  element, emitter overwrote both lanes; not load-elision).
  Coverage extended same-ISA re-emission + interp oracle +
  differential guests: crypto AES/SHA1/SHA256/SHA512/SHA3, FP16
  SIMD, SDOT/UDOT/USDOT/SUDOT, FCMLA/FCADD, SQRDMLAH/SH,
  BF16/I8MM, FMLAL/FMLSL(+2), by-element H, scalar SIMD
  completion, FJCVTZS, FRINT32/64, BFCVT, LDAPUR/STLUR,
  LDLAR/STLLR, DC ZVA (64B, bounds+SMC), MRS CTR/DCZID/CNTFRQ
  emulated constants. Coverage ~89% of 72 EL0 families (was 64%),
  ~98% excl. SVE/SME/MTE/PAuth/BTI/MOPS/newer. Still trapping:
  SM3/SM4, LSE128, MTE, SVE/SME, MOPS, PAuth/BTI enforcement,
  CNTVCT/RNDR + other sysregs, DC/IC ops except DC ZVA.
  Harness: unit 20/20, guests-interp 31/31, random 24000/24000,
  native 25/25, DBT+adapter 31/31 (62/62), fuzz 1000x200;
  src make test 553 unit + 32 smoke; bench metrics 8/8.
  IPA rebuilt: DBTBench.ipa 136720 B sha256 80a1ea8d...,
  verify OK. Detail: COVERAGE_AUDIT.md Phase 3 completion.
- 2026-12-22 (Phase 4 implementation): EL1 system mode in core.
  Additive ABI (dbt_sys_state appended, EL0 offsets unchanged;
  dbt_config.system_mode + sys_callbacks; traps WFI/HVC/SMC/
  SYS_OFF/SYS_RESET; dbt_sys_reset). Shared src/dbt_sys.{c,h}
  (stage-1 walker 4K/TTBR0+1/TBI/EPD/AP-XN/HA-HD, exception
  entry/ERET banked SP, sysreg/TLBI/AT/DC-ZVA, CPACR FP trap,
  PSCI 1.1 HVC) used by DBT slow path + interpreter oracle.
  Software TLB in translated code (2048 entries, host-pointer+PF
  flags, class (ASID<<1)|EL, device slow path), blocks keyed
  (PC,EL,ASID) with TTBR1 global class, PA-page SMC, TLBI/sysreg
  invalidation, IRQ poll at 50k-back-edge quantum. Kernels:
  11/11 PASS interp + DBT (qemu-aarch64-static) + qemu-system,
  interp-vs-DBT UART byte-identical (added f_remap, g_el0abort,
  h_daif, i_zva, j_at, k_cpacr; sys/run_kernels.sh). Linux
  Alpine 6.6.134: interp to Run /init (105s wall), DBT to
  Run /init (guest 197.6s / 260s wall); emergency shell not
  reached in timebox, not claimed. Logs sys/logs/{interp,dbt}-
  linux-boot.log. Kernel-demanded fixes: MMFR0 TGran4=0,
  TPIDRRO_EL0 EL1-writable, MSR DAIF key, OSDLR, debug regs
  RAZ/WI; bugs exposed: interp 32-bit CMP truncating SP, MRS
  DAIF lsl encoding, AP[1]-implies-PXN walker, RAM host pointer
  4K alignment for TLB flags, misc_rcpc DC-ZVA alignment.
  Regressions: src unit 553/553 + smoke 32/32; tests/run_tests.sh
  ALL PASS (20/20, guests-interp 31/31, ALU 24000/24000, native
  25/25, DBT+adapter 62/62, fuzz 1000/1000); bench metrics 8/8;
  sys machine 60/60, boot harness 39/39, dbt_sys unit 46/46.
  Bench IPA rebuilt (additive ABI): DBTBench.ipa 150200 B
  sha256 85050c21... verify OK; phone timing unproven.
- 2026-12-22 (Phase 5 implementation): Linux shell + virtio-blk +
  multicore prototype. Profile (60s DBT boot): dispatcher 1.89M,
  sys-insn exits 1.33M; optimized TLB 4096 + PF_GLOBAL ASID-free
  kernel entries, indirect-cache global class, DAIFSet/Clr inline
  (Clr clearing I/F exits as IRQ unmask point), CNTVCT inline
  (host_cntvct verified 62.5MHz), dispatch-counted budget,
  split profile counters. Userland blockers fixed with
  regressions: STXR-to-COW must fault not fail (musl lock spin;
  kernel n_excl), SSHLL/USHLL missing (SIGILL), IRQ unmask-point
  polling (idle aliasing starved RX), PL011 RT latch clear on
  FIFO drain (handler wedge), interp LDXR registration atomicity.
  Shell: Alpine /init emergency shell NOT reached in timebox
  (nlplug-findfs scan; interp to Mounting boot media + vda bind,
  DBT to Loading boot drivers); rdinit=/bin/sh shell proven both
  engines (prompt + echo/uname; interp 89s, DBT 395s wall,
  logs/{interp,dbt}-linux-shell.log). Virtio-blk: mmio v2 +
  chains/read/write/flush/get-id/IRQ; m_virtio PASS
  interp+DBT+qemu; Linux vda bind + vfat mount+cat interp
  (36 reqs 0 err), DBT to FAT-fs mount in 600s. Multicore:
  per-vCPU ctx/state/TLB/cache, shared RAM, PSCI CPU_ON/OFF/
  AFFINITY, GICv2 banking/SGIR/SPI targets, per-CPU timer,
  TLBI/IC/SMC broadcast apply-ack, WFE/SEV event register;
  l_smp 2-vCPU PASS interp(x86 threads)+DBT(aarch64 threads
  qemu-user)+qemu-system -smp2 (IPI x100, counter exactly
  40000, TLBI shootdown, CPU_OFF/ON again). Linux SMP not
  attempted. Regressions: src unit 556 + smoke 32;
  tests/run_tests.sh ALL PASS (62/62, fuzz 1000/1000); bench
  metrics 8/8; sys machine 94, boot harness 39, dbt_sys 46;
  kernels 14/14 interp+DBT UART-identical + qemu-system PASS.
  IPA rebuild attempted: xtool Darwin SDK generation fails
  (handshakeFailed EOF; SDK cache wiped on VM replacement,
  Xcode_27.1.xip present locally but xtool still handshakes).
  Existing DBTBench.ipa unchanged (150200 B, sha256 85050c21...,
  Phase 4 core) — NOT a Phase 5 build, do not ship as one.
- 2026-12-22 (final push + built-in JIT): Sysreg inlines added
  (SP_EL0/SPSel/DAIF read+write/TPIDR_EL0/RO/EL1/ELR/SPSR/ESR/FAR/
  VBAR/TTBR0/1/AMAIR/CONTEXTIDR/PAR/AFSR/CSSELR slot inlines,
  SCTLR/TCR/MAIR/CPACR/CNTKCTL/MPIDR + ID-reg constant reads,
  DC-maintenance NOP; SP_EL1 correctly undefs at EL1, SP_EL0 only
  at EL1h; DAIF unmask exits unchained so dispatcher polls IRQ).
  New kernel o_sysreg PASS interp+DBT+qemu-system. Before-profile
  DBT shell boot (Run /bin/sh milestone): insn_exits 4,390,905
  (SP_EL0 3,796,500, MSR DAIF 240,012, DAIFClr 46,939, ID regs
  ~60k, DC ~16k). After-profile under heavy parallel load timed
  out at 1200s in wait_for_initramfs with insn_exits 294,049
  (daif=0, SP_EL0 gone from top; top now CNTV_CVAL/CTL timer
  regs ~244k) — exit reduction proven by counters, same-milestone
  after run NOT completed; DBT Linux shell re-proof after inlines
  pending a clean rerun. Linux SMP: interp proven (Brought up
  1 node, 2 CPUs + SMPHELLO42, logs/interp-linux-smp-shell.log);
  DBT SMP log shows both CPUs online (CPU1 booted, Brought up
  1 node, 2 CPUs, logs/dbt-linux-smp-shell.log) but shell not
  reached in timebox. Alpine /init emergency shell NOT reached:
  usbdelay=1 interp 900s timeout at Mounting boot media;
  root=/dev/vda vfat interp 900s timeout at Mounting root
  (nlplug-findfs modprobe scan is CPU-bound, not a wait).
  Regressions: unit 572 + smoke 32; harness ALL PASS (62/62,
  fuzz 1000/1000); bench 8/8; sys machine 94, boot_harness 39/39,
  dbt_sys 46; kernels 15/15 interp+DBT UART-identical.
  IPA: SDK reinstalled from kept Xcode_27.1.xip (XTL overrides);
  DBTBench v1.1 built-in JIT (pairing import + LocalDevVPN +
  DBTJITHelper.appex + vendored StikJIT 1.9.0 MPL-2.0, adapted
  Husk/SiliconShift GPL-2.0-or-later code, licenses in bundle).
  Build 2 instant-kicked on device (duplicate LC_RPATH from
  host-rpath neutralisation; same defect as SiliconShift v1/v2);
  build 3 dedupes, packager fails on duplicate rpaths, __LINKEDIT
  end==EOF fixed. LiveContainer: appex cannot run there; card
  detects LC_HOME_PATH; SideStore+keep-extensions is the built-in
  JIT route. On-device JIT/timing still unproven.
- 2026-12-22 (optimization phase, DBTBench v1.2 build 5): First
  on-device results (build 4, iOS 27.2.1): geomean dbt/native
  2.56x, worst memcpy 4.51/matmul 4.43/sieve 3.37. Memory-first
  optimizations: delta/limit runtime registers (x20/x21/x22),
  flag-free pow2 bounds check (sub/add/orr/and/cbnz, NZCV
  preserved), conservative 64B-window check with precise
  interpreter slow-replay for the last bytes (DBT_KIND_MEM_SLOW),
  4-slot range+SMC proof cache incl. reg-offset accesses,
  SMC span-from-base check (3 insns flag-free), extended-register
  address folding, pair source dedupe, BL return-address literal,
  budget-infinite direct back-edge chaining, tier-2 adaptive
  re-optimization (hot loop heads retranslated once on first
  backedge chain: quad combining 4xX/2xpair under one check).
  Cold/warm/headline timing split + translation_ms (core clock
  callback) + profile counters (helper/spills/dispatcher/memory
  checks static sites/mem_slow/retranslations) in results v2;
  chain_hits removed from output (never counted, documented).
  New coremark-style realistic bench (list+matrix+state machine,
  original code). Bench history in bench/HISTORY.md seeded with
  build 4. Correctness: unit 574 + smoke 32, harness totals
  20/20 + 32/32 + 24000/24000 (incl. new near_end guest: valid
  accesses ending exactly at window top), kernels 15/15,
  metrics 9/9 checksums. Static host/guest_live: memcpy
  11.631->8.416, vm 12.173->10.013, matmul 12.317->11.530,
  others ~flat statically (dynamic loop savings not visible in
  static ratio). On-device improvement UNPROVEN until build 5
  retest. IPA v1.2 build 5: 2,065,199 B, sha256 edcaf0b4...
  QEMU head-to-head parked per user; Rust eval + Arch boot prep
  running as parallel workstreams (rust-eval/, sys/arch/).
- 2026-12-22 (build 6, call/branch slimming): indirect-cache
  address fold (add shifted, -1/ret/br/blr, EL0+sys), adr/adrp
  constants from x22 guest_base (1 insn), inline NZCV restore
  before terminal b/bl/cbz/tbz so exits direct-chain. Call/return
  analyst report + docs/opt-analysis.md landed: next ranked are
  monomorphic PIC for ret/blr (13->5 host), loop idiom NEON
  recognition (guard+scalar tail), pin SP/x19 if scratch freed,
  superblock fallthrough merging; RAS stays last. Rust eval
  (rust-eval/REPORT.md): emitter prototype bit-exact 975/975
  vectors, emission throughput parity within noise, iOS lib
  builds; recommendation pending full report read. Correctness:
  unit 574+smoke 32, harness 20/20+32/32+24000/24000+25/25+
  64/64+fuzz 1000/1000, kernels 15/15, metrics 9/9. IPA v1.2
  build 6: 2,065,372 B, sha256 cd1a3d50... On-device still
  unproven; build 5 superseded before retest.
- 2026-12-22 (build 7, measurement-first round): build 6 device
  results ingested (geomean-8 2.070, 9-bench 2.047; fib_iter
  0.87x; crc32 +37.3% regression). Ablations: (A) cmp-form
  bounds check replaces flag-free pow2 check (CRC root cause:
  4-deep serial ALU chain into dependent table load; cmp form
  2-deep, mrs/msr off critical path; static host/guest crc
  6.612->6.561, memcpy 8.559->8.476, vm 9.633->9.474,
  coremark 10.867->10.473). (B) pin-map experiment
  x0-x9+x16-x19 REJECTED (vm/fib_iter/memcpy static worse;
  intra-block caching is the right route later). (C) monomorphic
  PIC ret/blr EL0: inline budget+tag compare, hit 5 host insns
  (ret, infinite budget) vs 12; sticky sighting policy
  (replace after 8 consecutive sightings of same target,
  demote at 16 replacements/256 sightings) so fib_rec's
  recursive ret survives; demoted/br/sys use inline icache
  (9-11 host); plain exact icache tag fixes odd-target
  aliasing (precise alignment fault restored); empty entries
  preset to miss trampoline. (D) NEON loop idioms tier-2 EL0:
  fill-byte/zero (64B/iter st1), copy (64B ld1/st1),
  fill-stp (64B), matmul (8-wide MLA x2, 32B/iter),
  crc32+fnv (table verified canonical vs crc32b at entry,
  unroll-4 crc32b, FNV serial chain remains). Guards:
  infinite budget, whole-range bounds, SMC disjoint,
  overlap rules; guard fail = scalar replay bit-identical;
  tail 1..chunk scalar so NZCV/live-out re-derived by guest
  insns. Static host/guest worsens on idiom benches (guard +
  scalar copy + fast loop all live); dynamic host/element
  drops ~10-50x (estimate, device proof pending).
  Results format v3: n=5 interleaved native/DBT, interp n=1,
  per-sample lines + median/min/variance summaries, profile
  adds invalidations/host_insns_generated/pic_*/idiom_blocks.
  Chain hits still not dynamically counted (would tax chained
  path; dispatcher_entries is the proxy, documented).
  Correctness: unit 584 + smoke 32 (incl. new build-7 tests:
  crc check-form regression, 5 idiom templates tier-2 only),
  harness ALL PASS (64/64 + fuzz 1000/1000), kernels 15/15
  interp+DBT UART-identical, bench metrics 9/9 checksums.
  Device geomean target <1.8x UNPROVEN until user rerun;
  combined build confounds per-opt device attribution (local
  ablations above are the per-opt evidence). QEMU TCG fair
  comparison planned in qemu-compare/, executes after build 7
  device test per user contract.
  IPA v1.3 build 7: 2,083,305 B, sha256 735ffb5e... (bundle
  signing/rpath/entitlements/LC_BUILD_VERSION/licenses
  verified in packaged IPA; SDK reinstalled from kept xip;
  /tmp qemu-extract scratch moved to qemu-compare/ to unblock
  Swift build). Awaiting user device rerun.
- 2026-12-22 (build 7 device results + freeze): user reran build 7
  on iPhone 13 Pro Max / iOS 27.2.1, format v3 n=5 interleaved
  medians, ingested as build-7-2026-12-22. Geomean-8 1.2171x
  (all-9 1.2769x) vs build 6 2.0703x / build 4 2.5567x — target
  <1.8x met. matmul 0.39x, memcpy 0.83x (NEON idioms,
  vectorization labeled), crc32 1.41x fixed below build 4,
  fib_iter 0.88x reproducible median, fib_rec 1.99x (PIC, 0
  demotions), sieve 1.73x, vm 2.28x, coremark 1.87x flat.
  qsort median +15.8% vs build 6 in noisy segment (native spike
  111ms, cold median 98.59, 1 PIC demotion) — unresolved.
  Scalar-vs-idiom honesty: excl matmul 1.4324x, excl
  matmul+memcpy 1.5699x, scalar-only ~1.6034x. Build 7 FROZEN
  as performance baseline (bench/BASELINES.md; IPA archived
  bench/baselines/DBTBench-v1.3-build7.ipa sha256 735ffb5e...,
  mirror in your_files/arm64-dbt/baselines/); builds 4/6/7
  permanent. QEMU TCG comparison POSTPONED by user 2026-12-22
  (no macOS access, UTM fork build cost) — future milestone, no
  QEMU/macOS CI work. Priorities now: NEON fast-path validation,
  qsort/PIC investigation, Arch boot, general scalar path.
- 2026-12-22 (Arch systemd iteration): ID_AA64FPFR0_EL1 added
  RO(0) in dbt_sys.c (all FP8 bits, none implemented; verified
  Arm ARM). Arch 7.4 kernel now boots past cpuinfo on interp+DBT
  (2 vCPU, slim bootargs cma=0/mitigations=off/cryptomgr.notests/
  trace_eval_sync+tracer_init_tracefs blacklisted). Interp:
  initramfs reached, insmod virtio_mmio hangs >10min (interp-only,
  DBT rc=0). DBT: insmod ok, vda 3GiB, EXT4 root r/w, switch_root
  to Arch systemd, systemd running (DL activity), login not yet
  reached — qemu-user harness slowness + service restart killed
  run1 at that point; rerun in progress. Logs sys/arch/logs/
  {interp,dbt}-arch-systemd*.log, detail sys/arch/README.md.
  Regression: sys 94+39+46, smoke 32/32.
- 2026-12-22 (build 8, scalar+PIC+idiom lanes): bimorphic PIC
  (qsort doc: median regression = session noise, policy flaw real;
  installs/misses/demotions expect ~3/10/0), NEON idiom aliasing
  fixes + idiom_diff 210/210, scalar lane (docs/build8-scalar.md):
  intra-block register caching x11/x12, writeback-after-access
  (fixes Rt==Rn store ordering), frame-pair combining,
  fallthrough merging (<=4 cond branches), register-offset host
  addressing [x13,x20], icache hash lsr fix (inline index now
  matches runtime for code >=64KiB/kernel VAs). Gate: unit 592,
  smoke 36/36, harness ALL PASS 64/64+fuzz 1000/1000, idiom_diff
  210/210, kernels 15/15, metrics 9/9 checksums. Device proof
  pending user rerun vs build 7 frozen 1.2171x.
- 2026-12-22 (build 8 device + build 9 fib fix): build 8
  geomean-8 1.236x vs build 7 frozen 1.2171x despite coremark
  -29.1%/qsort -19.7% (pic 3/9/0)/crc -7.3%/vm -5.7%/sieve
  -3.9%; fib_iter +88.3% (49.73->93.66ms). Root cause: merged
  b.ne backedge + dirty intra-block cache slot (x14) deferred
  commit to taken stub -> cache_dirty_mask disabled direct
  chaining -> stub+budget hop per iteration (13 host/3 branches
  vs 11/1). Fix: merged conditional backedges commit cache
  inline before branch (docs/build9-fib-fix.md), regression
  test added. memcpy +6.4% = session drift (idiom loops
  unchanged). Build 9 v1.5 IPA shipped, gate unit 594/smoke
  36/harness 64+fuzz/idiom 210/kernels 15/metrics 9. Device
  expectation estimate only: fib ~0.88x, geomean ~1.10x.
  DBT rerun: switch_root again, systemd then SIGILL (el0_undef,
  PID1, panic exitcode 4) — next: --trace-undef to name insn.
  Interp insmod hang + systemd SIGILL are remaining blockers;
  login not reached on either engine.
- 2026-12-23 (build 9 device + build 10): build 9 geomean-8
  1.1574x vs build7 1.2171x, fib 54.93ms, coremark 183.31
  (+22.5% vs b8, tight reps, unexplained -> NOT frozen, archived).
  Build 10: self-loop commit deferral, cache-voting fix,
  writeback direct-to-slot, commit pairing, TBL/TBX+FCCMP+
  scalar FCVT+MVNI-MSL coverage. Gate unit 596/smoke 36/
  harness 72+fuzz/idiom 210/kernels 15/metrics 9. IPA v1.6
  build 10 sha256 52730ec6... Device proof pending rerun.
- 2026-12-23 (build 10 device + build 11): build 10 geomean-8
  1.2193x, fib_rec +53.1% (108.02->165.35ms) real regression,
  fib_iter 55.85 (deferral applied, no recovery; store not the
  cost), later thermal drift noted in history. Culprit by
  elimination + dump: V2 commit pairing stp-to-state (~2/call,
  stp->ldr forwarding); reverted in build 11, unit regression,
  fib_rec host 1148, no stp-to-state in dump. Gate unit 634/
  smoke 36/harness 72+fuzz/idiom 210/kernels 15/metrics 9.
  IPA v1.7 build 11 sha256 d8900911... Device proof pending.
- 2026-12-23 (build 11 device + build 12): build 11 ingested
  geomean-8 1.1634x/all-9 1.2112x, fib_rec 114.85 recovered
  (stp revert confirmed), session charging/overheated native
  throttled. Build 12: vm Tier-1 live-value tables (scratch
  forwarding/extract CSE/addr CSE; vm emitted 3828->3798),
  R4 EL0 br budget removal (finite icache flush+dispatcher
  counting; vm ->3768), leaf frame-light template tier-2
  (dep_end SMC, leaf_blocks stat, tests/leaf_diff.c 13/13),
  add-imm0->mov. Gate unit 648/smoke 40/harness 72+fuzz/
  idiom 210/leaf 13/kernels 15/metrics 9. l_smp caught sys
  budget_infinite default bug, fixed. Darwin SDK had been
  wiped; reinstalled from kept Xcode_27.1.xip. IPA v1.8
  build 12 sha256 991a7d9f... Device proof pending cool+
  unplugged rerun.
- 2026-12-23 (build 12 device FAILED + build 13): memcpy+
  coremark DBT checksum FAILED all reps (trap=2 exit svc, wrong
  results), fib_rec 101.76 leaf_blocks=1, vm 184.36, qsort
  87.22, crc 106.37. Ingested FAILED, geomean-8 invalid.
  Reproduced locally exactly (tests/app_sequence.c + plain
  metrics; build-12 metrics 9/9 gate claim was stale). Root
  cause: scratch-alias forwarding did not reserve x9/x10, later
  alloc in same insn clobbered forwarded operand. Fix reserve +
  CASP alias clear + addr-CSE LDAPUR audit + idiom scalar live
  hygiene (docs/build13-alias-fix.md). Regression
  tests/run_app_sequence.sh PASS. Gate harness
  20+36+24000+29+72+fuzz1000, idiom 210, leaf 13, kernels 15
  (d_timer tick diff only), metrics 9/9. SDK reinstall needed
  ~/.swiftpm symlink to workspace (overlay 7.5G filled).
  IPA v1.9 build 13 sha256 a68bc9d2... Device proof pending
  cool+unplugged rerun.
- 2026-12-23 (Arch iter 3 + EL1 PIC): sys br/blr/ret now emit
  bimorphic PIC, slot-1 miss falls through to inline class-checked
  icache; dispatcher arms ONLY high-VA (TTBR1/global) targets via
  shared pic_on_miss (exact-pc compare ASID-independent; low-VA
  never armed). Gate: unit 658 (4 new sys-PIC emission checks),
  smoke 40/40, harness 72/72 + fuzz 1000/1000, sys machine 94 /
  boot_harness 39/39 / dbt_sys 46, kernels 15/15 UART-identical.
  Alpine-route systemd debug boots 6+7 (arch-alpine-debug-rng.dtb:
  log_target=console, debug, multi-user, rng-seed): crng init done
  at guest 0s, switch_root ~31 min wall, then ZERO systemd console
  output for 11 min (boot 6, runtime restart) and ~90 min (boot 7,
  restart near 7200 s timeout, stats/sample lost). Entropy and
  log-target ruled out as sole causes; block is pre-first-log or
  extreme slowness loading systemd from ext4/virtio. Login NOT
  reached. PIC boot-measured indirect-exit delta still owed (stats
  lost to restarts twice).

## Arch iteration 4 (2026-12-23)
QEMU proof: Alpine 6.6 + Arch rootfs (masked units) reaches
`alarm login:` — combo fine, silence DBT-specific. DBT boot 8
(instrumented init, masked image, --stats-interval 60, 3000 s):
switch_root rc-clean, zero systemd output, both vCPUs EL1 idle,
no EL0 spin, undef=0. EL1 PIC measured: indirect_exits 13.2M
(cpu1) vs 52.7M alpine5 baseline. Login NOT reached on DBT.
Detail sys/arch/README.md iteration 4.
- 2026-12-23 (build 14 device): geomean-8 1.1269x (parser exact),
  realistic 2.1795x (json 2.15 sha256 2.39 lz4 1.95 regex 1.71
  graph 1.48 matvec 4.20), vm 174.71, fib_rec 101.88, coremark
  129.71. Frozen as current baseline, IPA archived sha-verified.
  Matvec FP path: guest v regs in state, every FP op loads/stores
  state via v16-v19 scratches (store-load forwarding chains in
  9-insn hot loop). Build 15: FP pinning lane.
- 2026-12-23 (build 15 FP pinning): build 14 ingested/frozen
  (geomean-8 1.1269x exact, realistic 2.1795x). Guest v0-v7
  pinned host v0-v7 (trampoline q fill/spill, direct rename
  FP/SIMD/FP-ldst, byelem rm4 borrow sync/restore). Matvec hot
  loop 24->16 host/iter, spill_ld 117->36. Gate unit 674/smoke
  40/harness 72+fuzz/idiom 210/leaf 13/appseq 225/kernels 15.
  IPA v1.11 build 15 sha256 f4c9ec54... Device proof pending
  cool+unplugged. Detail docs/build15-fp-pinning.md.
- 2026-12-23 (build 15 device + build 16): matvec 142.33 (1.08x,
  FP pinning confirmed), realistic 1.7023x, geomean-8 1.1329x
  thermal session (regex native drift, fib_rec 108.65). Ingested
  thermal note, NOT frozen over build 14 (1.1269x). Build 16:
  win4 src-load alias forwarding/dup-operand reuse + win3 proof
  lookahead/SMC hi=inf (one-sided only). Ablation coremark host
  10138->7754, sha256 9464->9210, json 26878->26748. Gate unit
  713/smoke 43/run_tests fuzz1000/idiom210/leaf13/appseq full
  225/kernels 15/15 identical/ingest 12. IPA v1.12 build 16
  sha256 003b2c52... Device proof pending cool+unplugged.
  Detail docs/build16-win4-win3.md. Note: ~/.swiftpm symlink
  wiped again, restored to ios/.swiftpm-home; xtool hung on
  Xcode.xip prompt ~1h before kill (build with stdin </dev/null).
- 2026-12-23 (Arch iter6): IVAU page-scoped (was flush-all),
  per-page/VA/ASID block lists + per-ASID TLB slot lists kill
  hash/TLB scans, sys icache 32768->131072, inv counters.
  Gate sys 94/39/78, kernels 15/15, smoke 43/43. Boot13
  relaunched exit-after login: (boot12 killed t~1140s).
  Detail sys/arch/README.md iteration 6.
- 2026-12-23 (Arch iter6 boot13/14): boot13 switch_root t~4668s,
  systemd console output t~5232s (first Alpine-route systemd
  output), killed by runtime restart t=7011s near timeout,
  login NOT reached. Boot14 relaunched same run13 image,
  timeout 14400 exit-after login:, qemu-user extracted from
  cached .deb to /tmp/qemu-user (apt replay wiped/hung).
  Logs sys/arch/logs/boot14-{stdout,stderr}.log.
- 2026-12-23 (build 17 packaged): tier-2 loop regalloc P0+P1
  (split-entry, loop-carried cache, pin remap cap 8, canonicalize
  all observable exits) + BFMLAL rm4 fix. Gate unit 770/smoke 43/
  harness 38+fuzz1000/loop-diff 14/idiom210/leaf13/appseq full
  225/ingest12. Packaging paused on execution-risk check (SDK
  symlink/HOME/xtool prompt, docs/build17-security-warning.md);
  user explicitly approved after plain-words disclosure
  2026-12-23 16:36 CET. ~/.swiftpm symlink restored,
  swift sdk list -> darwin, build_ipa.sh </dev/null clean.
  IPA v1.13 build 17, 2,119,781 B, sha256 90fc2018...,
  verified plist 1.13/17, minos 17.0/sdk 27.1, helper 26.0/27.1,
  no dup rpaths, LINKEDIT end==EOF all binaries, 15/15 blobs
  byte-exact, synced sources identical. Device proof pending
  cool+unplugged.
- 2026-12-23 (build 17 device + build 18 packaged): build 17
  ingested verbatim, geomean-8 parser 1.1279x (reported
  1.1280x), realistic 1.5508x, sha256 61.00, coremark 123.54
  (build16 regression gone); thermal drift, NOT frozen,
  build 14 remains frozen, IPA archived baselines/. Build 18
  hardening emit hunks: CSDB pass-through + EL0 DC UCI/CVAP
  inline gate + unit checks; coremark alignment skipped
  (recovered without it). Gate unit 774/smoke43/harness ALL+
  fuzz1000/idiom210/leaf13/ingest12/appseq225/sys94-39-78/
  kernels15/15. IPA v1.14 build 18, 2,119,747 B, sha256
  fb8a62b1..., verified plist/minos/helper/rpaths/LINKEDIT/
  blobs/sources. Cool-device proof pending.
- 2026-12-23 (build 18 device, FROZEN): cool session geomean-8
  parser 1.1182x (reported 1.1181x), realistic 1.5519x,
  all-15 1.2736x, all checksums OK. Beats build 14 1.1269x
  and build 16 1.1234x; coremark 123.48 (regression gone),
  sha256 56.83, json 43.24, vm 179.09 (248 outlier rep,
  median ok, ratio 1.90x = build 14). No unexplained
  regression; frozen as current baseline, IPA+results
  archived bench/baselines/ + your_files mirror. Actual IPA
  sha256 fb8a62b1...b9f716176f22 (earlier handoff suffix was
  build 17's). Build 19: json/vm loop-carried proofs/dispatch.
- 2026-12-23 (build 19 loop-carried mem proofs, implementation
  lane; IPA packaging left to parent after build-18 ingest):
  tier-2 loop versions now hoist bounds+SMC checks for
  imm-offset accesses whose base reg is never written in the
  body to a normal-entry guard (flag-free pow2 form, cmp+mrs/msr
  otherwise), seed reserved proof slots so backedge iterations
  skip sub/cmp/b.hi + ldur/sub/tbnz (json [x0] parser-pos store
  = 6 host/char est.), and demote on guard failure
  (DBT_KIND_LOOP_GUARD, sticky pc set, proof-free retranslate:
  exact fault/mem-slow/SMC/never-reached semantics). Ablation
  DBT_LOOP_PROOF off = build-18 static stats identical all 15;
  on: json host 27394->27318 checks 332->329 smc 171->168
  proofs 3, vm 3772->3740/61->60/26->25 proofs 1, sha256
  9766->9552 checks -9 smc -5 proofs 6, graph -12/-1/-1 proofs 1,
  other 11 identical, spill unchanged, demotions 0. Gate on
  shipped tree: unit 787 (proof-only 781, proof-off 779), smoke
  43, harness unit20/guests38/random24000/native31/dbt76/
  fuzz1000/loop24 (9 new proof differential cases), idiom 210,
  leaf 13, appseq full 225, kernels 15/15 UART-identical,
  ingest 12. Detail docs/build19-loop-proofs.md. Device proof
  pending cool+unplugged rerun vs build 18 frozen.
- 2026-12-23 (build 19 packaged): loop-carried invariant-base
  entry-guard mem proofs + demotion. Ablation json/vm/sha/graph
  host down, flags-off identical. Gate unit787/smoke43/fuzz1000/
  loop24/idiom210/leaf13/appseq225/kernels15/ingest12. IPA
  v1.15 build19 2,123,436 B sha256 02858882..., packaged plist
  1.15/19 verified. Cool-device proof pending vs frozen b18.
- 2026-12-23 (build 19 device, warm, NOT frozen): ingested
  verbatim bench/results-build19-2026-12-23.txt v1.15/19 sha
  02858882..., geomean-8 parser 1.1232x (reported 1.1231x),
  realistic 1.5873x, all-15 1.2883x, checksums OK. Warm/native
  drift vs cool build 18; build 18 (1.1182x) remains frozen.
  vm 171.76 (from 179.09, loop proofs), json 44.87, sha 57.48,
  coremark 124.99. IPA archived bench/baselines/. User asked
  when VM-on-phone test: LazyVM prototype lane started
  (docs/lazyvm-phone.md). Arch boot17 running (iteration 7
  binary, insmod leg t~604s at check, login pending).
- 2026-12-23 (LazyVM v0.1 packaged): ios/LazyVM cloned from
  DBTBench, bundle com.lazy.arm64dbt.vm v0.1/1, sys machine+
  boot_harness+core, 1 vCPU, 256 MiB RAM, Alpine Image.gz+
  initramfs+virt-sh.dtb resources, serial console UI, code
  cache claim ladder 64->32->16 MiB. IPA 19,939,397 B sha256
  04db245a..., verified plist/minos17/sdk27.1/helper/rpaths/
  LINKEDIT/resources. Phone proof pending (JIT claim size,
  time to shell prompt). Plan docs/lazyvm-phone.md, notes
  your_files/arm64-dbt/LAZYVM-NOTES.md.
- 2026-12-23 (LazyVM v0.1 PHONE SUCCESS): user 19:52 CET "it's
  running smooth it took like 10-15s to boot". Alpine 6.6.134
  to `~ #` prompt, `help` builtins listed, kernel Image.gz
  9152370->34406400 initrd 8791628 dtb 1832. 64 MiB
  brk-prepared dual-map code-cache claim PROVEN on device
  (top of 64->32->16 ladder). Log sys/lazyvm-phone-boot1.log
  (reconstructed from user paste, elisions marked, no
  fabricated kernel lines). IPA archived
  bench/baselines/LazyVM-v0.1-build1.ipa + your_files mirror,
  sha256 04db245a... verified all copies. Owed -> v0.2:
  job-control tty ("can't access tty, job control off").

## LazyVM v0.2 (2026-12-23)
Proper init/job control, virtio ext4 disk persistent, 2vCPU option, stats overlay boot-to-ready, uname test. Guest QEMU+interp validated. IPA v0.2/2 20500219B sha256 f82361994b1384a8a44edd789a6055f2fe880b5f00da09e712242ba7155fb325 packaged verified, awaiting phone test.
- 2026-12-24 (LazyVM v0.2 PHONE, 74s + v0.3 boot-speed): user
  17:29 CET 2vCPU+disk boot 74s wall, LAZYVM_READY,
  uname/nproc2/free/ls /mnt OK. Log sys/lazyvm-phone-boot2.log.
  Guest segments: kernel->/init 19.14, vda 31.83, EXT4 mounted
  73.24. Diagnosis: mount itself is NOT the stall (interp phase
  split: mount 0.66s guest, only 8 virtio reqs whole boot; QEMU
  reference mount segment 2.3s, total 8.5s 2CPU / 4.75s 1CPU
  v0.3 guest). Silent segment = ext4-stack insmod (ext4.ko
  1.59MB) + `mdev -s` sysfs scan (~16s interp segment, redundant
  with devtmpfs). Fixes v0.3: (1) virtio NO_INTERRUPT re-read
  after used-ring update (lost completion IRQ race) + counters
  (flush/fsync ns/suppressed) + level-high SPI16 DTB;
  (2) DSB-deferred cross-vCPU broadcast coalescing in core
  (local immediate, peer at guest DSB/budget exit; single-vCPU
  byte-identical; gate unit788/smoke43/guests38/fuzz1000/
  appseq225/kernels15/15); (3) WFI wake generation + SGI/
  QueueNotify wake, lost-wake fix; (4) guest init phase
  timestamps, noatime mount, mdev only as fallback, eager
  itable/journal mkfs seed; (5) stats overlay virtio/bcast
  counters; default 1vCPU labeled, 2vCPU experimental slower.
  Local A/B interp guest mount segment 2CPU 45.2s / 1CPU 65.6s
  pre-fix structure (insmod+mdev dominated). IPA v0.3 build 3
  20,503,064 B sha256 44ea9cb6..., packaged verified plist
  0.3/3 minos17/sdk27.1 helper26/27.1 no dup rpaths LINKEDIT
  EOF resources manifest-ok. v0.2 archived baselines/
  LazyVM-v0.2-build2.ipa sha f8236199 verified. Phone proof
  pending: 1vCPU default boot-to-ready target <20s, then 2vCPU.
- Arch iter7 (2026-12-23/24): VMALLE1 flush scoping (global TTBR1 blocks survive; inv_all 41->9) + sys icache 2-way then 4-way set-assoc (131072 sets x4, 16MiB, LRU stamp). Boot23 switch_root t~1009s vs 3145s 2-way, svc3898 then manager-fail/freezing. Gate unit788 smoke43 sys94/39/78 kernels15/15. Login NOT reached: PID1 unit-load spin phase (blocks flat, uart1370) outlasts runtime restart cadence; generators removed + getty.target + masks did not cure. Boots15-32 logs in sys/arch/logs/, detail sys/arch/README.md. No IPA packaged (security stop).
