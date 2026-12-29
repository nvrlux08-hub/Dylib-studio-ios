/* LazyDBT instruction classification.
 *
 * The decoder's job is twofold: recognise every encoding the emitter can
 * translate by same-word re-emission with renamed registers, and make
 * sure everything else traps precisely. Reserved variants of supported
 * families (bad shift amounts, invalid logical immediates, unallocated
 * opcode/size combinations) classify as K_UNIMPL so a reserved encoding
 * is never emitted to the host, where it would fault imprecisely.
 *
 * Encoding facts were verified against clang's AArch64 assembler +
 * llvm-objdump probes (see unit-test vectors in dbt_unit_test.c).
 */
#include "dbt_internal.h"

#define F(insn, hi, lo) (((insn) >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))
#define BIT(insn, b) (((insn) >> (b)) & 1u)

static int64_t sext(uint64_t v, int bits) {
    return (int64_t)(v << (64 - bits)) >> (64 - bits);
}

static void set(dbt_decoded *d, dbt_kind k) { d->kind = k; }
static void unimpl(dbt_decoded *d) {
    d->kind = K_UNIMPL; d->trap_kind = DBT_TRAP_UNIMPLEMENTED; d->terminal = true;
}
static void trap_system(dbt_decoded *d) {
    d->kind = K_SYSTEM; d->trap_kind = DBT_TRAP_SYSTEM; d->terminal = true;
}

/* Logical-immediate validity (DecodeBitMasks constraints). */
static bool logical_imm_ok(uint32_t insn) {
    int sf = BIT(insn, 31), n = BIT(insn, 22);
    int immr = F(insn, 21, 16), imms = F(insn, 15, 10);
    if (!sf && n) return false;
    /* len = position of highest set bit in (n : ~imms) */
    int v = (n << 6) | (~imms & 0x3f);
    int len = 0;
    for (int i = 6; i >= 0; i--) if (v & (1 << i)) { len = i; break; }
    if (len < 1) return false;
    int levels = (1 << len) - 1;
    if ((imms & levels) == levels) return false;
    (void)immr;
    return true;
}

/* SIMD three-same whitelist: (U, opcode[15:11], size[23:22]).
 * Integer ops opcode 0..23, FP ops 24..31 (size[0]=precision S/D,
 * size[1]=variant). FP16 forms have bit21=0 and never reach here. */
static bool simd_3same_ok(int u, int opc, int size, bool scalar) {
    if (scalar) {
        /* Scalar three-same (Phase 3 completion, assembler-verified):
         * SQADD/UQADD, SQSUB/UQSUB, SQSHL/UQSHL, SQRSHL/UQRSHL
         * B/H/S/D; compares/shifts/add/sub D only; SQDMULH/
         * SQRDMULH H/S; FP S/D fmulx/fcm/fac/fabd/frecps/frsqrts. */
        switch (opc) {
        case 1: case 5: case 9: case 11:
            return true;
        case 6: case 7: case 8: case 10: case 16: case 17:
            return size == 3;
        case 22: /* sqdmulh/sqrdmulh */
            return size == 1 || size == 2;
        case 26: /* fabd (U=1, size2=S,3=D) */
            return u && size >= 2;
        case 27: case 28: case 29: /* fmulx, fcm*, fac* */
            return size <= 3 && (u || opc != 29);
        case 31: /* frecps/frsqrts (U=0) */
            return !u;
        default: return false;
        }
    }
    switch (opc) {
    case 0: case 2: case 4: case 12: case 13: case 14: case 15:
    case 18: case 20: case 21: /* halving/min/max/abd/mla/pairwise minmax */
        return size <= 2;
    case 1: case 5: case 6: case 7: case 8: case 9: case 10: case 11:
    case 16: case 17: case 23: /* saturating add/sub, compares, shifts,
                                  add/sub, cmtst/cmeq, addp */
        return true;
    case 3:  /* logic: size selects AND/BIC/ORR/ORN or EOR/BSL/BIT/BIF */
        return true;
    case 19: /* MUL (U=0, size<=2) / PMUL (U=1, size=0) */
        return u ? size == 0 : size <= 2;
    case 22: /* SQDMULH (U=0) / SQRDMULH (U=1), H/S elements */
        return size == 1 || size == 2;
    case 24: /* FMAXNM/FMINNM (U=0) / FMAXNMP/FMINNMP (U=1) */
    case 25: /* FMLA/FMLS (U=0); FMLAL2/FMLSL2 (U=1,size0/2) */
    case 26: /* FADD/FSUB (U=0) / FADDP (U=1, size[1] must be 0) */
    case 30: /* FMAX/FMIN (U=0) / FMAXP/FMINP (U=1) */
        if (opc == 25 && u) return size == 0 || size == 2;
        if (opc == 26 && u && size >= 2) return false;
        return true;
    case 27: /* FMULX (U=0) / FMUL (U=1) */
    case 28: /* FCMEQ (U=0) / FCMGE,FCMGT (U=1) */
    case 31: /* FRECPS,FRSQRTS (U=0) / FDIV (U=1, size[1]=0) */
        if (opc == 31 && u && size >= 2) return false;
        return true;
    case 29: /* FACGE/FACGT (U=1); FMLAL/FMLSL (U=0,size0/2) */
        return u ? true : (size == 0 || size == 2);
    default: return false;
    }
}

/* SIMD two-register-misc whitelist: (U, opcode[16:12], size[23:22]). */
static bool simd_2misc_ok(int u, int opc, int size, bool scalar) {
    if (scalar) {
        switch (opc) {
        case 3: /* suqadd/usqadd B/H/S/D */
        case 7: /* sqabs/sqneg B/H/S/D */
            return true;
        case 8: case 9: case 10: case 11: /* cm* #0, abs/neg (D) */
            return size == 3;
        case 15: /* fabs/fneg scalar S/D */
            return size >= 2;
        case 26: /* fcvtn/p-int scalar S/D (size all: bit23 round,
                    bit22 D) */
        case 27: /* fcvtm/z-int scalar S/D, U=sign */
            return true;
        case 28: /* fcvtas/au scalar S/D (size 0=S,1=D only;
                    size>=2 is reserved in scalar form) */
            return size <= 1;
        case 29: /* scvtf/ucvtf (size 0=S,1=D) / frecpe,frsqrte (size 2,3) */
            return true;
        default: return false;
        }
    }
    switch (opc) {
    case 0: /* REV64 (U=0, size<=2) / REV32 (U=1, size<=1) */
        return u ? size <= 1 : size <= 2;
    case 1: /* REV16 (U=0) */
        return !u && size == 0;
    case 2: /* SADDLP/UADDLP */
        return size <= 2;
    case 3: /* SUQADD/USQADD */
        return true;
    case 4: /* CLS (U=0) / CLZ (U=1) */
        return size <= 2;
    case 5: /* CNT (U=0,size0) / MVN (U=1,size0) / RBIT (U=1,size1) */
        return size == 0 || (u && size == 1);
    case 6: /* SADALP/UADALP */
        return size <= 2;
    case 7: /* SQABS (U=0) / SQNEG (U=1) */
        return true;
    case 8: /* CMGT #0 (U=0) / CMGE #0 (U=1) */
    case 9: /* CMEQ #0 (U=0) / CMLE #0 (U=1) */
    case 11: /* ABS (U=0) / NEG (U=1) */
        return true;
    case 10: /* CMLT #0 (U=0) / CMEQ #0 is 9; 10 U=1 reserved */
        return !u;
    case 12: /* FCVTN/FCVTL are 22/23; 12 = ? reserved in our table */
        return false;
    case 13: /* FCMGT #0 (U=0,size>=2) / FCMGE #0 (U=1,size>=2) */
    case 14: /* FCMEQ #0 is 13? see below */
        return false;
    case 15: /* FABS (U=0) / FNEG (U=1), size 2=S,3=D */
        return size >= 2;
    case 22: /* FCVTN/FCVTXN size1 (D->S); FCVTN size0 (S->H);
               * BFCVTN size2 (S->BF16), U=0 for size0/2 */
    case 23: /* FCVTL size1 (S->D) / size0 (H->S), U=0 */
        if (size == 1) return opc == 22 || !u;
        return !u && (size == 0 || (opc == 22 && size == 2));
    /* FP two-misc, size[0]=D, size[1]=variant, U=sign/unsigned:
     * 24 FRINTN(size[1]=0,U=0)/FRINTP(1,0)/FRINTA(0,1);
     * 25 FRINTM(0,0)/FRINTZ(1,0)/FRINTX(0,1)/FRINTI(1,1);
     * 26 FCVTN(0)/FCVTP(1) FP->int; 27 FCVTM(0)/FCVTZ(1) FP->int
     *    (B5: FCVTMU is opc27 U=1 size0 and must pass);
     * 28 FCVTAS/AU size[1]=0 (S/D lanes) /
     *    URECPE(U=0)/URSQRTE(U=1) size[1]=1;
     * 29 SCVTF/UCVTF(size[1]=0) / FRECPE/FRSQRTE(size[1]=1);
     * 30 reserved; 31 FSQRT (U=1,size[1]=1). */
    case 24:
        return !(u && size >= 2);
    case 25: case 26: case 27: case 29:
        return true;
    case 28: /* fcvtas/au (size<=1) + urecpe/ursqrte (size>=2) */
        return true;
    case 31:
        return u && size >= 2;
    default: return false;
    }
}

/* FP compare-with-zero two-misc opcodes, verified by probe:
 * fcmeq#0: U0 opc13 size2; fcmgt#0: U0 opc12 size2; fcmge#0: U1 opc12;
 * fcmle#0: U1 opc13; fcmlt#0: U0 opc14. Handled by patching the table
 * above at classify time (kept separate for clarity). */
static bool simd_2misc_fcmp0_ok(int u, int opc, int size) {
    if (size < 2) return false;
    return (opc == 12) || (opc == 13) || (opc == 14 && !u);
}

static bool simd_shiftimm_ok(int u, int opc, int bit10, int immh, int q,
                             bool scalar) {
    if (immh == 0) return false;
    int esize = immh >= 8 ? 64 : immh >= 4 ? 32 : immh >= 2 ? 16 : 8;
    if (bit10) { /* normal shifts + FP fixed-point convert */
        switch (opc) {
        case 0: case 2: case 4: case 6: /* sshr/ushr, ssra/usra,
                                            srshr/urshr, srsra/ursra */
        case 8:  /* sri (U=1); U=0 opc8 reserved */
            if (opc == 8 && !u) return false;
            break;
        case 10: /* shl (U=0) / sli (U=1) */
        case 12: /* sqshlu (U=1); U=0 opc12 = ? */
            if (opc == 12 && !u) return false;
            break;
        case 14: /* sqshl/uqshl */
            break;
        case 16: case 17: case 18: case 19:
            /* shrn/rshrn/sqshrn/sqrshrn + unsigned variants (narrowing) */
            return true;
        case 20: /* sshll/ushll long shift (sxtl/uxtl) */
            return !scalar && esize < 64;
        case 28: /* scvtf/ucvtf fixed point, H/S/D elements */
        case 31: /* fcvtzs/fcvtzu fixed point */
            return esize >= 16;
        default: return false;
        }
        if (!scalar && esize == 64 && !q) return false; /* no 1d vector form */
        if (scalar && esize != 64) return false; /* scalar shifts are D only
                                                    (S forms trap, precise) */
        return true;
    }
    /* Narrowing / long (bit10=0). */
    switch (opc) {
    case 5:  /* xtn (U=0) / sqxtun (U=1) */
    case 9:  /* sqxtn (U=0) / uqxtn (U=1) */
    case 16: /* shrn (U=0) / sqshrun (U=1) */
    case 17: /* rshrn (U=0) / sqrshrun (U=1) */
    case 18: /* sqshrn (U=0) / uqshrn (U=1) */
    case 19: /* sqrshrn (U=0) / uqrshrn (U=1) */
        return !scalar || opc == 5 || opc == 9;
    case 7:  /* shll (U=1) */
        return u && !scalar && esize < 64;
    default: return false;
    }
}

void dbt_decode(uint32_t insn, uint64_t pc, dbt_decoded *d) {
    memset(d, 0, sizeof *d);
    d->insn = insn;
    d->pc = pc;
    d->kind = K_UNIMPL;
    d->trap_kind = DBT_TRAP_UNIMPLEMENTED;

    if ((insn & 0xFFFF0000u) == 0) { unimpl(d); return; } /* UDF/reserved */

    int sf = BIT(insn, 31);
    int cls = F(insn, 28, 26);

    /* ---- Data processing, immediate (bits28:26 = 100) ---- */
    if (cls == 4) {
        if ((insn & 0x1F000000u) == 0x10000000u) { set(d, K_ADR); return; }
        switch (F(insn, 28, 23)) {
        case 0x22: /* 100010 add/sub imm */
            set(d, K_ADD_SUB_IMM);
            d->nzcv_def = BIT(insn, 29);
            return;
        case 0x24: /* 100100 logical imm */
            if (!logical_imm_ok(insn)) { unimpl(d); return; }
            set(d, K_LOGICAL_IMM);
            d->nzcv_def = F(insn, 30, 29) == 3;
            return;
        case 0x25: /* 100101 move wide */
            if (F(insn, 30, 29) == 1) { unimpl(d); return; }
            if (!sf && F(insn, 22, 21) >= 2) { unimpl(d); return; }
            set(d, K_MOVE_WIDE); return;
        case 0x26: /* 100110 bitfield */
            if (F(insn, 30, 29) == 3) { unimpl(d); return; }
            if (BIT(insn, 22) != (unsigned)sf) { unimpl(d); return; }
            if (!sf && (F(insn, 21, 16) >= 32 || F(insn, 15, 10) >= 32)) {
                unimpl(d); return;
            }
            set(d, K_BITFIELD); return;
        case 0x27: /* 100111 extract */
            if (F(insn, 30, 29) != 0 || BIT(insn, 21)) { unimpl(d); return; }
            if (BIT(insn, 22) != (unsigned)sf) { unimpl(d); return; }
            if (!sf && F(insn, 15, 10) >= 32) { unimpl(d); return; }
            set(d, K_EXTR); return;
        default: unimpl(d); return;
        }
    }

    /* ---- Branches, exceptions, system (bits28:26 = 101) ---- */
    if (cls == 5) {
        if ((insn & 0x7C000000u) == 0x14000000u) { /* B / BL */
            set(d, K_B_BL); d->terminal = true;
            d->target = pc + (uint64_t)(sext(F(insn, 25, 0), 26) * 4);
            return;
        }
        if ((insn & 0xFF000010u) == 0x54000000u) { /* B.cond */
            set(d, K_BCOND); d->terminal = true; d->nzcv_use = true;
            d->target = pc + (uint64_t)(sext(F(insn, 23, 5), 19) * 4);
            return;
        }
        if ((insn & 0x7E000000u) == 0x34000000u) { /* CBZ/CBNZ */
            set(d, K_CBZ); d->terminal = true;
            d->target = pc + (uint64_t)(sext(F(insn, 23, 5), 19) * 4);
            return;
        }
        if ((insn & 0x7E000000u) == 0x36000000u) { /* TBZ/TBNZ */
            set(d, K_TBZ); d->terminal = true;
            d->target = pc + (uint64_t)(sext(F(insn, 18, 5), 14) * 4);
            return;
        }
        if ((insn & 0xFF000000u) == 0xD4000000u) { /* exceptions */
            int opc = F(insn, 23, 21), ll = F(insn, 1, 0), op2 = F(insn, 4, 2);
            if (op2 != 0) { trap_system(d); return; }
            if (opc == 0 && ll == 1) d->trap_kind = DBT_TRAP_SVC;
            else if (opc == 1 && ll == 0) d->trap_kind = DBT_TRAP_BRK;
            else if (opc == 2 && ll == 0) d->trap_kind = DBT_TRAP_HLT;
            else { trap_system(d); return; }
            set(d, K_TRAP); d->terminal = true;
            return;
        }
        if ((insn & 0xFF000000u) == 0xD5000000u) { /* system space */
            if ((insn & 0xFFFFF01Fu) == 0xD503201Fu) { set(d, K_HINT); return; }
            if ((insn & 0xFFFFF01Fu) == 0xD503301Fu) {
                int op2 = F(insn, 7, 5);
                if (op2 == 2 || op2 == 4 || op2 == 5 || op2 == 6) {
                    set(d, K_BARRIER); return; /* clrex/dsb/dmb/isb */
                }
                trap_system(d); return;
            }
            if ((insn & 0xFFFFFFE0u) == 0xD50B7420u) { /* DC ZVA */
                set(d, K_DC_ZVA);
                d->is_mem = true; d->is_store = true;
                return;
            }
            if ((insn & 0xFFFFF0FFu) == 0xD50340DFu ||
                (insn & 0xFFFFF0FFu) == 0xD50340FFu) {
                set(d, K_MRS_MSR); /* DAIFSet/DAIFClr (sys inline) */
                return;
            }
            if ((insn & 0xFFFFFE1Fu) == 0xD500401Fu) {
                set(d, K_MRS_MSR); /* SPSel imm (sys inline) */
                return;
            }
            if (!BIT(insn, 21) && ((insn >> 19) & 3) == 1 &&
                ((insn >> 12) & 0xF) == 7 &&
                !(((insn >> 16) & 7) == 0 &&
                  (((insn >> 8) & 0xF) == 8 ||
                   ((insn >> 8) & 0xF) == 9)) && /* AT exits */
                !(((insn >> 16) & 7) == 0 &&
                  ((insn >> 8) & 0xF) == 5 &&
                  ((insn >> 5) & 7) == 0) &&     /* IC IALLU exits */
                !(((insn >> 16) & 7) == 0 &&
                  ((insn >> 8) & 0xF) == 1 &&
                  ((insn >> 5) & 7) == 0) &&     /* IC IALLUIS exits */
                !(((insn >> 16) & 7) == 3 &&
                  ((insn >> 8) & 0xF) == 5 &&
                  ((insn >> 5) & 7) == 1)) {     /* IC IVAU exits */
                set(d, K_MRS_MSR); /* DC maintenance: sys NOP inline */
                return;
            }
            switch (insn & 0xFFFFFFE0u) {
            case 0xD53B0020u: /* CTR_EL0 (emulated constant) */
            case 0xD53B00E0u: /* DCZID_EL0 (64B blocks) */
            case 0xD53BE000u: /* CNTFRQ_EL0 (24 MHz) */
            case 0xD53B4200u: case 0xD51B4200u: /* NZCV */
            case 0xD53B4400u: case 0xD51B4400u: /* FPCR */
            case 0xD53B4420u: case 0xD51B4420u: /* FPSR */
            case 0xD53BD040u: case 0xD51BD040u: /* TPIDR_EL0 */
            case 0xD53BD060u: case 0xD51BD060u: /* TPIDRRO_EL0 (w: EL1) */
            case 0xD538D080u: case 0xD518D080u: /* TPIDR_EL1 (sys only) */
            case 0xD5384240u:                   /* CurrentEL (sys only) */
            case 0xD53B4220u: case 0xD51B4220u: /* DAIF (sys only) */
            case 0xD53BE040u:                   /* CNTVCT_EL0 (sys) */
            case 0xD53BE020u:                   /* CNTPCT_EL0 (sys) */
            /* EL1 slot sysregs inlined in system mode (final push);
             * EL0 / non-system mode traps via the emitter. Writes
             * with flush side effects (SCTLR/TCR/MAIR/CPACR/
             * CNTKCTL) are read-only here and exit on write. */
            case 0xD5384100u: case 0xD5184100u: /* SP_EL0 */
            case 0xD53C4100u: case 0xD51C4100u: /* SP_EL1 */
            case 0xD5384200u: case 0xD5184200u: /* SPSel */
            case 0xD5384020u: case 0xD5184020u: /* ELR_EL1 */
            case 0xD5384000u: case 0xD5184000u: /* SPSR_EL1 */
            case 0xD5385200u: case 0xD5185200u: /* ESR_EL1 */
            case 0xD5386000u: case 0xD5186000u: /* FAR_EL1 */
            case 0xD538C000u: case 0xD518C000u: /* VBAR_EL1 */
            case 0xD5382000u: case 0xD5182000u: /* TTBR0_EL1 */
            case 0xD5382020u: case 0xD5182020u: /* TTBR1_EL1 */
            case 0xD538A300u: case 0xD518A300u: /* AMAIR_EL1 */
            case 0xD538D020u: case 0xD518D020u: /* CONTEXTIDR_EL1 */
            case 0xD5387400u: case 0xD5187400u: /* PAR_EL1 */
            case 0xD5385100u: case 0xD5185100u: /* AFSR0_EL1 */
            case 0xD5385120u: case 0xD5185120u: /* AFSR1_EL1 */
            case 0xD53A0000u: case 0xD51A0000u: /* CSSELR_EL1 */
            case 0xD5381000u:                   /* SCTLR_EL1 (read) */
            case 0xD5382040u:                   /* TCR_EL1 (read) */
            case 0xD538A200u:                   /* MAIR_EL1 (read) */
            case 0xD5381040u:                   /* CPACR_EL1 (read) */
            case 0xD538E100u:                   /* CNTKCTL_EL1 (read) */
            case 0xD53800A0u:                   /* MPIDR_EL1 (read) */
            case 0xD5380000u: case 0xD53800C0u: /* MIDR/REVIDR */
            case 0xD5380400u: case 0xD5380420u: case 0xD5380440u:
            case 0xD5380480u: case 0xD53804A0u: /* PFR/ZFR/SMFR */
            case 0xD5380500u: case 0xD5380520u: case 0xD5380540u:
            case 0xD5380580u: case 0xD53805A0u: /* DFR/AFR */
            case 0xD5380600u: case 0xD5380620u: case 0xD5380640u:
            case 0xD5380660u:                   /* ISAR0-3 */
            case 0xD5380700u: case 0xD5380720u: case 0xD5380740u:
            case 0xD5380760u: case 0xD5380780u: /* MMFR0-4 */
            case 0xD5380100u: case 0xD5380120u: case 0xD5380140u:
            case 0xD5380160u: case 0xD5380180u: case 0xD53801A0u:
            case 0xD53801C0u: case 0xD53801E0u: case 0xD53802C0u:
            case 0xD5380200u: case 0xD5380220u: case 0xD5380240u:
            case 0xD5380260u: case 0xD5380280u: case 0xD53802A0u:
            case 0xD5380300u: case 0xD5380320u: case 0xD5380340u:
            case 0xD5390020u: case 0xD5390000u: case 0xD53900E0u:
                set(d, K_MRS_MSR);
                if ((insn & 0xFFFFFFE0u) == 0xD53B4200u) d->nzcv_use = true;
                if ((insn & 0xFFFFFFE0u) == 0xD51B4200u) d->nzcv_def = true;
                return;
            default: trap_system(d); return;
            }
        }
        if ((insn & 0xFFFFFC1Fu) == 0xD61F0000u ||  /* BR */
            (insn & 0xFFFFFC1Fu) == 0xD63F0000u ||  /* BLR */
            (insn & 0xFFFFFC1Fu) == 0xD65F0000u) {  /* RET */
            set(d, K_BR_BLR_RET); d->terminal = true;
            return;
        }
        if ((insn & 0xFE000000u) == 0xD6000000u) { trap_system(d); return; }
        unimpl(d); return;
    }

    /* Main decode by op0 = bits28:25:
     *   0100/0110/1100/1110 load/store, 0101/1101 DP register,
     *   0111/1111 FP/SIMD, others reserved/SVE/SME (trap). */
    int op0 = F(insn, 28, 25);
    if (op0 == 4 || op0 == 6 || op0 == 12 || op0 == 14) {
        /* LDAPUR/STLUR (RCPC): size,011001,opc,imm9,00,Rn,Rt.
         * opc0=STLUR, 1=LDAPUR, 2=LDAPURS (sign-extending,
         * size<=2), 3 reserved. Unscaled imm9, no writeback. */
        if ((insn & 0x3F000000u) == 0x19000000u) {
            int size = F(insn, 31, 30), opc = F(insn, 23, 22);
            if (opc == 3 || (opc == 2 && size == 3) ||
                F(insn, 11, 10) != 0) {
                unimpl(d); return;
            }
            set(d, K_LDAPUR);
            d->is_mem = true; d->is_store = opc == 0;
            return;
        }
        /* Literal: opc,011,V,imm19,Rt (imm bits occupy 25:5) */
        if ((insn & 0x38000000u) == 0x18000000u) {
            int opc = F(insn, 31, 30), v = BIT(insn, 26);
            if (v && opc == 3) { unimpl(d); return; }
            set(d, K_LDST_LITERAL);
            d->is_mem = !(opc == 3 && !v); /* PRFM literal: no access */
            d->target = pc + (uint64_t)(sext(F(insn, 23, 5), 19) * 4);
            return;
        }
        /* Pair */
        if ((insn & 0x38000000u) == 0x28000000u) {
            int opc = F(insn, 31, 30), v = BIT(insn, 26), l = BIT(insn, 22);
            if (!v) {
                if (opc == 3) { unimpl(d); return; }
                if (opc == 1 && !l) { unimpl(d); return; } /* STGP/MTE */
            } else if (opc == 3) { unimpl(d); return; }
            set(d, K_LDST_PAIR);
            d->is_mem = true; d->is_store = !l;
            return;
        }
        /* Exclusive / CAS */
        if ((insn & 0x3F000000u) == 0x08000000u) {
            int size = F(insn, 31, 30), o2 = BIT(insn, 23), l = BIT(insn, 22);
            int o1 = BIT(insn, 21), rs = F(insn, 20, 16), o0 = BIT(insn, 15);
            int rt2 = F(insn, 14, 10), rt = F(insn, 4, 0);
            if (o2 && o1 && rt2 == 31) { /* CAS */
                set(d, K_CAS); d->is_mem = true; d->is_store = true;
                return;
            }
            if (!o2 && o1 && rt2 == 31 && size < 2) {
                /* CASP: size 00 = W pair, 01 = X pair (bit30 = sz);
                 * bit22 = acquire, bit15 = release. Rs/Rt name even
                 * registers of consecutive pairs; odd encodings are
                 * reserved and must trap, never reach the host. */
                if ((rs & 1) || (rt & 1)) { unimpl(d); return; }
                set(d, K_CASP); d->is_mem = true; d->is_store = true;
                return;
            }
            if (!o2 && o1) { /* pair exclusive */
                if (size < 2) { unimpl(d); return; }
                if (l && rs != 31) { unimpl(d); return; }
                set(d, K_EXCLUSIVE); d->is_mem = true; d->is_store = !l;
                return;
            }
            if (!o1 && rt2 == 31) {
                if (!o2) { /* ldxr/stxr family */
                    if (l && rs != 31) { unimpl(d); return; }
                    set(d, K_EXCLUSIVE); d->is_mem = true; d->is_store = !l;
                    return;
                }
                /* ldar/stlr (o0=1) and ldlar/stllr (o0=0, RCPC
                 * load-acquire RCpc / store-release; Phase 3) */
                if (rs == 31) {
                    set(d, K_EXCLUSIVE); d->is_mem = true; d->is_store = !l;
                    return;
                }
                unimpl(d); return;
            }
            unimpl(d); return;
        }
        /* LSE atomics + LDAPR: bits29:24=111000, bit21=1, bits11:10=00 */
        if ((insn & 0x3F200C00u) == 0x38200000u) {
            int o3 = BIT(insn, 15), opc = F(insn, 14, 12), rs = F(insn, 20, 16);
            if (!o3 || opc == 0) { /* ldadd family / swp */
                set(d, K_LSE); d->is_mem = true; d->is_store = true;
                return;
            }
            if (opc == 4 && rs == 31) { /* LDAPR */
                set(d, K_LSE); d->is_mem = true; d->is_store = false;
                return;
            }
            unimpl(d); return;
        }
        /* AdvSIMD structure load/store */
        if ((insn & 0xBF000000u) == 0x0C000000u) { /* multi-structure */
            int q = BIT(insn, 30), l = BIT(insn, 22);
            int opc = F(insn, 15, 12), size = F(insn, 11, 10);
            /* opcode: LD1/ST1 1-4 regs = 7/10/6/2, LD2/ST2 = 8,
             * LD3/ST3 = 4, LD4/ST4 = 0. Other opcodes reserved. */
            int structures = opc == 8 ? 2 : opc == 4 ? 3 : opc == 0 ? 4 : 1;
            if (opc != 7 && opc != 10 && opc != 6 && opc != 2 &&
                opc != 8 && opc != 4 && opc != 0) {
                unimpl(d); return;
            }
            /* D-element (size=3) with Q=0 is the 1D arrangement,
             * valid only for LD1/ST1; LD2/3/4 1D is reserved. */
            if (size == 3 && !q && structures > 1) { unimpl(d); return; }
            if (!BIT(insn, 23) && F(insn, 20, 16) != 0) {
                unimpl(d); return; /* Rm must be 0 without post-index */
            }
            set(d, K_SIMD_LDST_MULTI);
            d->is_mem = true; d->is_store = !l;
            return;
        }
        if ((insn & 0xBF000000u) == 0x0D000000u) { /* single-structure */
            int l = BIT(insn, 22), r = BIT(insn, 21);
            int opc3 = F(insn, 15, 13), s = BIT(insn, 12);
            int size = F(insn, 11, 10);
            (void)r; /* count = ((opc3&1)<<1)|R, +1 (emitter) */
            if (!BIT(insn, 23) && F(insn, 20, 16) != 0) {
                unimpl(d); return; /* Rm must be 0 without post-index */
            }
            if (opc3 >= 6) {
                /* LD1R/LD2R/LD3R/LD4R replicate: load only, S=0,
                 * element size = 8<<size. */
                if (!l || s) { unimpl(d); return; }
            } else if (opc3 >= 4) {
                /* S lane: size=00 (index Q:S); D lane: S=0,size=01
                 * (index Q). Other S/size combos reserved. */
                if (size > 1 || (size == 1 && s)) { unimpl(d); return; }
            } else if (opc3 >= 2) {
                /* H lane: index Q:S:size[1], size[0] must be 0. */
                if (size & 1) { unimpl(d); return; }
            }
            /* opc3 < 2: B lane, index Q:S:size, always valid. */
            set(d, K_SIMD_LDST_SINGLE);
            d->is_mem = true; d->is_store = !l;
            return;
        }
        /* Single register */
        if ((insn & 0x38000000u) == 0x38000000u) {
            int size = F(insn, 31, 30), v = BIT(insn, 26), opc = F(insn, 23, 22);
            int form = F(insn, 25, 24);
            if (form == 2 || form == 3) { unimpl(d); return; }
            if (form == 0) {
                if (BIT(insn, 21)) { /* register offset */
                    int option = F(insn, 15, 13);
                    if (F(insn, 11, 10) != 2) { unimpl(d); return; }
                    if (option != 2 && option != 3 && option != 6 &&
                        option != 7) { unimpl(d); return; }
                }
            }
            bool prfm = false;
            if (!v) {
                if (opc == 2 && size == 3) prfm = true;
                else if (opc == 3 && size >= 2) { unimpl(d); return; }
                else if (opc == 2 && size > 2) { unimpl(d); return; }
            } else {
                if (opc >= 2 && size != 0) { unimpl(d); return; }
            }
            set(d, K_LDST_SINGLE);
            d->is_mem = !prfm;
            d->is_store = (opc == 0) || (v && opc == 2);
            return;
        }
        unimpl(d); return;
    }

    /* ---- Data processing, register ---- */
    if (op0 == 5 || op0 == 13) {
        if ((insn & 0x1F000000u) == 0x0A000000u) { /* logical shifted */
            if (!sf && F(insn, 15, 10) >= 32) { unimpl(d); return; }
            set(d, K_DP_LOGICAL_SHIFT);
            d->nzcv_def = F(insn, 30, 29) == 3;
            return;
        }
        if ((insn & 0x1F200000u) == 0x0B000000u) { /* add/sub shifted */
            if (F(insn, 23, 22) == 3) { unimpl(d); return; }
            if (!sf && F(insn, 15, 10) >= 32) { unimpl(d); return; }
            set(d, K_DP_ADDSUB_SHIFT);
            d->nzcv_def = BIT(insn, 29);
            return;
        }
        if ((insn & 0x1FE00000u) == 0x0B200000u) { /* add/sub extended */
            if (F(insn, 12, 10) > 4) { unimpl(d); return; }
            set(d, K_DP_ADDSUB_EXT);
            d->nzcv_def = BIT(insn, 29);
            return;
        }
        if ((insn & 0x1FE00000u) == 0x1A000000u) { /* adc/sbc */
            set(d, K_ADC_SBC);
            d->nzcv_use = true;
            d->nzcv_def = BIT(insn, 29);
            return;
        }
        if ((insn & 0x3FE00000u) == 0x3A400000u) { /* ccmp/ccmn */
            if (BIT(insn, 10) || BIT(insn, 4)) {
                unimpl(d); return;
            }
            set(d, K_CCMP);
            d->nzcv_use = true; d->nzcv_def = true;
            return;
        }
        if ((insn & 0x3FE00000u) == 0x1A800000u) { /* csel family */
            if (F(insn, 11, 10) >= 2) { unimpl(d); return; }
            set(d, K_CSEL);
            d->nzcv_use = true;
            return;
        }
        if ((insn & 0x7FE00000u) == 0x5AC00000u) { /* DP 1-source */
            int opc = F(insn, 15, 10);
            if (F(insn, 20, 16) != 0) { unimpl(d); return; }
            if (opc > 5) { unimpl(d); return; }
            if (opc == 3 && !sf) { unimpl(d); return; } /* rev x only */
            set(d, K_DP1); return;
        }
        if ((insn & 0x7FE00000u) == 0x1AC00000u) { /* DP 2-source */
            int opc = F(insn, 15, 10);
            bool ok = opc == 2 || opc == 3 || (opc >= 8 && opc <= 11);
            if (opc >= 0x10 && opc <= 0x17) { /* crc32 */
                int xform = (opc == 0x13 || opc == 0x17);
                ok = xform ? sf : !sf;
            }
            if (!ok) { unimpl(d); return; }
            set(d, K_DP2); return;
        }
        if ((insn & 0x1F000000u) == 0x1B000000u) { /* DP 3-source */
            int op0 = F(insn, 23, 21), o0 = BIT(insn, 15), ra = F(insn, 14, 10);
            bool ok = false;
            if (op0 == 0) ok = true;                       /* madd/msub */
            else if (op0 == 1 || op0 == 5) ok = sf;        /* smaddl/umaddl */
            else if ((op0 == 2 || op0 == 6) && sf && !o0 && ra == 31)
                ok = true;                                 /* smulh/umulh */
            if (!ok) { unimpl(d); return; }
            set(d, K_DP3); return;
        }
        unimpl(d); return;
    }

    /* ---- FP / SIMD ---- */
    if (op0 != 7 && op0 != 15) { unimpl(d); return; }
    int b28_24 = F(insn, 28, 24);
    if (F(insn, 30, 29) == 0 && b28_24 >= 0x1E) {
        /* Scalar FP */
        int type = F(insn, 23, 22);
        if (b28_24 == 0x1F) { /* FP 3-source */
            if (type == 2) { unimpl(d); return; }
            set(d, K_FP3); return;
        }
        /* b28_24 == 0x1E */
        if (!BIT(insn, 21)) { /* fixed-point convert */
            int opc = F(insn, 18, 16), rmode = F(insn, 20, 19);
            if (type == 2 || opc > 3) { unimpl(d); return; }
            if (opc >= 2 && rmode != 0) { unimpl(d); return; }
            /* scale is the full 6-bit field bits[15:10] (fbits =
             * 64-scale, 1..64); every value is allocated. (B2: an
             * earlier check required bits[11:10]==0, trapping every
             * fbits%4!=0 convert.) */
            set(d, K_FP_CONVERT); return;
        }
        int b11_10 = F(insn, 11, 10);
        if (b11_10 == 2) { /* FP 2-source */
            if (type == 2 || F(insn, 15, 12) > 8) { unimpl(d); return; }
            set(d, K_FP2); return;
        }
        if (b11_10 == 1) { /* FCCMP/FCCMPE (build 10) */
            if (type == 2) { unimpl(d); return; }
            set(d, K_FP_CMP); d->nzcv_use = true; d->nzcv_def = true;
            return;
        }
        if (b11_10 == 3) { /* FCSEL */
            if (type == 2) { unimpl(d); return; }
            set(d, K_FP_CSEL); d->nzcv_use = true; return;
        }
        /* b11_10 == 0 */
        if (F(insn, 15, 12) == 2) { /* FCMP */
            int opc = F(insn, 4, 0);
            if (type == 2 || (opc != 0 && opc != 8 && opc != 16 && opc != 24)) {
                unimpl(d); return;
            }
            set(d, K_FP_CMP); d->nzcv_def = true; return;
        }
        if (BIT(insn, 12)) { /* FMOV immediate: bits12:10 = 100 */
            /* Rn field bits[9:5] is fixed 00000; nonzero is
             * reserved (found via scalar-SQDMLAL Q0 neighbour
             * 0x1e629020, which aliases this space). */
            if (type == 2 || F(insn, 9, 5) != 0) { unimpl(d); return; }
            set(d, K_FP_IMM); return;
        }
        if (F(insn, 14, 12) == 4) { /* FP 1-source: bits14:12=100 */
            int opc = F(insn, 18, 15), rmode = F(insn, 20, 19);
            if (type == 1 && rmode == 1 && opc <= 3) {
                set(d, K_FP1); return; /* FRINT32Z/X, FRINT64Z/X */
            }
            if (type == 2 || rmode != 0) { unimpl(d); return; }
            switch (opc) {
            case 0: case 1: case 2: case 3: /* fmov/fabs/fneg/fsqrt */
            case 8: case 9: case 10: case 11: case 12: case 14: case 15:
                break; /* frint* */
            case 4: if (type == 0) { unimpl(d); return; } break; /* ->S */
            case 5: if (type == 1) { unimpl(d); return; } break; /* ->D */
            case 7: if (type == 3) { unimpl(d); return; } break; /* ->H */
            case 6: if (type != 1) { unimpl(d); return; } break; /* BFCVT */
            default: unimpl(d); return;
            }
            set(d, K_FP1); return;
        }
        if (F(insn, 14, 10) == 0) { /* int<->FP convert / FMOV GP */
            int opc = F(insn, 18, 16), rmode = F(insn, 20, 19);
            if ((insn & 0xFFFFFC00u) == 0x1E7E0000u) {
                set(d, K_FP_CONVERT); return; /* FJCVTZS Wd, Dn */
            }
            if ((opc == 4 || opc == 5) && rmode != 0) {
                unimpl(d); return; /* FCVTA* */
            }
            if (type == 2) { /* fmov top half only */
                if (!sf || rmode != 1 || opc < 6) { unimpl(d); return; }
            } else if (opc >= 6) { /* fmov gp<->fp width must match */
                if (rmode != 0) { unimpl(d); return; }
                if (type == 0 && sf) { unimpl(d); return; }
                if (type == 1 && !sf) { unimpl(d); return; }
                if (type == 3 && sf) { unimpl(d); return; }
            } else if (opc >= 2 && rmode != 0) { unimpl(d); return; }
            set(d, K_FP_CONVERT); return;
        }
        unimpl(d); return;
    }

    /* SIMD. Scalar forms have bit28=1 (b28_24 = 11110/11111) with
     * bits30:29 != 00; vector forms bit28=0. */
    {
        int q = BIT(insn, 30), u = BIT(insn, 29);
        int size = F(insn, 23, 22);
        bool scalar = b28_24 >= 0x1E;
        int vclass = b28_24 & 0xF; /* 1110 / 1111 / 0110 / 0111 -> low bits */

        /* Crypto (Phase 3): exact masks, checked before the generic
         * SIMD classes -- SHA512/SHA3 forms have bit31=1 and would
         * otherwise alias scalar three-different. SM3/SM4 (not on
         * A15) deliberately do not match and trap precisely.
         * AES opc[15:12] 4=AESE 5=AESD 6=AESMC 7=AESIMC;
         * SHA1H/SHA1SU1/SHA256SU0 opc 0/1/2;
         * SHA1C/P/M/SU0, SHA256H/H2/SU1 opc 0..6;
         * SHA512H/H2/SU1/RAX1 opc[15:10] 32/33/34/35. */
        if ((insn >> 16) == 0x4E28 && F(insn, 11, 10) == 2 &&
            F(insn, 15, 12) >= 4) {
            set(d, K_SIMD_CRYPTO); return;
        }
        if ((insn >> 16) == 0x5E28 && F(insn, 11, 10) == 2 &&
            F(insn, 15, 12) <= 2) {
            set(d, K_SIMD_CRYPTO); return;
        }
        if ((insn & 0xFFE00000u) == 0x5E000000u &&
            F(insn, 11, 10) == 0 && F(insn, 15, 12) <= 6) {
            set(d, K_SIMD_CRYPTO); return;
        }
        if ((insn & 0xFFE00000u) == 0xCE600000u &&
            F(insn, 15, 10) >= 32 && F(insn, 15, 10) <= 35) {
            set(d, K_SIMD_CRYPTO); return;
        }
        if ((insn & 0xFFFFFC00u) == 0xCEC08000u) { /* SHA512SU0 */
            set(d, K_SIMD_CRYPTO); return;
        }
        if ((insn & 0xFFE08000u) == 0xCE000000u || /* EOR3 */
            (insn & 0xFFE08000u) == 0xCE200000u || /* BCAX */
            (insn & 0xFFE00000u) == 0xCE800000u) { /* XAR */
            set(d, K_SIMD_CRYPTO); return;
        }
        /* AdvSIMD has bit31=0 (scalar forms 01). bit31=1 here is
         * SM3/SM4/SVE space (crypto forms matched above): trap,
         * never alias into SIMD classes (SM3SS1 vs FCMLA). */
        if (BIT(insn, 31)) { unimpl(d); return; }

        /* Modified immediate (vector only) */
        if (!scalar && (insn & 0x1FF80C00u) == 0x0F000400u) {
            int cmode = F(insn, 15, 12), op = u;
            /* cmode=1111 is FMOV vector immediate: op=0 S lanes
             * (2S/4S), op=1 D lanes (2D only; Q=0/op=1 is reserved). */
            if (cmode == 0xF && op && !q) { unimpl(d); return; }
            /* MVNI MSL (cmode C/D, op=1) is valid base ARMv8
             * (build 10 coverage fix; was wrongly trapped). */
            set(d, K_SIMD_MODIMM); return;
        }
        /* EXT (vector): U=1, bits28:21=01110000, bit10=0, bit15=0 */
        if (!scalar && (insn & 0xBFE00000u) == 0x2E000000u &&
            !BIT(insn, 10) && !BIT(insn, 15)) {
            if (F(insn, 14, 11) >= (q ? 16u : 8u)) { unimpl(d); return; }
            set(d, K_SIMD_EXT); return;
        }
        /* Copy: 0 Q U 01110 imm5 0 imm4 1 Rn Rd (bit15=0, bit10=1).
         * U=1 is INS (element) with imm4 = src_index<<esize_log2;
         * U=0 is DUP/INS-GP/SMOV/UMOV selected by imm4. (B6: the
         * decoder used to ignore U and read op=bits[15:14], so INS
         * element with imm4==0 -- src lane 0 -- classified as DUP
         * element; the emitter then loaded the source vector into
         * the dest scratch and the host INS overwrote both lanes
         * with the inserted value. imm4==1/3/5/7 likewise aliased
         * dup-GP/ins-GP/smov/umov.) */
        if ((insn & 0x0FE08400u) == 0x0E000400u) {
            int imm5 = F(insn, 20, 16);
            int imm4 = F(insn, 14, 11);
            /* imm5 lowest set bit encodes element size; must be nonzero
             * and consistent: imm5 patterns xxxx1, xxx10, xx100, x1000 */
            if (imm5 == 0) { unimpl(d); return; }
            int esize_log2 = __builtin_ctz((unsigned)imm5);
            if (esize_log2 > 3) { unimpl(d); return; }
            if (u) { /* INS (element): imm4 low bits must be zero */
                if (scalar) { unimpl(d); return; }
                if (imm4 & ((1 << esize_log2) - 1)) { unimpl(d); return; }
                set(d, K_SIMD_COPY); return;
            }
            if (imm4 == 0) { /* DUP element (vector or scalar) */
                set(d, K_SIMD_COPY); return;
            }
            if (scalar) { unimpl(d); return; }
            if (imm4 == 1 || imm4 == 3 || imm4 == 5 || imm4 == 7) {
                /* dup GP / ins GP / smov / umov. UMOV D-lane needs
                 * Q=1 (64-bit dest); Q=0/esize64 is reserved. */
                if (imm4 == 7 && esize_log2 == 3 && !q) {
                    unimpl(d); return;
                }
                set(d, K_SIMD_COPY); return;
            }
            unimpl(d); return;
        }
        if (vclass == 0xE) { /* 01110 / 11110 */
            if (!BIT(insn, 21) && BIT(insn, 10)) {
                /* Three-same-extra (Phase 3), tuple whitelist on
                 * (U,size,opc[15:11],Q), assembler-verified:
                 * FP16 size odd opc0..7 (vector only);
                 * SDOT/UDOT size2 opc18; USDOT size2 opc19 U0;
                 * SQRDMLAH/SH U1 size1/2 opc16/17 (vector+scalar);
                 * SMMLA/UMMLA size2 opc20 Q1; USMMLA U0 opc21 Q1;
                 * FCMLA U1 size1/2 opc24..27; FCADD U1 size1/2
                 * opc28/30; BFMMLA U1 size1 opc29 Q1;
                 * BFDOT U1 size1 opc31; BFMLALB/T U1 size3 opc31
                 * (Q=0 even BF16 lanes, Q=1 odd; dest always 4S);
                 * FMLAL U0 size0 opc29, FMLSL U0 size2 opc29,
                 * FMLAL2 U1 size0 opc25, FMLSL2 U1 size2 opc25. */
                int opc = F(insn, 15, 11);
                bool ok = false;
                if ((size & 1) && opc <= 7) { /* FP16, vector+scalar */
                    /* FP16: opc0 fmaxnm/fminnm, 1 fmla/fmls,
                     * 2 fadd/fsub/faddp(U1,size1)/fabd(U1,size3),
                     * 3 fmulx/fmul(U1), 4 fcmeq/fcmge/fcmgt,
                     * 5 facge/facgt (U1), 6 fmax/fmin(+pair U1),
                     * 7 frecps/frsqrts/fdiv(U1,size1). */
                    ok = !(opc == 5 && !u) && !(opc == 7 && u && size == 3);
                    if (scalar) /* fabd/fmulx/fcm/fac/frecps/frsqrts */
                        ok = (opc == 2 && u && size == 3) ||
                             (opc == 3 && !u) || opc == 4 ||
                             (opc == 5 && u) || (opc == 7 && !u);
                } else if (opc == 16 || opc == 17) {
                    ok = u && (size == 1 || size == 2);
                } else if (!scalar && opc == 18) {
                    ok = size == 2;
                } else if (!scalar && opc == 19) {
                    ok = size == 2 && !u;
                } else if (!scalar && (opc == 20 || opc == 21)) {
                    ok = size == 2 && q && (opc == 20 || !u);
                } else if (!scalar && opc >= 24 && opc <= 27) {
                    /* FCMLA (size1/2). FMLAL/FMLSL/FMLAL2/FMLSL2
                     * are bit21=1 three-same forms (opc29/25). */
                    ok = u && (size == 1 || size == 2);
                } else if (!scalar && (opc == 28 || opc == 30)) {
                    ok = u && (size == 1 || size == 2);
                } else if (!scalar && opc == 29) {
                    ok = u && size == 1 && q;      /* bfmmla */
                } else if (!scalar && opc == 31) {
                    /* bfdot size1 (Q=2S/4S); bfmlalb/t size3
                     * (Q selects even/odd BF16 lanes, dest 4S) */
                    ok = u && (size == 1 || size == 3);
                }
                if (ok) { set(d, K_SIMD_EXTRA); return; }
                unimpl(d); return;
            }
            if (F(insn, 21, 17) == 0x1C && F(insn, 11, 10) == 2) {
                /* FP16 two-misc (vector + scalar): size odd,
                 * opc[16:12] as S/D FP two-misc: 12/13/14 fcm#0,
                 * 15 fabs/fneg, 24/25 frint, 26/27 fcvt-int,
                 * 28 fcvtas/au (size1), 29 scvtf/frecpe,
                 * 31 fsqrt (U1,size3). */
                int opc = F(insn, 16, 12);
                bool ok = (size & 1) &&
                    (opc == 12 || opc == 13 || (opc == 14 && !u) ||
                     opc == 15 || opc == 24 || opc == 25 ||
                     opc == 26 || opc == 27 ||
                     (opc == 28 && size == 1) || opc == 29 ||
                     (opc == 31 && u && size == 3));
                if (ok) { set(d, K_SIMD_2MISC); return; }
                unimpl(d); return;
            }
            if (BIT(insn, 21) && BIT(insn, 10)) { /* three-same */
                if (simd_3same_ok(u, F(insn, 15, 11), size, scalar)) {
                    set(d, K_SIMD_3SAME); return;
                }
                unimpl(d); return;
            }
            if (F(insn, 21, 17) == 0x10 && F(insn, 11, 10) == 2) {
                int opc = F(insn, 16, 12);
                if (opc == 18 || opc == 20 || (opc == 19 && u && !scalar)) {
                    /* xtn/sqxtun (18), shll (19,U=1), sqxtn/uqxtn (20):
                     * narrowing/long forms in two-misc space. */
                    set(d, K_SIMD_SHIFTIMM); return;
                }
                if (simd_2misc_ok(u, opc, size, scalar) ||
                    simd_2misc_fcmp0_ok(u, opc, size)) {
                    set(d, K_SIMD_2MISC); return;
                }
                unimpl(d); return;
            }
            if (F(insn, 21, 17) == 0x18 && F(insn, 11, 10) == 2) {
                int opc = F(insn, 16, 12);
                /* Across lanes (B1/B7 whitelist, assembler-verified):
                 * vector ADDV opc27 U0; SMAXV/UMAXV opc10;
                 * SMINV/UMINV opc26 (not 11 -- opc11 is reserved);
                 * SADDLV/UADDLV opc3. Integer forms: size<=2 and
                 * size==2 requires Q=1 (no 2S arrangement).
                 * FMAXV/FMINV opc15 U1 size0/size2, Q=1 (4S only);
                 * FMAXNMV/FMINNMV opc12 U1 size0/size2, Q=1.
                 * Scalar ADDP opc27 U0 size3; FADDP opc13 U1
                 * size0/1 (S/D); FMAXP opc15 U1 size0/1;
                 * FMINP opc15 U1 size2/3. */
                bool ok = false;
                if (scalar) {
                    ok = (opc == 27 && !u && size == 3) ||
                         (opc == 13 && u && size <= 1) ||
                         (opc == 15 && u) ||
                         /* FP16 scalar pair (Phase 3): U=0 */
                         (opc == 13 && !u && size == 0) ||
                         ((opc == 15 || opc == 12) && !u &&
                          (size == 0 || size == 2));
                } else if (opc == 15 || opc == 12) {
                    /* U=1: S lanes; U=0: H lanes (Phase 3) */
                    ok = q && (size == 0 || size == 2);
                } else if (opc == 27) {
                    ok = !u && size <= 2 && (size < 2 || q);
                } else if (opc == 10 || opc == 26 || opc == 3) {
                    ok = size <= 2 && (size < 2 || q);
                }
                if (ok) { set(d, K_SIMD_ACROSS); return; }
                unimpl(d); return;
            }
            if (!scalar && !BIT(insn, 21) && F(insn, 11, 10) == 0 &&
                !u && !BIT(insn, 15) && size == 0) {
                /* TBL/TBX (build 10): size[23:22]=00 fixed,
                 * len[14:13], op[12]=tbx. Table regs Rn..Rn+len
                 * wrap mod 32. size!=0 here is reserved. */
                set(d, K_SIMD_PERMUTE); return;
            }
            if (!scalar && !BIT(insn, 21) && F(insn, 11, 10) == 2 && !u) {
                int opc = F(insn, 15, 12); /* permute */
                if (opc == 1 || opc == 2 || opc == 3 ||
                    opc == 5 || opc == 6 || opc == 7) {
                    if (size == 3 && !q) { unimpl(d); return; }
                    set(d, K_SIMD_PERMUTE); return;
                }
                unimpl(d); return;
            }
            /* Narrowing/long shift-imm in 01110 space (xtn etc),
             * and scalar narrowing. Bit11=1 distinguishes from
             * three-different (bits11:10=00). */
            if (!BIT(insn, 10) && BIT(insn, 11) &&
                simd_shiftimm_ok(u, F(insn, 15, 11), 0,
                                 F(insn, 22, 19), q, scalar)) {
                set(d, K_SIMD_SHIFTIMM); return;
            }
            if (BIT(insn, 21) && F(insn, 11, 10) == 0) {
                int opc = F(insn, 15, 12); /* three-different */
                if (scalar) {
                    /* Only scalar three-different forms allocated:
                     * SQDMLAL/SQDMLSL/SQDMULL opc9/11/13, U=0,
                     * Q=1 fixed, size1 H->S / size2 S->D. Scalar
                     * SMLAL etc. are unallocated and trap. */
                    if (q && !u && (size == 1 || size == 2) &&
                        (opc == 9 || opc == 11 || opc == 13)) {
                        set(d, K_SIMD_3DIFF); return;
                    }
                    unimpl(d); return;
                }
                /* saddl/uaddl 0, ssubl/usubl 2, addhn 4, subhn 6,
                 * smlal/umlal 8, smlsl/umlsl 10, smull/umull 12,
                 * pmull 14 (U=0,size=3), sqdmlal 9? sqdmull 13 */
                /* 0 ADDL, 1 ADDW, 2 SUBL, 3 SUBW, 4 ADDHN, 5 ABAL,
                 * 6 SUBHN, 7 ABDL, 8 MLAL, 9 SQDMLAL, 10 MLSL,
                 * 11 SQDMLSL, 12 MULL, 13 SQDMULL, 14 PMULL.
                 * (B4: ADDW/SUBW/ABDL/ABAL were missing.) */
                bool ok = opc == 0 || opc == 1 || opc == 2 || opc == 3 ||
                          opc == 4 || opc == 5 || opc == 6 || opc == 7 ||
                          opc == 8 || opc == 10 || opc == 12 ||
                          (opc == 14 && !u && (size == 0 || size == 3)) ||
                          ((opc == 9 || opc == 11 || opc == 13) && !u &&
                           (size == 1 || size == 2));
                if (ok && size != 3) { set(d, K_SIMD_3DIFF); return; }
                if (ok && opc == 14) { set(d, K_SIMD_3DIFF); return; }
                unimpl(d); return;
            }
            unimpl(d); return;
        }
        if (vclass == 0xF) { /* 01111 / 11111 */
            if (BIT(insn, 10)) { /* shift by immediate */
                if (simd_shiftimm_ok(u, F(insn, 15, 11), 1,
                                     F(insn, 22, 19), q, scalar)) {
                    set(d, K_SIMD_SHIFTIMM); return;
                }
                unimpl(d); return;
            }
            /* By-element (bit10=0, all sizes; Phase 3 routing fix:
             * H-element forms have bit23=0 and used to trap in
             * shift-imm space). Fields: size[23:22], L[21], M[20],
             * Rm[19:16], opc[15:12], H[11].
             * size0: FP16 elem opc1/5/9 (Rm 4-bit, idx M/L/H);
             *        SUDOT opc15 U0.
             * size1: H int (Rm 4-bit): 0 MLA(U1) 2 MLAL 3 SQDMLAL
             *        4 MLS(U1) 6 MLSL 7 SQDMLSL 8 MUL 10 MULL
             *        11 SQDMULL 12 SQDMULH 13 SQRDMULH(U0)/
             *        SQRDMLAH(U1); FCMLA opc1/3/5/7 U1 (Rm 5-bit,
             *        pair idx L/H); BFDOT opc15 U0.
             * size2: S int/FP as before + FMLAL opc0 U0 / FMLSL
             *        opc4 U0 / FMLAL2 opc8 U1 / FMLSL2 opc12 U1
             *        (Rm 4-bit, idx M/L/H, Q=1); SDOT/UDOT opc14;
             *        USDOT opc15 U0; SQRDMLAH opc13 U1;
             *        SQRDMLSH opc15 U1; FCMLA opc1/3/5/7 U1 Q=1.
             * size3: D FP opc1/5/9, L=0; BFMLALB/T opc15 U0
             * vector-only (Rm 4-bit, BF16 index M/L/H, Q=even/odd
             * Vn lanes, dest 4S).
             * Scalar: FP opc1/5/9 (size0/2/3), SQDMULH/SQRDMULH
             * opc12/13 U0, SQRDMLAH/SH opc13/15 U1 (size1/2),
             * widening SQDMLAL/SQDMLSL/SQDMULL opc3/7/11 U0
             * size1 (H->S) + size2 (S->D). */
            {
                int opc = F(insn, 15, 12);
                bool ok = false;
                if (size == 3) {
                    ok = (opc == 15 && !u && !scalar) || /* bfmlalb/t */
                         (!BIT(insn, 21) &&
                          ((opc == 1 && !u) || (opc == 5 && !u) ||
                           opc == 9));
                } else if (scalar) {
                    if (size == 0)
                        ok = (opc == 1 && !u) || (opc == 5 && !u) ||
                             opc == 9;
                    else if (size == 1)
                        /* + scalar widening SQDMLAL/SL/MULL H->S
                         * opc3/7/11 U0 (found by fuzz re-run;
                         * scalar MLAL/MLSL/MULL by-elem unallocated) */
                        ok = ((opc == 12 || opc == 13) && !u) ||
                             ((opc == 13 || opc == 15) && u) ||
                             ((opc == 3 || opc == 7 || opc == 11) && !u);
                    else /* size2 */
                        ok = (opc == 1 && !u) || (opc == 5 && !u) ||
                             opc == 9 ||
                             ((opc == 12 || opc == 13) && !u) ||
                             ((opc == 13 || opc == 15) && u) ||
                             ((opc == 3 || opc == 7 || opc == 11) && !u);
                } else if (size == 0) {
                    ok = (opc == 1 && !u) || (opc == 5 && !u) ||
                         opc == 9 || (opc == 15 && !u);
                } else if (size == 1) {
                    ok = (opc == 0 && u) || (opc == 4 && u) ||
                         (opc == 8 && !u) ||
                         opc == 2 || opc == 6 || opc == 10 ||
                         ((opc == 3 || opc == 7 || opc == 11) && !u) ||
                         ((opc == 12 || opc == 13) && !u) ||
                         (opc == 13 && u) ||
                         ((opc == 1 || opc == 3 || opc == 5 || opc == 7) && u) ||
                         opc == 15; /* bfdot U0 / sqrdmlsh U1 */
                } else { /* size2 vector */
                    ok = (opc == 0 && u) || (opc == 4 && u) ||
                         (opc == 8 && !u) ||
                         (opc == 1 && !u) || (opc == 5 && !u) || opc == 9 ||
                         opc == 2 || opc == 6 || opc == 10 ||
                         ((opc == 3 || opc == 7 || opc == 11) && !u) ||
                         ((opc == 12 || opc == 13) && !u) ||
                         (opc == 13 && u) || (opc == 15 && u) ||
                         opc == 14 || (opc == 15 && !u) ||
                         ((opc == 1 || opc == 3 || opc == 5 || opc == 7) &&
                          u && q && !BIT(insn, 21)) || /* fcmla S */
                         (q && ((opc == 0 && !u) || (opc == 4 && !u) ||
                                (opc == 8 && u) || (opc == 12 && u)));
                }
                if (ok) { set(d, K_SIMD_BYELEM); return; }
            }
            unimpl(d); return;
        }
        unimpl(d); return;
    }
}

const dbt_coverage_row dbt_coverage[] = {
    {"ADR/ADRP", "implemented", "materialised as movz/movk of guest VA"},
    {"ADD/SUB immediate (incl. SP, CMP/CMN)", "implemented", "same-word, renamed"},
    {"Logical immediate (AND/ORR/EOR/ANDS/TST)", "implemented", "bitmask validity checked; invalid traps"},
    {"Move wide MOVZ/MOVN/MOVK", "implemented", ""},
    {"Bitfield SBFM/UBFM/BFM + aliases (SBFX/UBFX/BFI/SXT*/UXT*/LSL/LSR/ASR imm)", "implemented", "BFM preloads dest"},
    {"EXTR/ROR immediate", "implemented", ""},
    {"B/BL direct", "implemented", "chainable exit stub; BL writes guest x30"},
    {"B.cond", "implemented", "host NZCV consumed directly; cond 14/15 unconditional"},
    {"CBZ/CBNZ, TBZ/TBNZ", "implemented", "both exits chain independently"},
    {"BR/BLR/RET", "implemented", "inline indirect cache (4096-entry direct-mapped PC->host, flag-free check); miss exits to dispatcher which refills"},
    {"SVC/BRK/HLT", "implemented", "precise trap, pc at instruction"},
    {"HVC/SMC/DCPS/ERET/DRPS/PAC branches", "partial", "EL0: DBT_TRAP_SYSTEM precise; system mode: HVC=PSCI, SMC=embedder trap, ERET implemented"},
    {"Hints (NOP/YIELD/WFE/WFI/SEV/PACIASP/BTI/...)", "partial", "NOP/YIELD pass; system mode WFI traps to embedder, WFE may trap EC 0x01; PAC/BTI hints NOP (never emitted on host regs)"},
    {"Barriers DMB/DSB/ISB/CLREX", "implemented", "host pass-through"},
    {"MRS/MSR NZCV/FPCR/FPSR/TPIDR_EL0/TPIDRRO_EL0(read)", "implemented", "TPIDR kept in runtime slot"},
    {"MRS CTR_EL0/DCZID_EL0/CNTFRQ_EL0 (emulated constants)", "implemented", "CTR A15 value, DCZID 64B blocks, CNTFRQ 24MHz; deterministic, oracle-exact"},
    {"DC ZVA", "implemented", "zeroes 64B block, whole block bounds-checked, SMC span check"},
    {"Other MRS/MSR/SYS (DC/IC/AT/TLBI, CNTVCT_EL0, RNDR)", "partial", "EL0: DBT_TRAP_SYSTEM precise; system mode: EL1 sysregs/TLBI/AT/DC-ZVA/CNTVCT in dbt_sys.c, hot slot sysregs (SP_EL0/SPSel/DAIF/TPIDR/ELR/SPSR/ESR/FAR/VBAR/TTBR/CONTEXTIDR + SCTLR/TCR/MAIR/CPACR/CNTKCTL/MPIDR reads) inlined in translated code; RNDR not advertised"},
    {"Load/store single: unsigned imm, unscaled, pre/post-index, register offset (UXTW/LSL/SXTW/SXTX)", "implemented", "byte/half/word/double, sign-extending, LDTR/STTR as plain, PRFM/PRFUM as NOP"},
    {"Load/store pair GP (incl. LDPSW, LDNP/STNP) + FP S/D/Q", "implemented", "all modes incl. writeback"},
    {"Literal loads GP/FP (+PRFM literal NOP)", "implemented", "bounds resolved at translate time"},
    {"FP scalar loads/stores B/H/S/D/Q", "implemented", "upper bits zeroed via q store to state"},
    {"Exclusive LDXR/STXR/LDAXR/STLXR + byte/half, pair LDXP/STXP/LDAXP/STLXP", "implemented", "host monitor on translated address; spurious STXR failure is architecturally allowed"},
    {"LDAR/STLR + LDLAR/STLLR (+byte/half/word)", "implemented", "host pass-through"},
    {"LDAPUR/STLUR + sign-extending LDAPURS (RCPC, unscaled imm9)", "implemented", "host pass-through at bounds-checked address"},
    {"LSE LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN + ST* forms, SWP, all sizes/acquire-release", "implemented", "host pass-through on translated address"},
    {"CAS/CASA/CASL/CASAL + byte/half, CASP/CASPA/CASPL/CASPAL (W/X pairs)", "implemented", "CASP operands snapshotted to even scratch pairs x8/x9 + x10/x11 (pinned x23-x28 shift pair parity); bounds-checked, precise fault (no pair/Rs write), SMC checked"},
    {"LDAPR (+byte/half/word)", "implemented", "host pass-through"},
    {"AdvSIMD multi-structure LD1/LD2/LD3/LD4 + ST1/ST2/ST3/ST4, post-index imm/reg", "implemented", "1-4 regs via host v16-v19; Q=0 D-element LD2/3/4 (1D) is reserved and traps"},
    {"AdvSIMD single-structure lane LD1-LD4/ST1-ST4 + replicate LD1R-LD4R, post-index imm/reg", "implemented", "lane loads preload dest regs (other lanes preserved); replicate bounds-checks one element, post-imm = count x element size"},
    {"DP register logical shifted (AND/ORR/EOR/ANDS/BIC/ORN/EON/BICS)", "implemented", ""},
    {"DP register add/sub shifted + extended (incl. SP base)", "implemented", ""},
    {"ADC/SBC/ADCS/SBCS/NGC", "implemented", "host NZCV carry chain"},
    {"CCMP/CCMN reg+imm", "implemented", ""},
    {"CSEL/CSINC/CSINV/CSNEG", "implemented", ""},
    {"RBIT/REV16/REV32/REV/CLZ/CLS", "implemented", ""},
    {"UDIV/SDIV, LSLV/LSRV/ASRV/RORV, CRC32B/H/W/X + CRC32C*", "implemented", "host div-by-zero semantics identical"},
    {"MADD/MSUB/MUL/MNEG, SMADDL/SMSUBL/SMULL/SMNEGL, UMADDL/UMSUBL/UMULL, SMULH/UMULH", "implemented", ""},
    {"FP scalar FMOV/FABS/FNEG/FSQRT/FCVT(S/D/H)/FRINT*/BFCVT/FRINT32Z/X/FRINT64Z/X", "implemented", "host FPCR is guest FPCR"},
    {"FJCVTZS (JS ToInt32)", "implemented", "modulo 2^32, NaN/inf -> 0, IOC/IXC modelled in oracle"},
    {"FP scalar FADD/FSUB/FMUL/FDIV/FMAX/FMIN/FMAXNM/FMINNM/FNMUL", "implemented", ""},
    {"FP FMADD/FMSUB/FNMADD/FNMSUB (S/D/H)", "implemented", ""},
    {"FCMP/FCMPE reg+zero, FCCMP/FCCMPE (S/D/H), FMOV imm, FCSEL", "implemented", "FCMP/FCCMP define host NZCV; FCCMP uses+defines NZCV, signalling form IOC on NaN when cond holds"},
    {"FP<->int convert FCVTN/P/M/Z/A S/U (GP dest + scalar/vector FP-reg dest S/D/H), SCVTF/UCVTF, fixed-point forms", "implemented", "scalar FCVTA* size>=2 reserved and traps"},
    {"FMOV GP<->FP (W/S, X/D, W/H, X<->v.d[1])", "implemented", ""},
    {"SIMD modified immediate MOVI/MVNI (incl. MSL cmode=1100/1101)/ORR/BIC imm, FMOV vector imm (cmode=1111, 2S/4S/2D)", "implemented", "ORR/BIC preload dest; Q=0 D-lane FMOV form is reserved and traps"},
    {"SIMD three-same integer (add/sub/logic/compare/min/max/mul/mla/mls/halving/saturating/shift-by-reg/pairwise)", "implemented", "whitelist by U/opcode/size"},
    {"SIMD three-same FP S/D/H (fadd/fsub/fmul/fdiv/fmax/fmin/fmla/fmls/fcmeq/fcmgt/fcmge/facge/facgt/fmaxnm/fminnm/fmulx/frecps/frsqrts/faddp/fmaxp/fminp/fabd)", "implemented", "FP16 three-same-extra space included"},
    {"SIMD two-reg misc (rev/cls/clz/cnt/mvn/rbit/abs/neg/cm*#0/addlp/fcvt/frint/fsqrt/fabs/fneg/scvtf/fcvtz/fcm*#0/frecpe/frsqrte, S/D/H)", "implemented", "whitelist incl. FP16 two-misc"},
    {"SIMD shift-by-imm (shl/sshr/ushr/srshr/urshr/ssra/usra/srsra/ursra/sri/sli/sqshl/uqshl/sqshlu) + narrowing (xtn/sqxtn/uqxtn/sqxtun/shrn/rshrn/sqshrn/uqshrn/sqrshrn/uqrshrn/sqshrun/sqrshrun) + shll + FP fixed-point convert", "implemented", "narrowing-2 preloads dest"},
    {"SIMD across lanes ADDV/SMAXV/SMINV/UMAXV/UMINV/SADDLV/UADDLV/FMAXV/FMINV/FMAXNMV/FMINNMV (S+H) + scalar ADDP/FADDP/FMAXP/FMINP/FMAXNMP/FMINNMP", "implemented", "reserved size/Q/opc11 forms trap precisely"},
    {"SIMD copy DUP (GP/elem), INS (GP/elem), UMOV, SMOV", "implemented", ""},
    {"SIMD EXT, ZIP1/2, UZP1/2, TRN1/2, TBL/TBX (1-4 table regs, Q=0/Q=1)", "implemented", "TBX preloads dest; table regs wrap mod 32; size!=0 TBL form is reserved and traps"},
    {"SIMD three-different long/narrow (saddl/uaddl/ssubl/usubl/addw/subw/smlal/umlal/smlsl/umlsl/smull/umull/abdl/abal/addhn/subhn/pmull/sqdmlal/sqdmlsl/sqdmull + scalar sqdmlal/sqdmlsl/sqdmull H->S/S->D)", "implemented", "accumulating forms preload dest"},
    {"SIMD by-element (mla/mls/mul/fmla/fmls/fmul/fmulx/smlal/smlsl/mull/sqdmlal/sqdmlsl/sqdmull/sqdmulh/sqrdmulh/bfmlalb/bfmlalt, B/H/S/D elements + scalar widening)", "implemented", "4-bit Rm forms via host v7, M index bit preserved"},
    {"SIMD scalar three-same/two-misc/shift-imm/narrowing (B/H/S/D saturating, S/D/H FP)", "implemented", "assembler-verified whitelist; reserved forms trap"},
    {"Crypto AES (AESE/AESD/AESMC/AESIMC), SHA1, SHA256, SHA512, SHA3 (EOR3/BCAX/XAR/RAX1)", "implemented", "exact-mask decode before generic SIMD; SM3/SM4 trap"},
    {"Dot-product SDOT/UDOT/USDOT/SUDOT, I8MM SMMLA/UMMLA/USMMLA, BF16 BFDOT/BFMMLA/BFMLALB/BFMLALT/BFCVTN, FCMA FCMLA/FCADD, RDM SQRDMLAH/SQRDMLSH, FMLAL/FMLSL(+2)", "implemented", "vector + by-element + scalar where allocated"},
    {"SM3/SM4, LSE128, SVE/SME, MTE, MOPS, pointer-auth, BTI enforcement", "traps", "DBT_TRAP_UNIMPLEMENTED precise; never emitted to host; PAC/BTI hints NOP"},
    {"Everything else", "traps", "DBT_TRAP_UNIMPLEMENTED with precise pc + raw encoding"},
};
const int dbt_coverage_count =
    (int)(sizeof dbt_coverage / sizeof dbt_coverage[0]);
