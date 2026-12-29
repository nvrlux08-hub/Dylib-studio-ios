# LazyDBT instruction coverage

Generated from the decoder table in dbt_decode.c by
`make coverage`. Everything not listed as implemented
traps precisely (DBT_TRAP_UNIMPLEMENTED / DBT_TRAP_SYSTEM)
with guest pc + raw encoding; nothing is silently
misexecuted and no reserved encoding is emitted to the host.

| Family | Status | Notes |
|---|---|---|
| ADR/ADRP | implemented | materialised as movz/movk of guest VA |
| ADD/SUB immediate (incl. SP, CMP/CMN) | implemented | same-word, renamed |
| Logical immediate (AND/ORR/EOR/ANDS/TST) | implemented | bitmask validity checked; invalid traps |
| Move wide MOVZ/MOVN/MOVK | implemented |  |
| Bitfield SBFM/UBFM/BFM + aliases (SBFX/UBFX/BFI/SXT*/UXT*/LSL/LSR/ASR imm) | implemented | BFM preloads dest |
| EXTR/ROR immediate | implemented |  |
| B/BL direct | implemented | chainable exit stub; BL writes guest x30 |
| B.cond | implemented | host NZCV consumed directly; cond 14/15 unconditional |
| CBZ/CBNZ, TBZ/TBNZ | implemented | both exits chain independently |
| BR/BLR/RET | implemented | inline indirect cache (4096-entry direct-mapped PC->host, flag-free check); miss exits to dispatcher which refills |
| SVC/BRK/HLT | implemented | precise trap, pc at instruction |
| HVC/SMC/DCPS/ERET/DRPS/PAC branches | partial | EL0: DBT_TRAP_SYSTEM precise; system mode: HVC=PSCI, SMC=embedder trap, ERET implemented |
| Hints (NOP/YIELD/WFE/WFI/SEV/PACIASP/BTI/...) | partial | NOP/YIELD pass; system mode WFI traps to embedder, WFE may trap EC 0x01; PAC/BTI hints NOP (never emitted on host regs) |
| Barriers DMB/DSB/ISB/CLREX | implemented | host pass-through |
| MRS/MSR NZCV/FPCR/FPSR/TPIDR_EL0/TPIDRRO_EL0(read) | implemented | TPIDR kept in runtime slot |
| MRS CTR_EL0/DCZID_EL0/CNTFRQ_EL0 (emulated constants) | implemented | CTR A15 value, DCZID 64B blocks, CNTFRQ 24MHz; deterministic, oracle-exact |
| DC ZVA | implemented | zeroes 64B block, whole block bounds-checked, SMC span check |
| Other MRS/MSR/SYS (DC/IC/AT/TLBI, CNTVCT_EL0, RNDR) | partial | EL0: DBT_TRAP_SYSTEM precise; system mode: EL1 sysregs/TLBI/AT/DC-ZVA/CNTVCT in dbt_sys.c, hot slot sysregs (SP_EL0/SPSel/DAIF/TPIDR/ELR/SPSR/ESR/FAR/VBAR/TTBR/CONTEXTIDR + SCTLR/TCR/MAIR/CPACR/CNTKCTL/MPIDR reads) inlined in translated code; RNDR not advertised |
| Load/store single: unsigned imm, unscaled, pre/post-index, register offset (UXTW/LSL/SXTW/SXTX) | implemented | byte/half/word/double, sign-extending, LDTR/STTR as plain, PRFM/PRFUM as NOP |
| Load/store pair GP (incl. LDPSW, LDNP/STNP) + FP S/D/Q | implemented | all modes incl. writeback |
| Literal loads GP/FP (+PRFM literal NOP) | implemented | bounds resolved at translate time |
| FP scalar loads/stores B/H/S/D/Q | implemented | upper bits zeroed via q store to state |
| Exclusive LDXR/STXR/LDAXR/STLXR + byte/half, pair LDXP/STXP/LDAXP/STLXP | implemented | host monitor on translated address; spurious STXR failure is architecturally allowed |
| LDAR/STLR + LDLAR/STLLR (+byte/half/word) | implemented | host pass-through |
| LDAPUR/STLUR + sign-extending LDAPURS (RCPC, unscaled imm9) | implemented | host pass-through at bounds-checked address |
| LSE LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN + ST* forms, SWP, all sizes/acquire-release | implemented | host pass-through on translated address |
| CAS/CASA/CASL/CASAL + byte/half, CASP/CASPA/CASPL/CASPAL (W/X pairs) | implemented | CASP operands snapshotted to even scratch pairs x8/x9 + x10/x11 (pinned x23-x28 shift pair parity); bounds-checked, precise fault (no pair/Rs write), SMC checked |
| LDAPR (+byte/half/word) | implemented | host pass-through |
| AdvSIMD multi-structure LD1/LD2/LD3/LD4 + ST1/ST2/ST3/ST4, post-index imm/reg | implemented | 1-4 regs via host v16-v19; Q=0 D-element LD2/3/4 (1D) is reserved and traps |
| AdvSIMD single-structure lane LD1-LD4/ST1-ST4 + replicate LD1R-LD4R, post-index imm/reg | implemented | lane loads preload dest regs (other lanes preserved); replicate bounds-checks one element, post-imm = count x element size |
| DP register logical shifted (AND/ORR/EOR/ANDS/BIC/ORN/EON/BICS) | implemented |  |
| DP register add/sub shifted + extended (incl. SP base) | implemented |  |
| ADC/SBC/ADCS/SBCS/NGC | implemented | host NZCV carry chain |
| CCMP/CCMN reg+imm | implemented |  |
| CSEL/CSINC/CSINV/CSNEG | implemented |  |
| RBIT/REV16/REV32/REV/CLZ/CLS | implemented |  |
| UDIV/SDIV, LSLV/LSRV/ASRV/RORV, CRC32B/H/W/X + CRC32C* | implemented | host div-by-zero semantics identical |
| MADD/MSUB/MUL/MNEG, SMADDL/SMSUBL/SMULL/SMNEGL, UMADDL/UMSUBL/UMULL, SMULH/UMULH | implemented |  |
| FP scalar FMOV/FABS/FNEG/FSQRT/FCVT(S/D/H)/FRINT*/BFCVT/FRINT32Z/X/FRINT64Z/X | implemented | host FPCR is guest FPCR |
| FJCVTZS (JS ToInt32) | implemented | modulo 2^32, NaN/inf -> 0, IOC/IXC modelled in oracle |
| FP scalar FADD/FSUB/FMUL/FDIV/FMAX/FMIN/FMAXNM/FMINNM/FNMUL | implemented |  |
| FP FMADD/FMSUB/FNMADD/FNMSUB (S/D/H) | implemented |  |
| FCMP/FCMPE reg+zero, FCCMP/FCCMPE (S/D/H), FMOV imm, FCSEL | implemented | FCMP/FCCMP define host NZCV; FCCMP uses+defines NZCV, signalling form IOC on NaN when cond holds |
| FP<->int convert FCVTN/P/M/Z/A S/U (GP dest + scalar/vector FP-reg dest S/D/H), SCVTF/UCVTF, fixed-point forms | implemented | scalar FCVTA* size>=2 reserved and traps |
| FMOV GP<->FP (W/S, X/D, W/H, X<->v.d[1]) | implemented |  |
| SIMD modified immediate MOVI/MVNI (incl. MSL cmode=1100/1101)/ORR/BIC imm, FMOV vector imm (cmode=1111, 2S/4S/2D) | implemented | ORR/BIC preload dest; Q=0 D-lane FMOV form is reserved and traps |
| SIMD three-same integer (add/sub/logic/compare/min/max/mul/mla/mls/halving/saturating/shift-by-reg/pairwise) | implemented | whitelist by U/opcode/size |
| SIMD three-same FP S/D/H (fadd/fsub/fmul/fdiv/fmax/fmin/fmla/fmls/fcmeq/fcmgt/fcmge/facge/facgt/fmaxnm/fminnm/fmulx/frecps/frsqrts/faddp/fmaxp/fminp/fabd) | implemented | FP16 three-same-extra space included |
| SIMD two-reg misc (rev/cls/clz/cnt/mvn/rbit/abs/neg/cm*#0/addlp/fcvt/frint/fsqrt/fabs/fneg/scvtf/fcvtz/fcm*#0/frecpe/frsqrte, S/D/H) | implemented | whitelist incl. FP16 two-misc |
| SIMD shift-by-imm (shl/sshr/ushr/srshr/urshr/ssra/usra/srsra/ursra/sri/sli/sqshl/uqshl/sqshlu) + narrowing (xtn/sqxtn/uqxtn/sqxtun/shrn/rshrn/sqshrn/uqshrn/sqrshrn/uqrshrn/sqshrun/sqrshrun) + shll + FP fixed-point convert | implemented | narrowing-2 preloads dest |
| SIMD across lanes ADDV/SMAXV/SMINV/UMAXV/UMINV/SADDLV/UADDLV/FMAXV/FMINV/FMAXNMV/FMINNMV (S+H) + scalar ADDP/FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP | implemented | reserved size/Q/opc11 forms trap precisely |
| SIMD copy DUP (GP/elem), INS (GP/elem), UMOV, SMOV | implemented |  |
| SIMD EXT, ZIP1/2, UZP1/2, TRN1/2, TBL/TBX (1-4 table regs, Q=0/Q=1) | implemented | TBX preloads dest; table regs wrap mod 32; size!=0 TBL form is reserved and traps |
| SIMD three-different long/narrow (saddl/uaddl/ssubl/usubl/addw/subw/smlal/umlal/smlsl/umlsl/smull/umull/abdl/abal/addhn/subhn/pmull/sqdmlal/sqdmlsl/sqdmull + scalar sqdmlal/sqdmlsl/sqdmull H->S/S->D) | implemented | accumulating forms preload dest |
| SIMD by-element (mla/mls/mul/fmla/fmls/fmul/fmulx/smlal/smlsl/mull/sqdmlal/sqdmlsl/sqdmull/sqdmulh/sqrdmulh/bfmlalb/bfmlalt, B/H/S/D elements + scalar widening) | implemented | 4-bit Rm forms via host v7, M index bit preserved |
| SIMD scalar three-same/two-misc/shift-imm/narrowing (B/H/S/D saturating, S/D/H FP) | implemented | assembler-verified whitelist; reserved forms trap |
| Crypto AES (AESE/AESD/AESMC/AESIMC), SHA1, SHA256, SHA512, SHA3 (EOR3/BCAX/XAR/RAX1) | implemented | exact-mask decode before generic SIMD; SM3/SM4 trap |
| Dot-product SDOT/UDOT/USDOT/SUDOT, I8MM SMMLA/UMMLA/USMMLA, BF16 BFDOT/BFMMLA/BFMLALB/BFMLALT/BFCVTN, FCMA FCMLA/FCADD, RDM SQRDMLAH/SQRDMLSH, FMLAL/FMLSL(+2) | implemented | vector + by-element + scalar where allocated |
| SM3/SM4, LSE128, SVE/SME, MTE, MOPS, pointer-auth, BTI enforcement | traps | DBT_TRAP_UNIMPLEMENTED precise; never emitted to host; PAC/BTI hints NOP |
| Everything else | traps | DBT_TRAP_UNIMPLEMENTED with precise pc + raw encoding |

## Runtime notes

- Host baseline: ARMv8.2 + LSE + CRC32 (iPhone, qemu max).
  Guest LSE/CRC32/LDAPR encodings are re-emitted to the host;
  a host without those extensions would fault on them.
- Trap pc is the faulting instruction (SVC/BRK/HLT included);
  the embedder advances pc if it handles the trap.
- stats.chain_hits is not counted in v1 (counting would tax
  the chained fast path); chain_patches is exact.
- Stores pay a 4-insn SMC span check; loads pay bounds check
  only. wrap_mask_memory removes the bounds check (faults
  wrap instead of trapping; opt-in, power-of-two size only).
- Budget counts direct back-edges and every indirect branch
  in translated code (termination bound, precise pc).
- Indirect branches check a 4096-entry direct-mapped inline
  PC->host cache (tag=pc|1, flag-free); dispatcher refills on
  miss, SMC invalidation clears the entry, flush clears all.
  stats.indirect_exits counts cache misses only.
