# Coverage + correctness hardening audit — 2026-12-23 (lane B)

Read-only `src/` audit. No IPA, no source edits; parallel lanes own
implementation. Method: (1) structured decoder fuzz vs objdump
validity, 300k words × 2 seeds (42 repeat + 20261223 new), helper
built from current `src/dbt_decode.c` to `/tmp`; (2) static scan of
the real Arch guest binaries through the real decoder; (3)
assembler-verified targeted probes (clang
`-march=armv8.6-a+bf16+i8mm+dotprod+fp16`) for every candidate
claimed real below; (4) ID-register field decode of `src/dbt_sys.h`
constants; (5) interpreter FP source audit. Fuzz validity is
objdump-grade; only assembler-verified forms are ranked as gaps.

## Headline

Build-10 fixes closed the base-ARMv8 holes: busybox, musl ld.so,
systemd, libsystemd, bash now scan **0 trapping sites**; libc (94)
and libcrypto (2088) traps are entirely MTE/GCS/SME/SVE/SM3/SM4
behind honestly-zero hwcap fields. Remaining hardening is four
partial-advertisement lies, one scalar whitelist hole, and the
interpreter FP oracle limits. Nothing found silently misexecutes in
the DBT; every gap traps precisely.

## Ranked fixes

### 1. BFMLALB/BFMLALT trap despite BF16=1 advertised — hwcap lie
- `ID_AA64ISAR1.BF16[47:44]=1` (`DBT_ID_ISAR1`), kernel sets
  HWCAP2_BF16; ML libraries (oneDNN-class) select BFMLAL kernels.
- Assembler-verified, decoder K_UNIMPL (kind 0):
  `bfmlalb v0.4s,v1.8h,v2.8h` 0x2ec2fc20,
  `bfmlalt v0.4s,v1.8h,v2.8h` 0x6ec2fc20,
  by-element `bfmlalb v0.4s,v1.8h,v2.h[1]` 0x0fd2f020,
  `bfmlalt …v2.h[1]` 0x4fd2f020. Fuzz found bfmlalb/bfmlalt in
  both seeds — the only new real family.
- Working neighbours: BFDOT 0x6e42fc20, BFMMLA 0x6e42ec20,
  BFCVTN/BFCVTN2/BFCVT all decode. `src/COVERAGE.md` BF16 line is
  honest (lists BFDOT/BFMMLA/BFCVTN only); the lie is ISAR1.
- Fix: implement vector + by-element (three-same-extra / by-element
  whitelist + accumulating dest preload + oracle; semantics =
  widening BF16 pair FMLA into S lanes, exact in float). Do **not**
  zero BF16 — BFDOT/BFMMLA guests would regress.
- Tests: differential guest (bottom/top, by-element idx 0–3,
  NaN/inf/denormal BF16 inputs, FPSR), decoder unit rows,
  re-run real-binary scan + fuzz seed 20261223 expecting
  bfmlal* gone.

### 2. DC CVAP EL0 traps despite DPB=1; DC/IC EL0 ungated by UCI
- `ID_AA64ISAR1.DPB[3:0]=1` advertises FEAT_DPB (DC CVAP to PoP);
  kernel sets HWCAP_DCPOP, persistent-memory userspace issues
  `dc cvap` from EL0.
- `dc cvap,x0` 0xd50b7c20 decodes (K_MRS_MSR) but
  `dbt_sys.c handle_sys_op` EL0 whitelist is crm 10/11/14 only
  (CVAC/CVAU/CIVAC) → sysreg trap at EL0. EL1 is a no-op
  (correct: coherent host caches). `dc cvadp` 0xd50b7d20 also
  traps EL0 — correct to keep trapping, DPB=1 does not advertise
  CVADP (that is DPB=2); do not "fix" CVADP by allowing it.
- Inverse divergence in the same whitelist: EL0 DC CVAU/CVAC/
  CIVAC + IC IVAU are allowed unconditionally, architecturally
  gated by SCTLR_EL1.UCI. A guest kernel that clears UCI expects
  EL0 traps; ours never traps. Low impact (Linux sets UCI), but
  it is a silent semantic divergence, the only one in this audit.
- Fix: add crm=12 (CVAP) to EL0 set; gate the whole EL0 DC/IC
  set on SCTLR_EL1.UCI (DC ZVA already correctly DZE-gated).
- Tests: sys unit rows EL0 CVAP ok / CVADP trap / UCI=0 traps /
  UCI=1 ok; Alpine+Arch boot regression (clear_cache path).

### 3. Scalar SQDMLAL/SQDMLSL/SQDMULL trap — whitelist hole
- Assembler-verified K_UNIMPL: `sqdmlal s0,h1,h2` 0x5e629020,
  `sqdmlal d0,s1,s2` 0x5ea29020, `sqdmlsl s0,h1,h2` 0x5e62b020,
  `sqdmull s0,h1,h2` 0x5e62d020. Cause: three-different decode
  gated `!scalar` (`dbt_decode.c` ~line 986); these three are the
  only scalar three-different forms that exist (scalar SMLAL etc.
  do not assemble — verified). Vector forms decode.
- Fuzz sqdmlal/sqdmlsl/sqdmull hits are this family.
- Fix: allow scalar opc 9/11/13, U=0, size 1/2; dest preload for
  9/11; oracle scalar path; QC saturation flag.
- Tests: differential guest H→S and S→D incl. saturation/QC;
  fuzz re-run.

### 4. ID-register honesty: TGran16, LSM label, CSV/CSDB
Field decode of current constants (nibbles LSB→MSB verified by
script):
- PFR0 0x1100000000000011: EL0=EL1=1, FP=AdvSIMD=0 (implemented),
  GIC=0 (honest, GICv2 MMIO), SVE=0, DIT=0, **CSV2=1, CSV3=1**.
- MMFR0 0x0f000022: PA40, ASID16, **TGran16[23:20]=0**,
  TGran64=F, TGran4=0. TGran16=0 claims 16K granule support;
  walker is 4K-only. A 16K-config guest kernel would boot into a
  walker that cannot translate its tables. Fix: set TGran16 to
  the not-implemented encoding — verify exact value against
  ARM ARM / qemu `-cpu max` ID dump before editing (do not guess
  0xF from TGran64 analogy alone). Same check for TGran16_2/
  TGran64_2/TGran4_2 stage-2 fields (EL2 absent, likely moot).
- MMFR2 0x100: **LSM[11:8]=1** = FEAT_LSE2 (Large System
  Extensions: unaligned LSE atomics / single-copy atomicity).
  Code comment in `dbt_sys.c` says "AT S1E1RP/WP" — wrong label,
  fix comment. Substance: DBT re-emits LSE to host, so unaligned
  atomics work iff host does (A15 yes; qemu max yes) — but the
  bounds/SMC check must cover the full unaligned span crossing a
  page/cacheline, and interpreter LSE must not assume alignment.
  Tests: unaligned LDADD/CAS/SWP crossing 16B and page boundary,
  DBT vs interp vs qemu; document host dependency next to the
  existing LSE/CRC host-baseline note in COVERAGE.md.
- CSV2=1/CSV3=1 claim is defensible for a translator (no
  guest-visible speculation) and keeps the kernel off firmware
  SMC hardening — but **CSDB is dropped to NOP** in the emitter
  (K_HINT, only YIELD passes; `csdb` 0xd503229f kind 14).
  Guest kernel Spectre mitigations emitting CSDB get no barrier
  in translated code. SSBB/PSSBB correctly pass as K_BARRIER.
  Fix is trivial: emit host CSDB word for hint imm=20 instead of
  NOP_WORD. Tests: decoder/emitter unit row; no bench impact
  expected (hint density ~0 in EL0 benches).
- Clean fields, no action: ISAR0 AES2/SHA1/SHA2/CRC32/Atomic2/
  TME0/RDM/SHA3/SM3=0/SM4=0/DP/FHM all implemented-or-zero;
  ISAR1 JSCVT/FCMA/LRCPC=2/FRINTTS/I8MM implemented, APA/API/
  SB/SPECRES/DGH/XS/LS64=0; PFR1=0 (no MTE/BTI/SSBS/GCS);
  ZFR0/SMFR0/FPFR0/DFR*/AFR*/ISAR2/ISAR3/MMFR3/MMFR4/PFR2=0.
  Any future ID change must re-run the real-binary scan
  (coverage-gaps doc rule, still standing).

### 5. Interpreter FP oracle limits (DBT unaffected — host FPCR)
Ranked by guest-visible divergence; DBT re-emits to host so these
only bite interpreter guests and DBT-vs-interp differentials:
1. **FPCR.FZ (bit 24) / FZ16 (bit 19) not modelled.** Denormal
   inputs/results not flushed; FPSR.IDC never set (source admits
   "not at all"). Guest enabling flush-to-zero (audio/ML) gets
   different results under interp than DBT/hardware. Fix: flush
   in get_fp/set_fp + lane helpers, set IDC on denormal input.
2. **Half narrowing always round-to-nearest-even**, ignoring
   FPCR.RMode (`float_to_half`, documented in source). FCVT
   S/D→H and FP16 arithmetic under RMode≠RN diverge. BFCVT is
   architecturally RN-only — `float_to_bf16` is correct, do not
   touch. Fix: RMode-aware half conversion.
3. **Estimate instructions exact, not table**: FRECPE/FRSQRTE/
   URECPE/URSQRTE (+vector) compute exact reciprocal/rsqrt, not
   the ARM estimate table. Newton-refinement guests converge;
   bit-exact differentials must exclude estimate lanes (already
   documented). Fix only if a guest needs bit-exact estimates:
   implement ARM estimate tables.
4. **NaN payload host-defined**; FPCR.DN honoured. sNaN quieting
   payload may differ from A15. Accept/document.
5. **FPCR.AH (FEAT_AFP) not modelled**; ISAR2=0 so not
   advertised — honest. But AH is writable and DBT passes FPCR
   to host, so DBT/interp can diverge if guest sets it. Fix:
   mask AH (and other unadvertised FPCR bits) on MSR in both
   paths, or model it. Masking is the honest-cheap route.
   FPCR trap-enable bits are RES0 in AArch64 — no FP-trap gap.
- Tests: fp_convert guest additions per item (FZ denormal in/out
  + IDC, RMode×FCVT-H matrix, AH mask readback); keep estimate
  lanes excluded until tables land.

## Fuzz results (this audit)
300k structured words, seed 42: 257 objdump-valid-but-traps
(was 369 pre-build-10; fccmp/tbl families gone). Seed 20261223:
252. Classification of top hits: SVE space (mov/cmp*/fcmla/fcadd/
ld1*/st1* z-reg forms, 0x04–0x07 top byte), SME (smopa, str za),
MTE (stgp/subg), reserved forms objdump accepts (ldxrb/stxr
Rs≠31, fmlsl2/fmlal 2S-reserved, fabd vector), BC.cond FEAT_HBC
(bc.ne/bc.ls — not advertised, correct trap), and the real gaps
ranked above (bfmlalb/t, scalar sqdmlal family). No other
base-ARMv8 family surfaced in either seed.

## Real-binary scan (this audit)
| binary | insns | traps | remaining |
|---|---|---|---|
| busybox | 176817 | 0 | — |
| ld-musl | 92074 | 0 | — |
| systemd | 22573 | 0 | — |
| libsystemd | 412600 | 0 | — |
| bash | 190226 | 0 | — |
| ld-linux | 30153 | 4 | GCS (PFR1=0, safe) |
| libc.so.6 | 293454 | 94 | MTE/GCS/SME/SVE + udf padding |
| libcrypto | 779821 | 2088 | SM4/SM3/SVE behind zero hwcap |

Static presence ≠ execution; all remaining sites are ifunc
variants behind honestly-zero ID fields.

## Suggested order
1 (BFMLAL, hwcap lie, ML guests) → 2 (CVAP+UCI, small) →
3 (scalar SQDMLAL, small) → 4 (TGran16 verify+fix, CSDB emit,
LSM comment+tests) → 5.1/5.2/5.5 (interp FP) → 5.3 only on
guest demand. Each with its differential/unit tests above and a
fuzz+scan re-run; full gate incl. app_sequence before any IPA.
