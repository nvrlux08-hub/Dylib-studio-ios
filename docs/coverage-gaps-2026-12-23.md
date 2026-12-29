# Coverage gap audit refresh — 2026-12-23

Method: (1) static scan of the real Arch guest binaries through the
real decoder (`tests/coverage_scan.py`, helper built from
`src/dbt_decode.c`); (2) structured decoder fuzz vs objdump validity
(`tests/coverage_fuzz.py`, 300k words seed 42); (3) qemu-aarch64-static
semantic probes for every claimed gap; (4) ID-register hwcap audit
(`src/dbt_sys.h`). No `src/` translator edits in this lane — fixes are
for the scalar lane. Differential guests: `tests/asm/gap_*.s`
(expected UNIMPL markers; flip to SVC + result checks when fixed).

## Headline

The Phase 3 audit's remaining-trap list (SM3/SM4, SVE/SME, MTE, MOPS,
PAuth/BTI) is **not** what real code hits first. Four **base ARMv8**
families trap today and appear in busybox/musl/glibc/libsystemd —
whitelist holes, not extension gaps. Separately, the advertised ID
registers claim **TME and SM4**, which trap: a hwcap lie that can
SIGILL hwcap-gated code (OpenSSL SM4) even though SM3 is honestly 0.

## Ranked gaps (likelihood real code hits them)

### 1. TBL/TBX (AdvSIMD table lookup) — UNIMPL, base ARMv8
- Sites: libcrypto 1038 + tbx 3, libc 2, libsystemd 1, ld-linux 1,
  libssl 1. NEON shuffle staple (crypto, string, codec code).
- Verified: `tbl v0.16b,{v4.16b-v5.16b},v1.16b` (0x4e012080) assembles
  at `-march=armv8-a`, executes correctly under qemu.
- Fix shape: 1–4 table regs (v16–v19 pattern exists for structure
  ops), Q=0/Q=1, TBX preloads dest. Interpreter oracle already
  implements it (guest runs to SVC under interp, traps under DBT —
  harness-proven). Guest: `gap_tbl` (0x2101, manifest-commented
  until fixed because harness state-compares interp vs DBT).

### 2. FCCMP/FCCMPE (FP conditional compare) — UNIMPL, base ARMv8
- Sites: musl ld.so 2, libc 1. Compilers emit for `a<b && c<d`
  FP chains / fmin-fmax idioms. COVERAGE.md "FCMP implemented"
  overclaims by omission.
- Verified: `fccmp d1,d2,#0,eq` (0x1e620420) armv8-a + qemu
  (cond false → NZCV=imm). Fuzz: fccmp/fccmpe were the top two
  objdump-valid-but-traps mnemonics (35/36 of 369).
- Fix shape: S/D/H, nzcv_use + nzcv_def, signalling form raises IOC
  on NaN when cond true. Guest: `gap_fccmp` (0x2102).

### 3. Scalar FCVTZS/FCVTZU (FP→int-in-FP-reg) — UNIMPL, base ARMv8
- Sites: **busybox 8** (7× fcvtzs d,d + 1× fcvtzu), musl 1,
  libsystemd 2, libc 1, libcrypto 4. Prime suspect for the busybox
  `dmesg` "Illegal instruction" in initramfs (timestamp float
  formatting path) and a candidate family for the systemd SIGILL —
  systemd binary itself has 0 trapping sites, libsystemd has this +
  tbl. Not proven as the SIGILL cause; `--trace-undef` still needed.
- Verified: `fcvtzs d0,d1` (0x5ee1b820), d1=3.75 → integer 3 in d0
  bits under qemu; assembles at armv8-a. Vector forms implemented;
  scalar two-misc whitelist misses these (check FCVTNS/NU/PS/PU/MS/MU
  scalar siblings too).
- Interpreter implements it (harness-proven, same as tbl).
  Guest: `gap_fcvtz` (0x2103, manifest-commented until fixed).

### 4. MVNI MSL modified-immediate — UNIMPL, base ARMv8, decoder bug
- Sites: musl 3, libc 2 (`mvni v3.2s,#0xf,msl #8` 0x2f00c5e3).
- Root cause: `dbt_decode.c` traps `(cmode==0xC||0xD) && op`;
  MVNI+MSL is valid (qemu: byte1=0xf0). The Phase 3 oracle fix #9
  ("MVNI MSL reserved traps") was wrong — interpreter likely traps
  it too; check both.
- Guest: `gap_mvni` (0x2104).

### 5. Hwcap lies: TME + SM4 advertised, both trap
- `DBT_ID_ISAR0`: TME field [27:24]=1, SM4 field [47:44]=1
  (SM3 [43:40]=0, honest). Kernel will set HWCAP_TME / HWCAP_SM4.
- libcrypto has 369 sm4e + 16 sm4ekey sites behind hwcap checks —
  with SM4 advertised, OpenSSL may select them → SIGILL. No tstart
  sites found in scanned libc, so TME risk is lower but the lie is
  the same shape.
- Fix options: zero both fields (honest, one-line, sys lane) or
  implement SM4 re-emit + oracle. A15 has no SM4/TME either, so
  re-emit would fault on device — zeroing is correct.

### 6. Behind-hwcap traps, honestly not advertised (safe today)
- libc MTE (irg/gmi/stg/st2g/stz2g ~54 sites), GCS
  (gcspr_el0/gcsss2/gcspopm, also ld-linux), SME (str za, smstop),
  SVE (cntd/addsvl), libcrypto SVE/SM3 (~1800 sites), RNDR mrs ×4.
  ID regs: PFR1=0 (no MTE/BTI/SSBS), ZFR0/SMFR0=0, ISAR0 RNDR=0,
  SM3=0 — glibc/OpenSSL ifunc selection should never pick these.
  Keep it that way: any ID-reg change must re-run this scan.
- `udf #0` sites are intentional trap padding, not gaps.
- UMULH x2 in libcrypto is a false positive (Ra!=31 reserved;
  objdump prints umulh anyway). Decoder correctly traps.

## Fuzz notes
300k structured words: 369 objdump-valid but decoder-traps, dominated
by fccmp/fccmpe (71) and tbl/tbx (40); the rest is mostly SVE/SME/MTE
space (correct traps) plus objdump-accepts-reserved noise (FABD
vector, FMLSL2 2S, LDXRB Rs!=31 — all correctly trapped). No other
base-ARMv8 family surfaced. Fuzz validity is objdump-grade, not
assembler-grade; real-binary scan is the ranking evidence.

## Static scan table (trapping sites / total insns)
| binary | insns | traps | real gaps |
|---|---|---|---|
| busybox | 176817 | 8 | fcvtzs d,d ×7, fcvtzu ×1 |
| ld-musl | 92074 | 6 | mvni-msl ×3, fccmp ×2, fcvtzs ×1 |
| systemd | 22573 | 0 | — |
| libc.so.6 | 293454 | 100 | tbl ×2, mvni ×2, fccmp, fcvtzs; rest MTE/GCS/SME/SVE behind hwcap |
| libsystemd | 412600 | 3 | fcvtzu, fcvtzs, tbl |
| libcrypto | 779821 | 3117 | tbl ×1038, sm4 ×385 (advertised!), sm3/sve behind hwcap |
| bash | 190226 | 0 | — |
| ld-linux | 30153 | 5 | tbl ×1; GCS behind hwcap |
| libssl | 181864 | 1 | tbl ×1 |

Static presence ≠ execution: ifunc variants behind honest hwcap
checks never run. TBL/FCCMP/FCVTZ/MVNI are unconditional base-ISA
code — they run whenever the containing function does.
