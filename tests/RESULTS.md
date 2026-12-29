# LazyDBT correctness harness — results

Run: 2026-12-22, x86_64 dev VM, clang 23.1.8, qemu-aarch64-static
8.2.2. Command: `tests/run_tests.sh` (builds guests, generates random
vectors, host interpreter suites, then aarch64 harness under qemu with
translator core linked).

## Suite results (actual run output)

| Suite | Leg | Result |
|---|---|---|
| unit | interpreter precision unit tests (host) | **20/20 pass** |
| guests | 31 guests via standalone interpreter (host x86_64) | **31/31 pass** |
| random | randomized ALU differential, interp vs Python model, seed 0x1A2B3C4D | **24000/24000 pass** |
| native | 25 native-ok guests executed directly under qemu | **25/25 pass** |
| dbt | 31 guests via DBT, full final state vs interpreter | **31/31 pass** |
| adapter | 31 guests via `dbt_interp_run` adapter | **31/31 pass** (dbt suite total 62/62 checks) |
| fuzz | random ALU sequences, interp vs DBT full state | **1000/1000 sequences × 200 insns match** |

Full-state comparison (dbt/fuzz legs): x0–x30, SP, PC, NZCV, FPCR,
FPSR, v0–v31, trap kind, and full 16 MiB guest memory memcmp.

## Guests

21 hand-written asm: int_dp, branches, memory, exclusives, fp_scalar,
simd, smc, trap_svc, trap_brk, trap_unimpl, trap_system,
trap_memfault, trap_memfault_st, plus Phase-3 differential guests
neon_diff (three-different/by-element/across-lanes), fp_convert
(FRINT/FCVT all modes, FP16 scalar, vector converts), struct_ldst
(structure multi/single-lane/replicate), atomics2 (LSE/CAS/CASP/
LDAPR/exclusives), crypto (AES FIPS-197, SHA1/256/512/3),
fp16_dot (FP16 SIMD, dot-product, FCMA, RDM, BF16/I8MM,
FMLAL/FMLSL), misc_rcpc (FJCVTZS, BFCVT, LDAPUR/STLUR,
LDLAR/STLLR, DC ZVA, MRS constants, FRINT32/64), scalar_simd
(scalar saturating/FP completion). Core bugs B1-B7 found by the
audit guests are fixed (2026-12-22); excluded forms re-added,
NOTE workarounds removed. See COVERAGE_AUDIT.md Phase 3
completion section for root causes and new coverage (~89% of
72 EL0 families, ~98% excluding SVE/SME/MTE/PAuth/BTI/MOPS/newer). 10 C guests (-O2 -nostdlib): fib
(1.80M insns), sieve (5.00M), memcpy_test (6.16M), matmul (132K),
sort (8.68M), crc (2.60M), fp_test (29K), simd_test (3.1K),
atomics_lse (30K), atomics_base (70K). C checksums were pinned from
the **native qemu leg** (ground truth), then matched by interpreter.
Guest ABI: see GUEST_ABI.md.

SMC guest executes a NOP slot first (so DBT translates it), patches it
to `mov x0,#0x5a`, barriers, re-executes — passes on interp, native,
and DBT (invalidation works).

Core unit/smoke (`make test` in src/, Phase 3 run): **553 unit
tests pass**, **32/32 qemu smoke pass**. Bench metrics
(`bench/metrics.py`): **8/8 checksums OK**. IPA rebuilt
2026-12-22: DBTBench.ipa 136720 bytes, sha256
80a1ea8d2da54149d11828ba137c9f737a4e6985a60f5004309909a5b7c360c0,
bundle-sign verify OK, LC_BUILD_VERSION minos 17.0 sdk 27.1.

## Core gaps found by this harness — fixed 2026-12-22

1. `memory` check 8 (literal loads): root cause was the LDRSW-literal
   emitter using size=11/opc=10 in the unsigned-immediate encoding,
   which is **PRFM** (prefetch, no destination write), not LDRSW
   (size=10/opc=10). Destination kept its previous value, so the
   `ldrsw x0, lit3` compare failed. Fixed size selection in
   `emit_ldst_literal`; regression unit test asserts the emitted host
   word is `ldrsw x23,[x14]` (0xb98001d7) and not PRFM.
2. `exclusives`: CASP implemented in core (decoder `K_CASP` +
   emitter). All forms CASP/CASPA/CASPL/CASPAL, W and X pairs; odd
   Rs/Rt encodings trap precisely. Operands are snapshotted to the
   even scratch pairs x8/x9 + x10/x11 because pinned guest x0–x5 in
   host x23–x28 would give odd Rs/Rt encodings; snapshot also gives
   interpreter-exact overlap semantics. Bounds checked before the
   host CASP, Rs pair committed only after: a faulting CASP writes
   neither memory nor the Rs pair. SMC span checked after.
3. `simd`/`fp_test`: FMOV vector immediate (modified-imm cmode=1111,
   2S/4S/2D) implemented via same-word re-emission; the reserved
   Q=0 D-lane form traps. Dest preload now only for ORR/BIC imm.
4. Adapter: core now exposes
   `const dbt_config *dbt_get_config(dbt_ctx *ctx)` (declared in
   dbt.h, addition only; returns the core's config copy, owned by
   ctx). Adapter leg 23/23.
5. Unmasked by (3): `simd` then trapped at LD2 (offset 0x31c) and
   would have trapped at single-lane LD1/ST1. AdvSIMD structure
   load/store is now complete in core: multi LD1–LD4/ST1–ST4 and
   single-structure lane LD1–LD4/ST1–ST4 + replicate LD1R–LD4R,
   post-index imm/reg, lane-load dest preload, replicate
   post-imm = count × element size. Reserved forms trap (LD2/3/4
   1D, replicate store/S=1, bad lane S/size).
6. Unmasked by (5): `simd` final FPSR differed — DBT/native
   0x08000010 vs interpreter 0x10. Bit 27 is FPSR.QC, set by
   saturating SQXTN/UQADD; the interpreter did not model QC.
   Interpreter saturating helpers/inline sites now set QC on clamp
   (verified against native qemu probe). This was an oracle bug,
   not a core bug.

## Bugs found by differential/native testing and fixed in interpreter

- FMAX/FMIN propagate NaN; FMAXNM/FMINNM are maximumNumber (was
  swapped to host fmax semantics for both).
- FMADD family signs: FMADD ab+c, FMSUB −ab+c, FNMADD −ab−c,
  FNMSUB ab−c (product sign = o0^o1, addend sign = o1). Verified by
  native probe under qemu.
- EXTR must mask operands to operand width before shifting.
- Sign-extension helper must mask input to width first (extended-reg
  ADD/SUB).
- EXT dispatch (bit21=0,bit10=0 vector permute), scalar DUP-element
  (`mov s0,v1.s[2]`), FCVTZS vector opcode 0x1B.
- FPSR.QC (bit 27) now set when a saturating AdvSIMD op clamps
  (SQXTN/UQADD in simd guest; helpers + inline saturating sites).

## Interpreter coverage summary

Integer DP imm/reg (shifted+extended), move-wide, bitfield/extract,
multiply/divide, CRC32, cond select/compare, branches (direct/indirect/
cond/cbz/tbz), loads/stores (unsigned-imm, unscaled, pre/post,
register-offset, literal, pairs incl. LDPSW/NT, sign-extending,
exclusives, LDAR/STLR, LSE atomics, CAS/CASP), AdvSIMD structure
LD/ST (multi, single-lane, replicate), FP scalar (arith, FMA, compare,
converts incl. fixed-point and half, FRINT, FCSEL), common AdvSIMD
(three-same/different, two-misc, shift-imm, modified-imm, permute,
DUP/INS/UMOV/SMOV, by-element, across-lanes). Precise traps
(kind+PC+insn), bounds-checked memory with precise fault address,
writeback only on success, exact NZCV.

Known oracle limits (documented in dbt_interp.c): FP estimate
instructions (FRECPE/FRSQRTE/URECPE/URSQRTE) compute exact
reciprocal/rsqrt, not the ARM estimate table — do not bit-compare
those lanes vs DBT/native. NaN payload propagation follows host;
FPCR.DN/FZ/FZ16/RMode (incl. half narrowing) honored, FPSR.IDC
modelled; unmodelled FPCR bits (AH/NEP/FIZ, AHP, EBF, trap enables)
masked on the interpreter MSR/MRS path only — DBT (host pass-through)
and system-mode paths do not mask yet. Unaligned
accesses permitted; SP alignment not checked; single-threaded
exclusive monitor. Structure oracle divergences fixed 2026-12-22 (see COVERAGE_AUDIT.md
oracle list). Core note: host
atomics/exclusives/CASP alignment-fault on unaligned guest
addresses (architectural), where the interpreter permits them.

## Reproduce

```sh
cd tests && ./run_tests.sh            # all suites
./run_tests.sh unit guests random     # host-only
./run_tests.sh native dbt fuzz        # qemu legs
RANDOM_COUNT=100000 ./run_tests.sh random
```
