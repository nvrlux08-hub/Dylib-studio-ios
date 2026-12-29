/* LazyDBT host unit tests (run on x86_64): decoder vectors verified
 * against clang's AArch64 assembler, emitter word checks, block-cache /
 * chaining / SMC bookkeeping with a fake code cache.
 * Execution proof is dbt_smoke.c under qemu-aarch64-static.
 *
 * Usage: dbt_unit_test [--coverage]  (prints COVERAGE.md table) */
#include "dbt_internal.h"
#ifndef DBT_LOOP_CARRY
#define DBT_LOOP_CARRY 1
#endif
#ifndef DBT_LOOP_REMAP
#define DBT_LOOP_REMAP 1
#endif
#ifndef DBT_LOOP_PROOF
#define DBT_LOOP_PROOF 1
#endif
#include <stdio.h>
#include <string.h>

static int g_pass, g_fail;
#define CHECK(cond, ...) do { \
    if (cond) g_pass++; \
    else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
           printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* ---- decoder vectors: {encoding, expected kind} ---- */
static const struct { uint32_t w; dbt_kind k; const char *asm_; } vec[] = {
    {0xD503201F, K_HINT, "nop"}, {0xD503203F, K_HINT, "yield"},
    {0xD503229F, K_HINT, "csdb"},
    {0xD503205F, K_HINT, "wfe"}, {0xD503233F, K_HINT, "paciasp->nop"},
    {0xD503245F, K_HINT, "bti->nop"},
    {0xD5033FBF, K_BARRIER, "dmb sy"}, {0xD5033F9F, K_BARRIER, "dsb sy"},
    {0xD5033FDF, K_BARRIER, "isb"}, {0xD5033F5F, K_BARRIER, "clrex"},
    {0xD53B4200, K_MRS_MSR, "mrs nzcv"}, {0xD51B4200, K_MRS_MSR, "msr nzcv"},
    {0xD53B4400, K_MRS_MSR, "mrs fpcr"}, {0xD51B4420, K_MRS_MSR, "msr fpsr"},
    {0xD53BD040, K_MRS_MSR, "mrs tpidr"}, {0xD51BD040, K_MRS_MSR, "msr tpidr"},
    {0xD53BD060, K_MRS_MSR, "mrs tpidrro"},
    {0xD4000841, K_TRAP, "svc"}, {0xD4202460, K_TRAP, "brk"},
    {0xD4400AA0, K_TRAP, "hlt"},
    {0xD4000022, K_SYSTEM, "hvc"}, {0xD4000023, K_SYSTEM, "smc"},
    {0xD50B7420, K_DC_ZVA, "dc zva"}, {0xD50B7520, K_SYSTEM, "ic ivau"},
    {0xD5087800, K_SYSTEM, "at"}, {0xD508831F, K_SYSTEM, "tlbi"},
    {0xD69F03E0, K_SYSTEM, "eret"},
    {0x10000000, K_ADR, "adr"}, {0x90000000, K_ADR, "adrp"},
    {0x910043E0, K_ADD_SUB_IMM, "add sp"}, {0xB1004020, K_ADD_SUB_IMM, "adds"},
    {0xF10043FF, K_ADD_SUB_IMM, "cmp sp"},
    {0x92401C20, K_LOGICAL_IMM, "and imm"}, {0xF2401C1F, K_LOGICAL_IMM, "tst"},
    {0xB2401C1F, K_LOGICAL_IMM, "orr sp imm"},
    {0xD2A24680, K_MOVE_WIDE, "movz"}, {0x12824680, K_MOVE_WIDE, "movn w"},
    {0xF2E24680, K_MOVE_WIDE, "movk"},
    {0x93443C20, K_BITFIELD, "sbfm"}, {0x53043C20, K_BITFIELD, "ubfm w"},
    {0xB3443C20, K_BITFIELD, "bfm"}, {0x93C21C20, K_EXTR, "extr"},
    {0x14000000, K_B_BL, "b"}, {0x94000000, K_B_BL, "bl"},
    {0x54000000, K_BCOND, "b.eq"}, {0xB4000000, K_CBZ, "cbz"},
    {0x35000000, K_CBZ, "cbnz w"}, {0xB6400000, K_TBZ, "tbz #40"},
    {0x37280000, K_TBZ, "tbnz w"},
    {0xD61F0000, K_BR_BLR_RET, "br"}, {0xD63F0000, K_BR_BLR_RET, "blr"},
    {0xD65F03C0, K_BR_BLR_RET, "ret"},
    {0xF9400820, K_LDST_SINGLE, "ldr x imm"}, {0xB9401020, K_LDST_SINGLE, "ldr w"},
    {0x39000C20, K_LDST_SINGLE, "strb"}, {0x79400820, K_LDST_SINGLE, "ldrh"},
    {0x39800C20, K_LDST_SINGLE, "ldrsb x"}, {0x39C00C20, K_LDST_SINGLE, "ldrsb w"},
    {0xB9800020, K_LDST_SINGLE, "ldrsw"}, {0xF85F8020, K_LDST_SINGLE, "ldur"},
    {0xF8410C20, K_LDST_SINGLE, "ldr pre"}, {0xF8410420, K_LDST_SINGLE, "ldr post"},
    {0xF8408820, K_LDST_SINGLE, "ldtr"}, {0xF8626820, K_LDST_SINGLE, "ldr reg"},
    {0xF8625820, K_LDST_SINGLE, "ldr uxtw"}, {0xF862D820, K_LDST_SINGLE, "ldr sxtw"},
    {0xF8627820, K_LDST_SINGLE, "ldr lsl"}, {0xF862F820, K_LDST_SINGLE, "ldr sxtx"},
    {0xBD400820, K_LDST_SINGLE, "ldr s"}, {0xFD400420, K_LDST_SINGLE, "ldr d"},
    {0x3DC00420, K_LDST_SINGLE, "ldr q"}, {0x3D000020, K_LDST_SINGLE, "str b"},
    {0x7D000020, K_LDST_SINGLE, "str h"}, {0xF9802020, K_LDST_SINGLE, "prfm"},
    {0xA94107E0, K_LDST_PAIR, "ldp x"}, {0xA9BF07E0, K_LDST_PAIR, "stp pre"},
    {0x28C10440, K_LDST_PAIR, "ldp w post"}, {0x69420440, K_LDST_PAIR, "ldpsw"},
    {0xA8410440, K_LDST_PAIR, "ldnp"}, {0x2D410440, K_LDST_PAIR, "ldp s"},
    {0x6D400440, K_LDST_PAIR, "ldp d"}, {0xAD400440, K_LDST_PAIR, "ldp q"},
    {0x58000740, K_LDST_LITERAL, "ldr x lit"}, {0x18000720, K_LDST_LITERAL, "ldr w lit"},
    {0x98000700, K_LDST_LITERAL, "ldrsw lit"}, {0x1C0006E0, K_LDST_LITERAL, "ldr s lit"},
    {0x5C0006C0, K_LDST_LITERAL, "ldr d lit"}, {0x9C0006A0, K_LDST_LITERAL, "ldr q lit"},
    {0xC85F7C20, K_EXCLUSIVE, "ldxr"}, {0xC8027C20, K_EXCLUSIVE, "stxr"},
    {0xC85FFC20, K_EXCLUSIVE, "ldaxr"}, {0xC802FC20, K_EXCLUSIVE, "stlxr"},
    {0x085F7C20, K_EXCLUSIVE, "ldxrb"}, {0x48027C20, K_EXCLUSIVE, "stxrh"},
    {0xC8DFFC20, K_EXCLUSIVE, "ldar"}, {0xC89FFC20, K_EXCLUSIVE, "stlr"},
    {0xC87F0440, K_EXCLUSIVE, "ldxp"}, {0xC8230440, K_EXCLUSIVE, "stxp"},
    {0xC87F8440, K_EXCLUSIVE, "ldaxp"}, {0xC8238440, K_EXCLUSIVE, "stlxp"},
    {0xF8200041, K_LSE, "ldadd"}, {0xF8E00041, K_LSE, "ldaddal"},
    {0x38200041, K_LSE, "ldaddb"}, {0xF820005F, K_LSE, "stadd"},
    {0xF8201041, K_LSE, "ldclr"}, {0xF8202041, K_LSE, "ldeor"},
    {0xF8203041, K_LSE, "ldset"}, {0xF8204041, K_LSE, "ldsmax"},
    {0xF8207041, K_LSE, "ldumin"}, {0xF8208041, K_LSE, "swp"},
    {0xF8E08041, K_LSE, "swpal"}, {0x38208041, K_LSE, "swpb"},
    {0xF8BFC020, K_LSE, "ldapr"}, {0x38BFC020, K_LSE, "ldaprb"},
    {0xC8A07C41, K_CAS, "cas"}, {0xC8E07C41, K_CAS, "casa"},
    {0xC8A0FC41, K_CAS, "casl"}, {0xC8E0FC41, K_CAS, "casal"},
    {0x08A07C41, K_CAS, "casb"}, {0x48A07C41, K_CAS, "cash"},
    {0x48207C82, K_CASP, "casp x"}, {0x48607C82, K_CASP, "caspa x"},
    {0x4820FC82, K_CASP, "caspl x"}, {0x4860FC82, K_CASP, "caspal x"},
    {0x08207C82, K_CASP, "casp w"}, {0x0860FC82, K_CASP, "caspal w"},
    {0x483E7C82, K_CASP, "casp x30,xzr"},
    {0x48217C82, K_UNIMPL, "casp odd Rs traps"},
    {0x48207C83, K_UNIMPL, "casp odd Rt traps"},
    {0x4C407020, K_SIMD_LDST_MULTI, "ld1 1reg"}, {0x4C007020, K_SIMD_LDST_MULTI, "st1"},
    {0x4C40A020, K_SIMD_LDST_MULTI, "ld1 2reg"},
    {0x4C402020, K_SIMD_LDST_MULTI, "ld1 4reg"},
    {0x0C9FA020, K_SIMD_LDST_MULTI, "st1 post imm"},
    {0x4CC27020, K_SIMD_LDST_MULTI, "ld1 post reg"},
    {0x4C408020, K_SIMD_LDST_MULTI, "ld2 16b"},
    {0x4C404020, K_SIMD_LDST_MULTI, "ld3 16b"},
    {0x4C400020, K_SIMD_LDST_MULTI, "ld4 16b"},
    {0x4C008420, K_SIMD_LDST_MULTI, "st2 8h"},
    {0x0C407C20, K_SIMD_LDST_MULTI, "ld1 1d"},
    {0x0C408C20, K_UNIMPL, "ld2 1d reserved traps"},
    {0x4D40C820, K_SIMD_LDST_SINGLE, "ld1r"},
    {0x4D60C820, K_SIMD_LDST_SINGLE, "ld2r"},
    {0x4D40E820, K_SIMD_LDST_SINGLE, "ld3r"},
    {0x4D60E820, K_SIMD_LDST_SINGLE, "ld4r"},
    {0x4D00C020, K_UNIMPL, "st1r reserved traps"},
    {0x4D40D020, K_UNIMPL, "ld1r S=1 reserved traps"},
    {0x0D401420, K_SIMD_LDST_SINGLE, "ld1 lane b[5]"},
    {0x0D405820, K_SIMD_LDST_SINGLE, "ld1 lane h[3]"},
    {0x4D408020, K_SIMD_LDST_SINGLE, "ld1 lane s[2]"},
    {0x4D408420, K_SIMD_LDST_SINGLE, "ld1 lane d[1]"},
    {0x0D001422, K_SIMD_LDST_SINGLE, "st1 lane b[5]"},
    {0x0D601420, K_SIMD_LDST_SINGLE, "ld2 lane b[5]"},
    {0x0D603420, K_SIMD_LDST_SINGLE, "ld4 lane b[5]"},
    {0x0D405C20, K_UNIMPL, "ld1 lane h size odd traps"},
    {0x4D408820, K_UNIMPL, "ld1 lane s/d size=2 traps"},
    {0x8A020020, K_DP_LOGICAL_SHIFT, "and reg"}, {0xAA020C20, K_DP_LOGICAL_SHIFT, "orr lsl"},
    {0xEA820C20, K_DP_LOGICAL_SHIFT, "ands asr"}, {0x8A220020, K_DP_LOGICAL_SHIFT, "bic"},
    {0x8B020020, K_DP_ADDSUB_SHIFT, "add reg"}, {0xEB820C20, K_DP_ADDSUB_SHIFT, "subs asr"},
    {0x8B224820, K_DP_ADDSUB_EXT, "add uxtw"}, {0xAB22C3E0, K_DP_ADDSUB_EXT, "adds sp sxtw"},
    {0x9A020020, K_ADC_SBC, "adc"}, {0xBA020020, K_ADC_SBC, "adcs"},
    {0xDA020020, K_ADC_SBC, "sbc"}, {0xFA020020, K_ADC_SBC, "sbcs"},
    {0xFA410005, K_CCMP, "ccmp reg"}, {0xBA411005, K_CCMP, "ccmn reg"},
    {0xFA470805, K_CCMP, "ccmp imm"}, {0x3A471805, K_CCMP, "ccmn w imm"},
    {0x9A820020, K_CSEL, "csel"}, {0x9A821420, K_CSEL, "csinc"},
    {0xDA82B020, K_CSEL, "csinv"}, {0xDA82A420, K_CSEL, "csneg"},
    {0xDAC00020, K_DP1, "rbit"}, {0xDAC00420, K_DP1, "rev16"},
    {0xDAC00820, K_DP1, "rev32"}, {0xDAC00C20, K_DP1, "rev"},
    {0x5AC00820, K_DP1, "rev w"}, {0xDAC01020, K_DP1, "clz"},
    {0xDAC01420, K_DP1, "cls"},
    {0x9AC20820, K_DP2, "udiv"}, {0x9AC20C20, K_DP2, "sdiv"},
    {0x9AC22020, K_DP2, "lslv"}, {0x9AC22C20, K_DP2, "rorv"},
    {0x1AC24020, K_DP2, "crc32b"}, {0x9AC24C20, K_DP2, "crc32x"},
    {0x1AC25020, K_DP2, "crc32cb"}, {0x9AC25C20, K_DP2, "crc32cx"},
    {0x9B020C20, K_DP3, "madd"}, {0x9B028C20, K_DP3, "msub"},
    {0x9B227C20, K_DP3, "smull"}, {0x9B427C20, K_DP3, "smulh"},
    {0x9BA20C20, K_DP3, "umaddl"}, {0x9BC27C20, K_DP3, "umulh"},
    {0x1E204020, K_FP1, "fmov s"}, {0x1E20C020, K_FP1, "fabs"},
    {0x1E614020, K_FP1, "fneg d"}, {0x1E21C020, K_FP1, "fsqrt"},
    {0x1E22C020, K_FP1, "fcvt d,s"}, {0x1E624020, K_FP1, "fcvt s,d"},
    {0x1E23C020, K_FP1, "fcvt h,s"}, {0x1EE24020, K_FP1, "fcvt s,h"},
    {0x1E244020, K_FP1, "frintn"}, {0x1E27C020, K_FP1, "frinti"},
    {0x1E220820, K_FP2, "fmul"}, {0x1E621820, K_FP2, "fdiv d"},
    {0x1E222820, K_FP2, "fadd"}, {0x1E224820, K_FP2, "fmax"},
    {0x1E228820, K_FP2, "fnmul"},
    {0x1E212000, K_FP_CMP, "fcmp"}, {0x1E202008, K_FP_CMP, "fcmp zero"},
    {0x1E612010, K_FP_CMP, "fcmpe"}, {0x1E2F1000, K_FP_IMM, "fmov imm"},
    {0x1E220C20, K_FP_CSEL, "fcsel"},
    {0x1F020C20, K_FP3, "fmadd"}, {0x1F028C20, K_FP3, "fmsub"},
    {0x1F220C20, K_FP3, "fnmadd"}, {0x1F628C20, K_FP3, "fnmsub d"},
    {0x1E220020, K_FP_CONVERT, "scvtf s,w"}, {0x9E620020, K_FP_CONVERT, "scvtf d,x"},
    {0x9E780020, K_FP_CONVERT, "fcvtzs x,d"}, {0x1E390020, K_FP_CONVERT, "fcvtzu w,s"},
    {0x9E300020, K_FP_CONVERT, "fcvtms"}, {0x9E240020, K_FP_CONVERT, "fcvtas"},
    {0x1E02F020, K_FP_CONVERT, "scvtf fixed"}, {0x9E18F020, K_FP_CONVERT, "fcvtzs fixed"},
    {0x1E260020, K_FP_CONVERT, "fmov w,s"}, {0x1E270020, K_FP_CONVERT, "fmov s,w"},
    {0x9E660020, K_FP_CONVERT, "fmov x,d"}, {0x9E670020, K_FP_CONVERT, "fmov d,x"},
    {0x9EAE0020, K_FP_CONVERT, "fmov x,top"}, {0x9EAF0020, K_FP_CONVERT, "fmov top,x"},
    {0x1EE70020, K_FP_CONVERT, "fmov h,w"}, {0x1EE60020, K_FP_CONVERT, "fmov w,h"},
    {0x4F02E740, K_SIMD_MODIMM, "movi 16b"}, {0x4F020740, K_SIMD_MODIMM, "movi 4s"},
    {0x6F02E6A0, K_SIMD_MODIMM, "movi 2d"}, {0x6F020740, K_SIMD_MODIMM, "mvni"},
    {0x4F021740, K_SIMD_MODIMM, "orr imm"}, {0x6F021740, K_SIMD_MODIMM, "bic imm"},
    {0x4F03F700, K_SIMD_MODIMM, "fmov v0.4s imm"},
    {0x6F03F700, K_SIMD_MODIMM, "fmov v0.2d imm"},
    {0x0F03F700, K_SIMD_MODIMM, "fmov v0.2s imm"},
    {0x2F03F700, K_UNIMPL, "fmov v0.1d imm reserved traps"},
    {0x4E228420, K_SIMD_3SAME, "add 16b"}, {0x4EA28420, K_SIMD_3SAME, "add 4s"},
    {0x6E628420, K_SIMD_3SAME, "sub 8h"}, {0x4E221C20, K_SIMD_3SAME, "and vec"},
    {0x4EA21C20, K_SIMD_3SAME, "orr vec"}, {0x6E221C20, K_SIMD_3SAME, "eor vec"},
    {0x6E621C20, K_SIMD_3SAME, "bsl"}, {0x6EA28C20, K_SIMD_3SAME, "cmeq vec"},
    {0x4EA29C20, K_SIMD_3SAME, "mul vec"}, {0x4EA29420, K_SIMD_3SAME, "mla vec"},
    {0x4E22D420, K_SIMD_3SAME, "fadd 4s"}, {0x4E62D420, K_SIMD_3SAME, "fadd 2d"},
    {0x6E22DC20, K_SIMD_3SAME, "fmul vec"}, {0x6E22FC20, K_SIMD_3SAME, "fdiv vec"},
    {0x4E22CC20, K_SIMD_3SAME, "fmla vec"}, {0x4E22E420, K_SIMD_3SAME, "fcmeq vec"},
    {0x4E421420, K_SIMD_EXTRA, "fadd 8h fp16"},
    {0x4E829420, K_SIMD_EXTRA, "sdot"},
    /* Phase 3 extra/FP16/dot/FCMA/RDM/BF16/I8MM */
    {0x0E421420, K_SIMD_EXTRA, "fadd 4h"}, {0x2E421C20, K_SIMD_EXTRA, "fmul 4h"},
    {0x0E420C20, K_SIMD_EXTRA, "fmla 4h"}, {0x2E423C20, K_SIMD_EXTRA, "fdiv 4h"},
    {0x6E829420, K_SIMD_EXTRA, "udot"}, {0x4E829C20, K_SIMD_EXTRA, "usdot"},
    {0x2E42CC20, K_SIMD_EXTRA, "fcmla 4h 90"}, {0x6E82CC20, K_SIMD_EXTRA, "fcmla 4s 90"},
    {0x2E42E420, K_SIMD_EXTRA, "fcadd 4h 90"},
    {0x2E428420, K_SIMD_EXTRA, "sqrdmlah 4h"}, {0x6E828C20, K_SIMD_EXTRA, "sqrdmlsh 4s"},
    {0x7E428420, K_SIMD_EXTRA, "sqrdmlah h scalar"},
    {0x6E42FC20, K_SIMD_EXTRA, "bfdot"}, {0x6E42EC20, K_SIMD_EXTRA, "bfmmla"},
    /* Hardening 2026-12-23 fix1: BFMLALB/T vector (Q=even/odd) */
    {0x2EC2FC20, K_SIMD_EXTRA, "bfmlalb v0.4s,v1.8h,v2.8h"},
    {0x6EC2FC20, K_SIMD_EXTRA, "bfmlalt v0.4s,v1.8h,v2.8h"},
    {0x2EDDFFDF, K_SIMD_EXTRA, "bfmlalb v31.4s,v30.8h,v29.8h"},
    {0x6E02FC20, K_UNIMPL, "bfmlal size0 reserved traps"},
    {0x6E82FC20, K_UNIMPL, "bfmlal size2 reserved traps"},
    {0x4EC2FC20, K_UNIMPL, "bfmlal U0 reserved traps"},
    {0x7EC2FC20, K_UNIMPL, "bfmlal scalar reserved traps"},
    {0x6EC2EC20, K_UNIMPL, "bfmmla size3 reserved traps"},
    /* Hardening fix3: scalar SQDMLAL/SQDMLSL/SQDMULL */
    {0x5E629020, K_SIMD_3DIFF, "sqdmlal s0,h1,h2"},
    {0x5E62B020, K_SIMD_3DIFF, "sqdmlsl s0,h1,h2"},
    {0x5E62D020, K_SIMD_3DIFF, "sqdmull s0,h1,h2"},
    {0x5EA29020, K_SIMD_3DIFF, "sqdmlal d0,s1,s2"},
    {0x5EA2B020, K_SIMD_3DIFF, "sqdmlsl d0,s1,s2"},
    {0x5EA2D020, K_SIMD_3DIFF, "sqdmull d0,s1,s2"},
    {0x5F523020, K_SIMD_BYELEM, "sqdmlal s0,h1,v2.h[1] scalar elem"},
    {0x5F527020, K_SIMD_BYELEM, "sqdmlsl s0,h1,v2.h[1] scalar elem"},
    {0x5F52B020, K_SIMD_BYELEM, "sqdmull s0,h1,v2.h[1] scalar elem"},
    {0x7F523020, K_UNIMPL, "sqdmlal scalar elem U1 reserved traps"},
    {0x5F522020, K_UNIMPL, "smlal scalar elem unallocated traps"},
    {0x1E629020, K_UNIMPL, "fmov imm Rn!=0 reserved traps (sqdmlal Q0 alias)"},
    {0x7E629020, K_UNIMPL, "sqdmlal scalar U1 reserved traps"},
    {0x5E628020, K_UNIMPL, "smlal scalar unallocated traps"},
    {0x5E229020, K_UNIMPL, "sqdmlal scalar size0 reserved traps"},
    {0x5EE29020, K_UNIMPL, "sqdmlal scalar size3 reserved traps"},
    {0x4E82A420, K_SIMD_EXTRA, "smmla"}, {0x6E82A420, K_SIMD_EXTRA, "ummla"},
    {0x4E82AC20, K_SIMD_EXTRA, "usmmla"},
    {0x4E22EC20, K_SIMD_3SAME, "fmlal"}, {0x6E22CC20, K_SIMD_3SAME, "fmlal2"},
    {0x4EA2EC20, K_SIMD_3SAME, "fmlsl"}, {0x6EA2CC20, K_SIMD_3SAME, "fmlsl2"},
    {0x0EF8F820, K_SIMD_2MISC, "fabs 4h"}, {0x0E798820, K_SIMD_2MISC, "frintn 4h"},
    {0x0E79A820, K_SIMD_2MISC, "fcvtns 4h"}, {0x0E79D820, K_SIMD_2MISC, "scvtf 4h"},
    {0x0EF8D820, K_SIMD_2MISC, "fcmeq 4h #0"},
    {0x5E79A820, K_SIMD_2MISC, "fcvtns h scalar"},
    {0x0E216820, K_SIMD_2MISC, "fcvtn s->h"}, {0x0E217820, K_SIMD_2MISC, "fcvtl h->s"},
    {0x0EA16820, K_SIMD_2MISC, "bfcvtn"},
    {0x0F1DE420, K_SIMD_SHIFTIMM, "scvtf 4h fixed"},
    {0x0F1DFC20, K_SIMD_SHIFTIMM, "fcvtzs 4h fixed"},
    {0x4E30F820, K_SIMD_ACROSS, "fmaxv 8h"}, {0x4EB0C820, K_SIMD_ACROSS, "fminnmv 8h"},
    {0x5E30D820, K_SIMD_ACROSS, "faddp h scalar"},
    {0x0F121020, K_SIMD_BYELEM, "fmla 4h elem"},
    {0x6F520020, K_SIMD_BYELEM, "mla 8h elem"},
    {0x4FA2E020, K_SIMD_BYELEM, "sdot elem"}, {0x4F22F020, K_SIMD_BYELEM, "sudot elem"},
    {0x4F62F020, K_SIMD_BYELEM, "bfdot elem"},
    /* Hardening fix1: BFMLALB/T by-element (Rm4, idx M/L/H) */
    {0x0FC2F020, K_SIMD_BYELEM, "bfmlalb v0.4s,v1.8h,v2.h[0]"},
    {0x0FD2F020, K_SIMD_BYELEM, "bfmlalb v0.4s,v1.8h,v2.h[1]"},
    {0x0FE2F020, K_SIMD_BYELEM, "bfmlalb v0.4s,v1.8h,v2.h[2]"},
    {0x0FF2F820, K_SIMD_BYELEM, "bfmlalb v0.4s,v1.8h,v2.h[7]"},
    {0x4FC2F020, K_SIMD_BYELEM, "bfmlalt v0.4s,v1.8h,v2.h[0]"},
    {0x4FF2F020, K_SIMD_BYELEM, "bfmlalt v0.4s,v1.8h,v2.h[3]"},
    {0x0FEFF020, K_SIMD_BYELEM, "bfmlalb v0.4s,v1.8h,v15.h[2]"},
    {0x2FD2F020, K_UNIMPL, "bfmlal elem U1 reserved traps"},
    {0x6F623820, K_SIMD_BYELEM, "fcmla 8h elem"},
    {0x4F920020, K_SIMD_BYELEM, "fmlal elem"},
    {0x2F52D020, K_SIMD_BYELEM, "sqrdmlah 4h elem"},
    {0x5FA23020, K_SIMD_BYELEM, "sqdmlal scalar elem"},
    {0x7F52D020, K_SIMD_BYELEM, "sqrdmlah h scalar elem"},
    /* Phase 3 misc: FJCVTZS/BFCVT/LDAPUR/LDLAR/DC ZVA/sysregs */
    {0x1E7E0020, K_FP_CONVERT, "fjcvtzs"},
    {0x1E634020, K_FP1, "bfcvt"},
    {0x19404020, K_LDAPUR, "ldapurb"}, {0xD9408020, K_LDAPUR, "ldapur x"},
    {0x19801020, K_LDAPUR, "ldapursb"}, {0x99800020, K_LDAPUR, "ldapursw"},
    {0x19004020, K_LDAPUR, "stlurb"}, {0xD91F8020, K_LDAPUR, "stlur x"},
    {0xC8DF7C20, K_EXCLUSIVE, "ldlar x"}, {0xC89F7C20, K_EXCLUSIVE, "stllr x"},
    {0x08DF7C20, K_EXCLUSIVE, "ldlarb"},
    {0xD53B0020, K_MRS_MSR, "mrs ctr_el0"},
    {0xD53B00E0, K_MRS_MSR, "mrs dczid_el0"},
    {0xD53BE000, K_MRS_MSR, "mrs cntfrq_el0"},
    {0xD53BE040, K_MRS_MSR, "mrs cntvct (sys inline, EL0 traps)"},
    {0xD50340DF, K_MRS_MSR, "daifset (sys inline, EL0 traps)"},
    {0xD5384100, K_MRS_MSR, "mrs sp_el0 (sys inline)"},
    {0xD5184100, K_MRS_MSR, "msr sp_el0 (sys inline)"},
    {0xD53C4100, K_MRS_MSR, "mrs sp_el1 (sys inline)"},
    {0xD51C4100, K_MRS_MSR, "msr sp_el1 (sys inline)"},
    {0xD5384200, K_MRS_MSR, "mrs spsel (sys inline)"},
    {0xD50041BF, K_MRS_MSR, "msr spsel,#1 (sys inline)"},
    {0xD51B4220, K_MRS_MSR, "msr daif (sys inline+unmask exit)"},
    {0xD5384020, K_MRS_MSR, "mrs elr_el1 (sys inline)"},
    {0xD5184000, K_MRS_MSR, "msr spsr_el1 (sys inline)"},
    {0xD5382000, K_MRS_MSR, "mrs ttbr0_el1 (sys inline)"},
    {0xD5381000, K_MRS_MSR, "mrs sctlr_el1 (sys inline read)"},
    {0xD5181000, K_SYSTEM, "msr sctlr_el1 exits (flush)"},
    {0xD51BD060, K_MRS_MSR, "msr tpidrro_el0 (EL1 inline)"},
    {0xD50B7B20, K_MRS_MSR, "dc cvau (sys NOP inline)"},
    {0xD50B7520, K_SYSTEM, "ic ivau exits (flush)"},
    {0xD5380600, K_MRS_MSR, "mrs id_aa64isar0 (sys inline)"},
    {0xD5180600, K_SYSTEM, "msr id_aa64isar0 traps"},
    {0xD9C00020, K_UNIMPL, "ldapur opc3 reserved"},
    {0x5E220C20, K_SIMD_3SAME, "sqadd b scalar"},
    {0x7EA20C20, K_SIMD_3SAME, "uqadd s scalar"},
    {0x5E624C20, K_SIMD_3SAME, "sqshl h scalar"},
    {0x5E62B420, K_SIMD_3SAME, "sqdmulh h scalar"},
    {0x7EA2D420, K_SIMD_3SAME, "fabd s scalar"},
    {0x5E22FC20, K_SIMD_3SAME, "frecps s scalar"},
    {0x5E203820, K_SIMD_2MISC, "suqadd b scalar"},
    {0x5EE07820, K_SIMD_2MISC, "sqabs d scalar"},
    {0x5EA0C820, K_SIMD_2MISC, "fcmgt s scalar #0"},
    {0x5E21A820, K_SIMD_2MISC, "fcvtns s scalar"},
    {0x7EC21420, K_SIMD_EXTRA, "fabd h scalar"},
    {0x5E423C20, K_SIMD_EXTRA, "frecps h scalar"},
    {0x1E684020, K_FP1, "frint32z"}, {0x1E69C020, K_FP1, "frint64x"},
    {0x2E42EC20, K_UNIMPL, "bfmmla Q0 reserved"},
    {0x0E82A420, K_UNIMPL, "smmla Q0 reserved"},
    {0x0E428420, K_UNIMPL, "sqrdmlah U0 reserved"},
    {0x4E200820, K_SIMD_2MISC, "rev64"}, {0x6E200820, K_SIMD_2MISC, "rev32 vec"},
    {0x4E602820, K_SIMD_2MISC, "saddlp"}, {0x4EA04820, K_SIMD_2MISC, "cls vec"},
    {0x4E205820, K_SIMD_2MISC, "cnt"}, {0x6E205820, K_SIMD_2MISC, "mvn"},
    {0x4EA09820, K_SIMD_2MISC, "cmeq #0"}, {0x0E616820, K_SIMD_2MISC, "fcvtn"},
    {0x0E617820, K_SIMD_2MISC, "fcvtl"}, {0x4E218820, K_SIMD_2MISC, "frintn vec"},
    {0x6EA1F820, K_SIMD_2MISC, "fsqrt vec"}, {0x4E21D820, K_SIMD_2MISC, "scvtf vec"},
    {0x4EA1B820, K_SIMD_2MISC, "fcvtzs vec"}, {0x4EA0D820, K_SIMD_2MISC, "fcmeq #0.0"},
    /* Crypto (Phase 3): AES/SHA1/SHA256/SHA512/SHA3 valid;
     * SM3/SM4 and reserved opc neighbours trap. */
    {0x4E284820, K_SIMD_CRYPTO, "aese"}, {0x4E285820, K_SIMD_CRYPTO, "aesd"},
    {0x4E286820, K_SIMD_CRYPTO, "aesmc"}, {0x4E287820, K_SIMD_CRYPTO, "aesimc"},
    {0x5E280820, K_SIMD_CRYPTO, "sha1h"}, {0x5E281820, K_SIMD_CRYPTO, "sha1su1"},
    {0x5E282820, K_SIMD_CRYPTO, "sha256su0"},
    {0x5E020020, K_SIMD_CRYPTO, "sha1c"}, {0x5E021020, K_SIMD_CRYPTO, "sha1p"},
    {0x5E022020, K_SIMD_CRYPTO, "sha1m"}, {0x5E023020, K_SIMD_CRYPTO, "sha1su0"},
    {0x5E024020, K_SIMD_CRYPTO, "sha256h"}, {0x5E025020, K_SIMD_CRYPTO, "sha256h2"},
    {0x5E026020, K_SIMD_CRYPTO, "sha256su1"},
    {0xCE628020, K_SIMD_CRYPTO, "sha512h"}, {0xCE628420, K_SIMD_CRYPTO, "sha512h2"},
    {0xCE628820, K_SIMD_CRYPTO, "sha512su1"}, {0xCE628C20, K_SIMD_CRYPTO, "rax1"},
    {0xCEC08020, K_SIMD_CRYPTO, "sha512su0"},
    {0xCE020C20, K_SIMD_CRYPTO, "eor3"}, {0xCE220C20, K_SIMD_CRYPTO, "bcax"},
    {0xCE821C20, K_SIMD_CRYPTO, "xar"},
    {0xCE420C20, K_UNIMPL, "sm3ss1 traps"}, {0xCE428020, K_UNIMPL, "sm3tt1a traps"},
    {0xCEC08420, K_UNIMPL, "sm4e traps"}, {0xCE62C820, K_UNIMPL, "sm4ekey traps"},
    {0x4E283820, K_UNIMPL, "aes opc3 reserved"}, /* opc[15:12]=3 */
    {0x5E027020, K_UNIMPL, "sha opc7 reserved"},
    {0x4F235420, K_SIMD_SHIFTIMM, "shl vec"}, {0x4F3D0420, K_SIMD_SHIFTIMM, "sshr"},
    {0x6F3D4420, K_SIMD_SHIFTIMM, "sri"}, {0x6F235420, K_SIMD_SHIFTIMM, "sli"},
    {0x0E212820, K_SIMD_SHIFTIMM, "xtn"}, {0x4E212820, K_SIMD_SHIFTIMM, "xtn2"},
    {0x0E214820, K_SIMD_SHIFTIMM, "sqxtn"}, {0x2E213820, K_SIMD_SHIFTIMM, "shll"},
    {0x0F20A420, K_SIMD_SHIFTIMM, "sxtl"}, {0x2F23A420, K_SIMD_SHIFTIMM, "ushll"},
    {0x0F0C8C20, K_SIMD_SHIFTIMM, "rshrn"}, {0x4F3CE420, K_SIMD_SHIFTIMM, "scvtf fixed vec"},
    {0x4E31B820, K_SIMD_ACROSS, "addv"}, {0x4E30A820, K_SIMD_ACROSS, "smaxv"},
    {0x6E30F820, K_SIMD_ACROSS, "fmaxv"}, {0x4EB03820, K_SIMD_ACROSS, "saddlv"},
    /* B1/B7 across-lanes: min/nminv/pairwise-D valid, reserved traps */
    {0x4E31A802, K_SIMD_ACROSS, "sminv b2,v0.16b"},
    {0x6E31A802, K_SIMD_ACROSS, "uminv b2,v0.16b"},
    {0x6EB0F802, K_SIMD_ACROSS, "fminv s2,v0.4s"},
    {0x6E30C802, K_SIMD_ACROSS, "fmaxnmv s2,v0.4s"},
    {0x6EB0C802, K_SIMD_ACROSS, "fminnmv s2,v0.4s"},
    {0x7E70D802, K_SIMD_ACROSS, "faddp d2,v0.2d"},
    {0x7E70F802, K_SIMD_ACROSS, "fmaxp d2,v0.2d"},
    {0x7EF0F802, K_SIMD_ACROSS, "fminp d2,v0.2d"},
    {0x7EB0F802, K_SIMD_ACROSS, "fminp s2,v0.2s"},
    {0x2E30F802, K_UNIMPL, "fmaxv Q=0 reserved traps"},
    {0x4EF1B802, K_UNIMPL, "addv size3 reserved traps"},
    {0x4EF0A802, K_UNIMPL, "smaxv size3 reserved traps"},
    {0x4EF03802, K_UNIMPL, "saddlv size3 reserved traps"},
    {0x4E30B802, K_UNIMPL, "across opc11 reserved traps"},
    {0x0EB1B802, K_UNIMPL, "addv 2s reserved traps"},
    /* B2 fixed-point scale any fbits */
    {0x1E03EC00, K_FP_CONVERT, "ucvtf s0,w0,#5"},
    {0x9E58F400, K_FP_CONVERT, "fcvtzs x0,d0,#3"},
    /* B3 by-element opc3/4/7/10/11 */
    {0x6FA14002, K_SIMD_BYELEM, "mls v2.4s,v0.4s,v1.s[1]"},
    {0x0FA23020, K_SIMD_BYELEM, "sqdmlal by-elem"},
    {0x0FA27020, K_SIMD_BYELEM, "sqdmlsl by-elem"},
    {0x0FA2A020, K_SIMD_BYELEM, "smull by-elem"},
    {0x0FA2B020, K_SIMD_BYELEM, "sqdmull by-elem"},
    /* B5 fcvtmu vector */
    {0x6E21B801, K_SIMD_2MISC, "fcvtmu v1.4s,v0.4s"},
    {0x6E605820, K_SIMD_2MISC, "rbit v0.16b,v1.16b"},
    /* B6 ins element src lane 0 is copy, not dup */
    {0x6E180460, K_SIMD_COPY, "ins v0.d[1],v3.d[0]"},
    {0x6E0C0461, K_SIMD_COPY, "ins v1.s[1],v3.s[0]"},
    {0x4E040C20, K_SIMD_COPY, "dup gp s"}, {0x4E080C20, K_SIMD_COPY, "dup gp d"},
    {0x4E140420, K_SIMD_COPY, "dup elem"}, {0x5E180420, K_SIMD_COPY, "dup scalar d"},
    {0x4E0C1C20, K_SIMD_COPY, "ins gp"}, {0x6E0C6440, K_SIMD_COPY, "ins elem"},
    {0x0E143C20, K_SIMD_COPY, "umov s"}, {0x4E183C20, K_SIMD_COPY, "umov d"},
    {0x0E072C20, K_SIMD_COPY, "smov b"}, {0x4E142C20, K_SIMD_COPY, "smov s x"},
    {0x6E022820, K_SIMD_EXT, "ext"},
    {0x4E823820, K_SIMD_PERMUTE, "zip1"}, {0x4E827820, K_SIMD_PERMUTE, "zip2"},
    {0x4E821820, K_SIMD_PERMUTE, "uzp1"}, {0x4E822820, K_SIMD_PERMUTE, "trn1"},
    {0x0E620020, K_SIMD_3DIFF, "saddl"}, {0x2EA20020, K_SIMD_3DIFF, "uaddl"},
    {0x0E62C020, K_SIMD_3DIFF, "smull"}, {0x0E628020, K_SIMD_3DIFF, "smlal"},
    {0x0E624020, K_SIMD_3DIFF, "addhn"}, {0x0EE2E020, K_SIMD_3DIFF, "pmull"},
    {0x0E621020, K_SIMD_3DIFF, "saddw"}, {0x0E623020, K_SIMD_3DIFF, "ssubw"},
    {0x0E227020, K_SIMD_3DIFF, "sabdl"}, {0x0E225020, K_SIMD_3DIFF, "sabal"},
    {0x4FA21020, K_SIMD_BYELEM, "fmla elem"}, {0x4FA29020, K_SIMD_BYELEM, "fmul elem"},
    {0x4FA28020, K_SIMD_BYELEM, "mul elem"}, {0x6FA20020, K_SIMD_BYELEM, "mla elem"},
    {0x5EE28420, K_SIMD_3SAME, "add d scalar"}, {0x5E22DC20, K_SIMD_3SAME, "fmulx s scalar"},
    {0x5EE0B820, K_SIMD_2MISC, "abs d scalar"},
    {0x5F435420, K_SIMD_SHIFTIMM, "shl d scalar"},
    {0x5EA14820, K_SIMD_SHIFTIMM, "sqxtn scalar"},
    {0x5FA21020, K_SIMD_BYELEM, "fmla s elem scalar"},
    /* Coverage gaps 2026-12-23 (build 10): TBL/TBX, FCCMP/FCCMPE,
     * scalar FCVT FP->int-in-FP-reg, MVNI MSL. Encodings verified
     * against clang assembler (armv8-a, +fp16 for H forms). */
    {0x0E010080, K_SIMD_PERMUTE, "tbl v0.8b,{v4.16b},v1.8b"},
    {0x4E010080, K_SIMD_PERMUTE, "tbl v0.16b,{v4.16b},v1.16b"},
    {0x4E012080, K_SIMD_PERMUTE, "tbl v0.16b,{v4.16b-v5.16b},v1.16b"},
    {0x4E0263C0, K_SIMD_PERMUTE, "tbl 4 regs wrap v30-v1"},
    {0x0E017080, K_SIMD_PERMUTE, "tbx v0.8b,{v4.16b-v7.16b},v1.8b"},
    {0x4E015080, K_SIMD_PERMUTE, "tbx v0.16b,{v4.16b-v6.16b},v1.16b"},
    {0x0E410080, K_UNIMPL, "tbl size!=0 reserved traps"},
    {0x4EC10080, K_UNIMPL, "tbl size=3 reserved traps"},
    {0x1E220425, K_FP_CMP, "fccmp s1,s2,#5,eq"},
    {0x1E221435, K_FP_CMP, "fccmpe s1,s2,#5,ne"},
    {0x1E620420, K_FP_CMP, "fccmp d1,d2,#0,eq"},
    {0x1E62E43F, K_FP_CMP, "fccmpe d1,d2,#15,al"},
    {0x1EE24429, K_FP_CMP, "fccmp h1,h2,#9,mi"},
    {0x1EE25439, K_FP_CMP, "fccmpe h1,h2,#9,pl"},
    {0x1EA20425, K_UNIMPL, "fccmp type=2 reserved traps"},
    {0x5EE1B820, K_SIMD_2MISC, "fcvtzs d0,d1"},
    {0x7EE1B820, K_SIMD_2MISC, "fcvtzu d0,d1"},
    {0x5EA1B820, K_SIMD_2MISC, "fcvtzs s0,s1"},
    {0x7EA1B820, K_SIMD_2MISC, "fcvtzu s0,s1"},
    {0x5E21A820, K_SIMD_2MISC, "fcvtns s0,s1"},
    {0x7E61A820, K_SIMD_2MISC, "fcvtnu d0,d1"},
    {0x5EE1A820, K_SIMD_2MISC, "fcvtps d0,d1"},
    {0x7EA1A820, K_SIMD_2MISC, "fcvtpu s0,s1"},
    {0x5E61B820, K_SIMD_2MISC, "fcvtms d0,d1"},
    {0x7E21B820, K_SIMD_2MISC, "fcvtmu s0,s1"},
    {0x5E21C820, K_SIMD_2MISC, "fcvtas s0,s1"},
    {0x7E61C820, K_SIMD_2MISC, "fcvtau d0,d1"},
    {0x5EF9B820, K_SIMD_2MISC, "fcvtzs h0,h1"},
    {0x7E79C820, K_SIMD_2MISC, "fcvtau h0,h1"},
    {0x4E21C801, K_SIMD_2MISC, "fcvtas v1.4s,v0.4s"},
    {0x6E61C801, K_SIMD_2MISC, "fcvtau v1.2d,v0.2d"},
    {0x5EA1C820, K_UNIMPL, "fcvtas scalar size2 reserved traps"},
    {0x5EE1C820, K_UNIMPL, "fcvtas scalar size3 reserved traps"},
    {0x2F00C5E3, K_SIMD_MODIMM, "mvni v3.2s,#0xf,msl #8"},
    {0x6F00D5E3, K_SIMD_MODIMM, "mvni v3.4s,#0xf,msl #16"},
    {0x0F00C5E3, K_SIMD_MODIMM, "movi v3.2s,#0xf,msl #8"},
    /* Invalid / reserved encodings must trap, never emit. */
    {0x00000000, K_UNIMPL, "udf"}, {0x00001234, K_UNIMPL, "udf imm"},
    {0xFFFFFFFF, K_UNIMPL, "all ones"},
    {0x12800000, K_MOVE_WIDE, "movn w0 #0 (valid)"},
    {0xD2800000, K_MOVE_WIDE, "movz x0 #0 (valid)"},
};

static void test_decode(void) {
    for (size_t i = 0; i < sizeof vec / sizeof vec[0]; i++) {
        dbt_decoded d;
        dbt_decode(vec[i].w, 0x1000, &d);
        CHECK(d.kind == vec[i].k, "decode %s (%08x): kind %d != %d",
              vec[i].asm_, vec[i].w, d.kind, vec[i].k);
    }
    /* Invalid logical immediate: and x0,x1,#0 pattern (imms=63,N=1) */
    dbt_decoded d;
    dbt_decode(0x9240FC20, 0x1000, &d);
    CHECK(d.kind == K_UNIMPL, "invalid logical imm traps, got %d", d.kind);
    /* W shift amount >= 32: add w0,w1,w2,lsl #40 */
    dbt_decode(0x0B02A820, 0x1000, &d);
    CHECK(d.kind == K_UNIMPL, "w shift>=32 traps, got %d", d.kind);
    /* Branch target computation */
    dbt_decode(0x14000002, 0x1000, &d); /* b +8 */
    CHECK(d.target == 0x1008, "b target %llx", (unsigned long long)d.target);
    dbt_decode(0x17FFFFFE, 0x1000, &d); /* b -8 */
    CHECK(d.target == 0xFF8, "b back target %llx", (unsigned long long)d.target);
    dbt_decode(0x54000060, 0x1000, &d); /* b.eq +12 */
    CHECK(d.target == 0x100C && d.nzcv_use, "b.eq target/use");
    /* NZCV classification */
    dbt_decode(0xB1004020, 0x1000, &d); /* adds */
    CHECK(d.nzcv_def && !d.nzcv_use, "adds def");
    dbt_decode(0x9A020020, 0x1000, &d); /* adc */
    CHECK(d.nzcv_use && !d.nzcv_def, "adc use");
    dbt_decode(0xFA410005, 0x1000, &d); /* ccmp */
    CHECK(d.nzcv_use && d.nzcv_def, "ccmp use+def");
    dbt_decode(0x1E212000, 0x1000, &d); /* fcmp */
    CHECK(d.nzcv_def, "fcmp def");
    dbt_decode(0x1E620420, 0x1000, &d); /* fccmp d1,d2,#0,eq */
    CHECK(d.nzcv_use && d.nzcv_def, "fccmp use+def");
}

/* ---- emitter checks with a fake ctx ---- */
#define GUEST_BASE 0x10000000ull
#define GUEST_SIZE (1u << 20)
static uint8_t guest_mem[GUEST_SIZE];
static uint8_t code_cache[1 << 20];

static dbt_ctx *make_ctx(void) {
    memset(guest_mem, 0, sizeof guest_mem);
    dbt_config cfg = {0};
    cfg.guest_mem = guest_mem;
    cfg.guest_base = GUEST_BASE;
    cfg.guest_size = GUEST_SIZE;
    cfg.code_cache = code_cache;
    cfg.code_cache_size = sizeof code_cache;
    return dbt_create(&cfg);
}
static void put_insns(uint64_t pc, const uint32_t *insns, int n) {
    memcpy(guest_mem + (pc - GUEST_BASE), insns, n * 4);
}
static bool buf_contains(dbt_ctx *ctx, const dbt_emit_result *r, uint32_t w) {
    for (size_t i = 0; i < r->host_words; i++)
        if (ctx->emit_buf[i] == w) return true;
    return false;
}
static int count_word(dbt_ctx *ctx, const dbt_emit_result *r, uint32_t w) {
    int n = 0;
    for (size_t i = 0; i < r->host_words; i++)
        if (ctx->emit_buf[i] == w) n++;
    return n;
}
/* ldr x<host>,[x19,#OFF_X(g)] -- state-slot spill load. */
static uint32_t state_ldr(int g, int host) {
    return 0xF9400000u | ((OFF_X(g) / 8) << 10) | (19 << 5) | (uint32_t)host;
}

static void test_emit(void) {
    dbt_ctx *ctx = make_ctx();
    CHECK(ctx != NULL, "ctx create");
    dbt_emit_result r;

    /* add x0,x1,x2 ; ret  -> add x23,x24,x25 first */
    uint32_t prog1[] = {0x8B020020, 0xD65F03C0};
    put_insns(GUEST_BASE, prog1, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(ctx->emit_buf[0] == (0x8B000000u | (25 << 16) | (24 << 5) | 23),
          "pinned add word %08x", ctx->emit_buf[0]);
    CHECK(r.guest_insns == 2 && r.n_exits == 0, "ret block shape");

    /* csdb; ret -> host csdb word present, not dropped to nop */
    uint32_t prog_csdb[] = {0xD503229F, 0xD65F03C0};
    put_insns(GUEST_BASE, prog_csdb, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0xD503229Fu), "csdb emitted to host");

    /* add x6,x7,x8 ; ret -> pinned: add x0,x1,x2, no state traffic */
    uint32_t prog2[] = {0x8B0800E6, 0xD65F03C0}; /* add x6,x7,x8 */
    put_insns(GUEST_BASE, prog2, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(ctx->emit_buf[0] == (0x8B000000u | (2 << 16) | (1 << 5) | 0),
          "pinned x6-x8 add %08x", ctx->emit_buf[0]);
    CHECK(!buf_contains(ctx, &r,
          0xF9400000u | ((OFF_X(7) / 8) << 10) | (19 << 5) | 9),
          "no state load x7 (pinned)");
    /* add x14,x15,x16 ; ret -> state regs via scratches */
    uint32_t prog2b[] = {0x8B1001EE, 0xD65F03C0}; /* add x14,x15,x16 */
    put_insns(GUEST_BASE, prog2b, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(ctx->emit_buf[0] == (0xF9400000u | ((OFF_X(15) / 8) << 10) | (19 << 5) | 9),
          "state load x15 %08x", ctx->emit_buf[0]);
    CHECK(ctx->emit_buf[3] == (0xF9000000u | ((OFF_X(14) / 8) << 10) | (19 << 5) | 11),
          "state store x14 %08x", ctx->emit_buf[3]);
    /* bl +8: guest x30 pinned in host x30, no state store */
    uint32_t prog2c[] = {0x94000002, 0xD503201F, 0xD65F03C0};
    put_insns(GUEST_BASE, prog2c, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(!buf_contains(ctx, &r,
          0xF9000000u | ((OFF_X(30) / 8) << 10) | (19 << 5) | 16),
          "bl does not store x30 to state (pinned)");

    /* add x0,sp,#16 -> load sp, add pinned. add sp,x0,#16 -> store sp */
    uint32_t prog3[] = {0x910043E0, 0x9100401F, 0xD65F03C0};
    put_insns(GUEST_BASE, prog3, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    /* Build 8: SP used twice -> intra-block cache slot x11:
     * one lazy load, commit store before ret. */
    CHECK(buf_contains(ctx, &r, 0xF9400000u | ((OFF_SP / 8) << 10) | (19 << 5) | 11),
          "sp cache load present");
    CHECK(buf_contains(ctx, &r, 0xF9000000u | ((OFF_SP / 8) << 10) | (19 << 5) | 11),
          "sp cache commit present");

    /* ldr x0,[x1,#16]: bounds check sequence + NZCV save/restore */
    uint32_t prog4[] = {0xF9400820, 0xD65F03C0};
    put_insns(GUEST_BASE, prog4, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0xD53B4211u), "mrs nzcv,x17 save present");
    CHECK(buf_contains(ctx, &r, 0xCB1601AFu), "sub x15,x13,x22 present");
    CHECK(buf_contains(ctx, &r, 0xEB1501FFu), "cmp x15,x21 present (build7 cmp-form)");
    /* Build 8 R2: register-offset host addressing, no add x14. */
    CHECK(!buf_contains(ctx, &r, 0x8B1401AEu), "no add x14,x13,x20");
    CHECK(buf_contains(ctx, &r, 0xF87469B7u), "ldr x23,[x13,x20] present");
    CHECK(buf_contains(ctx, &r, 0xD51B4211u), "msr nzcv,x17 restore present");

    /* cmp x0,#0; ldr x1,[x2]; b.eq +8; ret -- flags live across load:
     * save before bounds, restore before b.eq. */
    uint32_t prog5[] = {0xF100001F, 0xF9400041, 0x54000040, 0xD65F03C0};
    put_insns(GUEST_BASE, prog5, 4);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    /* Build 8 fallthrough merging: ret merged in, one taken exit. */
    CHECK(r.n_exits == 1 && r.guest_insns == 4,
          "b.eq merged one exit, got exits=%d guest=%d",
          r.n_exits, r.guest_insns);
    CHECK(buf_contains(ctx, &r, 0xD53B4211u), "nzcv save across load");
    /* b.eq word in body must target taken stub (offset > 0) */
    bool found_beq = false;
    for (size_t i = 0; i < r.host_words; i++)
        if ((ctx->emit_buf[i] & 0xFF00001Fu) == 0x54000000u) found_beq = true;
    CHECK(found_beq, "host b.eq emitted");

    /* cmp;ldr;str;b.eq: lazy NZCV restore -- exactly one msr in the
     * body path (before b.eq) plus one per pending stub. The str
     * reuses the ldr's proven range (same base+offset), so it has
     * no bounds-fault stub, only its SMC stub: 3 msr total. Eager
     * restore after each mem op + no range proof would emit 5.
     * One mrs save total. */
    uint32_t prog5b[] = {0xF100001F, 0xF9400041, 0xF9000041,
                         0x54000040, 0xD65F03C0};
    put_insns(GUEST_BASE, prog5b, 5);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    int n_msr = 0, n_mrs = 0;
    for (size_t i = 0; i < r.host_words; i++) {
        if (ctx->emit_buf[i] == 0xD51B4211u) n_msr++;
        if (ctx->emit_buf[i] == 0xD53B4211u) n_mrs++;
    }
    CHECK(n_msr == 3, "lazy nzcv restore msr count %d != 3", n_msr);
    CHECK(n_mrs == 1, "nzcv save mrs count %d != 1", n_mrs);

    /* str x0,[x1]: flag-free SMC check (ldur span-end, sub, tbnz) */
    uint32_t prog6[] = {0xF9000020, 0xD65F03C0};
    put_insns(GUEST_BASE, prog6, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0xF85A8270u),
          "smc ldur x16,[x19,#-88] present");
    CHECK(r.stat_smc_checks == 1 && r.stat_mem_checks == 1,
          "profile counters mem=%u smc=%u", r.stat_mem_checks,
          r.stat_smc_checks);
    /* Build 14: SMC sub is x16,x13,x16 (absolute span end), not the
     * old offset form sub x16,x15,x16. */
    CHECK(buf_contains(ctx, &r, 0xCB1001B0u),
          "smc sub x16,x13,x16 present");
    CHECK(!buf_contains(ctx, &r, 0xCB1001F0u),
          "no smc sub x16,x15,x16");

    /* Build 14 V6: adr x1,+256; and x2,x0,#0xff;
     * ldr x3,[x1,x2,lsl#3]; ret -- masked index range fits the
     * window from the const base, so no bounds check. */
    uint32_t prog6b[] = {0x10000801, 0x92401C02, 0xF8627823,
                         0xD65F03C0};
    put_insns(GUEST_BASE, prog6b, 4);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_mem_checks == 0 && r.stat_mem_proven >= 1,
          "v6 masked-index proof checks=%u proven=%u",
          r.stat_mem_checks, r.stat_mem_proven);
    /* Same with sxtw index (sign bit known zero via AND). */
    uint32_t prog6c[] = {0x10000801, 0x92401C02, 0xF862D823,
                         0xD65F03C0};
    put_insns(GUEST_BASE, prog6c, 4);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_mem_checks == 0 && r.stat_mem_proven >= 1,
          "v6 sxtw masked-index proof checks=%u proven=%u",
          r.stat_mem_checks, r.stat_mem_proven);
    /* Index rewritten after the AND: proof must not survive. */
    uint32_t prog6d[] = {0x10000801, 0x92401C02, 0x91000442,
                         0xF8627823, 0xD65F03C0};
    put_insns(GUEST_BASE, prog6d, 5);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_mem_checks == 1,
          "v6 proof invalidated by index write checks=%u",
          r.stat_mem_checks);
    /* Mask too wide for the window (and x2,x0,#0xffffff):
     * bounds check stays. */
    uint32_t prog6e[] = {0x10000801, 0x92405C02, 0xF8627823,
                         0xD65F03C0};
    put_insns(GUEST_BASE, prog6e, 4);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_mem_checks == 1,
          "v6 wide mask keeps check checks=%u", r.stat_mem_checks);

    /* b +8: one exit, patch word is nop, target recorded */
    uint32_t prog7[] = {0x14000002, 0xD503201F, 0xD65F03C0};
    put_insns(GUEST_BASE, prog7, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.n_exits == 1 && r.exits[0].target == GUEST_BASE + 8,
          "direct exit target");
    CHECK(ctx->emit_buf[r.exits[0].patch_word_off] == 0xD503201Fu,
          "patch word starts as nop");
    /* Owner store after patch word: str x16,[x19,#OFF_FAULT] records
     * the owning block pc for the dispatcher (chain-owner fix). */
    CHECK(buf_contains(ctx, &r,
          0xF9000000u | ((OFF_FAULT / 8) << 10) | (19 << 5) | 16),
          "direct stub stores owner pc to fault_addr");

    /* ret (build 7 PIC): inline budget + ldr/eor/cbnz/b PIC check,
     * demoted icache stub (hash eor from x30, ubfm, ldur, ldp,
     * plain-tag eor, br x14), all flag-free. */
    uint32_t prog7b[] = {0xD65F03C0};
    put_insns(GUEST_BASE, prog7b, 1);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0xCA400000u | (30u<<16) | (14u<<10) | (30u<<5) | 15u), "icache hash eor x15,x30,x30,lsr#14 present");
    CHECK(buf_contains(ctx, &r, 0xD34235EFu), "icache ubfm present");
    CHECK(buf_contains(ctx, &r, 0xF85D0270u),
          "icache base ldur x16,[x19,#-48] present");
    CHECK(buf_contains(ctx, &r, 0xA94039F0u), "icache ldp tag/host present");
    CHECK(!buf_contains(ctx, &r, 0xB24001AFu), "no pc|1 orr (plain exact tag)");
    CHECK(r.pic_lit_off[0] >= 0 && r.pic_branch_off[0] >= 0 &&
          r.pic_lit_off[1] > r.pic_lit_off[0] &&
          r.pic_branch_off[1] > r.pic_branch_off[0],
          "bimorphic PIC slots emitted");
    CHECK(ctx->emit_buf[r.pic_lit_off[0]] == 0 &&
          ctx->emit_buf[r.pic_lit_off[0] + 1] == 0 &&
          ctx->emit_buf[r.pic_lit_off[1]] == 0 &&
          ctx->emit_buf[r.pic_lit_off[1] + 1] == 0,
          "PIC tag lits 0 uninstalled");
    /* Slot layout: ldr/eor/cbnz/b x2 contiguous after budget words;
     * slot-0 cbnz targets slot-1 ldr, slot-1 cbnz targets miss. */
    CHECK(r.pic_branch_off[1] == r.pic_branch_off[0] + 4,
          "PIC slot 1 follows slot 0");
    {
        uint32_t cbnz0 = ctx->emit_buf[r.pic_branch_off[0] - 1];
        int off0 = (int)((cbnz0 >> 5) & 0x7FFFF);
        if (off0 & 0x40000) off0 -= 0x80000;
        CHECK(r.pic_branch_off[0] - 1 + off0 == r.pic_branch_off[0] + 1,
              "PIC slot-0 cbnz -> slot-1 check");
    }
    CHECK(buf_contains(ctx, &r, 0xD61F01C0u), "icache hit br x14 present");
    CHECK(buf_contains(ctx, &r, 0xD1000508u),
          "indirect stub budget sub x8,x8,#1 present");

    /* EL1 PIC (2026-12-23): sys ret/blr/br emit bimorphic PIC with
     * slot-1 miss falling through to the inline class-checked
     * icache (hash eor right after slot-1 patch branch), plus the
     * demoted icache stub. Arming is dispatcher-side, high-VA only. */
    {
        ctx->cfg.system_mode = true;
        ctx->emit_host_ptr = guest_mem;
        ctx->emit_el = 1;
        uint32_t prog_sys[] = {0xD61F03C0}; /* br x30 */
        put_insns(GUEST_BASE, prog_sys, 1);
        dbt_emit_block(ctx, GUEST_BASE, &r);
        CHECK(r.pic_lit_off[0] >= 0 && r.pic_branch_off[1] ==
              r.pic_branch_off[0] + 4, "sys br PIC slots emitted");
        uint32_t cbnz1 = ctx->emit_buf[r.pic_branch_off[1] - 1];
        int off1 = (int)((cbnz1 >> 5) & 0x7FFFF);
        if (off1 & 0x40000) off1 -= 0x80000;
        CHECK(r.pic_branch_off[1] - 1 + off1 ==
              r.pic_branch_off[1] + 1,
              "sys PIC slot-1 cbnz -> inline icache check");
        CHECK(ctx->emit_buf[r.pic_branch_off[1] + 1] ==
              (0xCA400000u | (30u<<16) | (14u<<10) | (30u<<5) | 15u),
              "sys inline icache hash follows PIC slots");
        CHECK(r.pic_icache_off > r.pic_branch_off[1],
              "sys demoted icache stub emitted");
        /* iter6: sys icache is 131072 entries -> ubfm #2,#18
         * (17-bit index), never the EL0 #2,#13 form. */
        CHECK(buf_contains(ctx, &r, 0xD34249EFu),
              "sys icache ubfm 17-bit present");
        CHECK(!buf_contains(ctx, &r, 0xD34235EFu),
              "sys icache has no EL0 ubfm");
        /* iter7b 4-way: way-1 ldp at set+32, way-3 ldp at
         * set+96 present, set stride lsl #7 in the add. */
        CHECK(buf_contains(ctx, &r,
              0xA9400000u | (4u<<15) | (14u<<10) | (15u<<5) | 16u),
              "sys icache way-1 ldp present");
        CHECK(buf_contains(ctx, &r,
              0xA9400000u | (12u<<15) | (14u<<10) | (15u<<5) | 16u),
              "sys icache way-3 ldp present");
        CHECK(buf_contains(ctx, &r,
              0x8B000000u | (15u<<16) | (7u<<10) | (16u<<5) | 15u),
              "sys icache set stride lsl7 present");
        /* iter5: TLB is 32768 entries -> and x15,x16,#32767
         * (imms 14) in the sys mem prologue, never #4095. */
        {
            uint64_t sctlr_save = ctx->state->sys.sctlr_el1;
            ctx->state->sys.sctlr_el1 |= 1; /* MMU on */
            uint32_t prog_sys_ld[] = {0xF9400020, 0xD65F03C0};
            put_insns(GUEST_BASE, prog_sys_ld, 2); /* ldr x0,[x1]; ret */
            dbt_emit_block(ctx, GUEST_BASE, &r);
            CHECK(buf_contains(ctx, &r, 0x92403A0Fu),
                  "sys TLB and #32767 present");
            CHECK(!buf_contains(ctx, &r, 0x92402E0Fu),
                  "sys TLB has no and #4095");
            ctx->state->sys.sctlr_el1 = sctlr_save;
        }
        ctx->cfg.system_mode = false;
        ctx->emit_host_ptr = NULL;
        ctx->emit_el = 0;
    }
    CHECK(!buf_contains(ctx, &r,
          0xF9400000u | ((OFF_BUDGET / 8) << 10) | (19 << 5) | 16),
          "indirect stub has no budget state load (x8 counter)");

    /* Loop block: back-edge exit has budget check in x8 */
    uint32_t prog8[] = {0x91000400, 0x17FFFFFF}; /* add x0,x0,#1; b -4 */
    put_insns(GUEST_BASE, prog8, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0xD1000508u),
          "budget sub x8 in back-edge stub");

    /* movz+movk sequence folds to one constant materialization:
     * movz x14,#1 ; movk x14,#2,lsl#16 -> movz x9,#1; movk x9,#2;
     * str x14, with no preload of the old dest. */
    uint32_t prog9[] = {0xD280002E, 0xF2A0004E, 0xD65F03C0};
    put_insns(GUEST_BASE, prog9, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    /* Build 8: x14 used twice -> cache slot x11. */
    CHECK(buf_contains(ctx, &r, 0xD280002Bu), "folded movz x11,#1 (cache slot)");
    CHECK(buf_contains(ctx, &r, 0xF2A0004Bu), "folded movk x11,#2 (cache slot)");
    CHECK(!buf_contains(ctx, &r,
          0xF9400000u | ((OFF_X(14) / 8) << 10) | (19 << 5) | 9),
          "folded movewide does not preload dest x14");
    /* Lone movk on unknown base still preloads (insert semantics) */
    uint32_t prog9b[] = {0xF2A0004E, 0xD65F03C0}; /* movk x14,#2 */
    put_insns(GUEST_BASE, prog9b, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r,
          0xF9400000u | ((OFF_X(14) / 8) << 10) | (19 << 5) | 9),
          "lone movk preloads dest x14");
    /* adrp+add folds + const-base load skips bounds compare:
     * adrp x0, GUEST_BASE page ; add x0,x0,#0x40 ; ldr x1,[x0] ; ret
     * (block at GUEST_BASE, adrp imm 0) */
    uint32_t prog9c[] = {0x90000000, 0x91010000, 0xF9400001, 0xD65F03C0};
    put_insns(GUEST_BASE, prog9c, 4);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(!buf_contains(ctx, &r, 0xEB1001FFu),
          "const-base ldr has no bounds cmp");
    CHECK(!buf_contains(ctx, &r, 0xD53B4211u),
          "const-base ldr does not save NZCV (no clobber)");

    /* dbt_get_config returns the core's copy of the create config */
    CHECK(dbt_get_config(ctx) != NULL &&
          dbt_get_config(ctx)->guest_mem == guest_mem &&
          dbt_get_config(ctx)->guest_base == GUEST_BASE &&
          dbt_get_config(ctx)->guest_size == GUEST_SIZE,
          "dbt_get_config fields");

    /* Regression (memory guest check 8): LDRSW literal must emit
     * size=10/opc=10 (ldrsw x23,[x14] = b98001d7), not size=11/opc=10
     * which is PRFM and never writes the destination.
     * ldrsw x0, +8 ; ret ; .word -12345 */
    uint32_t prog10[] = {0x98000040, 0xD65F03C0, 0xFFFFCFC7};
    put_insns(GUEST_BASE, prog10, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0xB98001D7u),
          "ldrsw literal emits ldrsw x23,[x14]");
    CHECK(!buf_contains(ctx, &r, 0xF98001D7u),
          "ldrsw literal must not emit prfm");

    /* CASP x0,x1,x2,x3,[x4]: pairs snapshot to even scratches, host
     * word is casp x8,x9,x10,x11,[x14] = 48287dca (pinned x23/x25
     * would be odd Rs/Rt encodings). */
    uint32_t prog11[] = {0x48207C82, 0xD65F03C0};
    put_insns(GUEST_BASE, prog11, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0x48287DCAu),
          "casp host word uses even scratch pairs");
    /* Snapshot loads from pinned x23..x26 and commit back to x23/x24 */
    CHECK(buf_contains(ctx, &r, 0xAA1703E8u), "casp snapshot x0->x8");
    CHECK(buf_contains(ctx, &r, 0xAA0803F7u), "casp commit x8->x23");

    /* FMOV v0.4s,#1.5 (cmode=1111): v0 pinned (build 15), host word
     * unchanged, no state load/store of v0 at all. */
    uint32_t prog12[] = {0x4F03F700, 0xD65F03C0};
    put_insns(GUEST_BASE, prog12, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0x4F03F700u),
          "fmov vector imm pinned v0 in place");
    CHECK(!buf_contains(ctx, &r,
          0x3DC00000u | ((OFF_V(0) / 16) << 10) | (19 << 5) | 16),
          "fmov vector imm does not preload dest");
    CHECK(!buf_contains(ctx, &r,
          0x3D800000u | ((OFF_V(0) / 16) << 10) | (19 << 5) | 16),
          "fmov vector imm does not store dest to state");

    /* Build 15 FP pinning: fadd s0,s0,s1 + fmul s1,s1,s2 rename in
     * place (matvec hot loop), zero state v0/v1/v2 traffic. */
    uint32_t prog12b[] = {0x1E212800, 0x1E220821, 0xD65F03C0};
    put_insns(GUEST_BASE, prog12b, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0x1E212800u), "fadd s0 pinned in place");
    CHECK(buf_contains(ctx, &r, 0x1E220821u), "fmul s1 pinned in place");
    for (int gv = 0; gv < 3; gv++) {
        CHECK(!buf_contains(ctx, &r,
              0x3DC00000u | ((OFF_V(gv) / 16) << 10) | (19 << 5) | 16),
              "pinned fadd/fmul no state load");
        CHECK(!buf_contains(ctx, &r,
              0x3D800000u | ((OFF_V(gv) / 16) << 10) | (19 << 5) | 16),
              "pinned fadd/fmul no state store");
    }
    /* Unpinned fadd s8,s8,s9 still goes through state scratches. */
    uint32_t prog12c[] = {0x1E292908, 0xD65F03C0};
    put_insns(GUEST_BASE, prog12c, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r,
          0x3DC00000u | ((OFF_V(8) / 16) << 10) | (19 << 5) | 16),
          "unpinned fadd loads s8 from state");
    CHECK(buf_contains(ctx, &r,
          0x3D800000u | ((OFF_V(8) / 16) << 10) | (19 << 5) | 16),
          "unpinned fadd stores s8 to state");
    /* ldr s1,[x1,x2] pinned: host load dest is s1 itself (reg-offset
     * form [x13,x20]); no state store of v1. */
    uint32_t prog12d[] = {0xBC626821, 0xD65F03C0};
    put_insns(GUEST_BASE, prog12d, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(!buf_contains(ctx, &r,
          0x3D800000u | ((OFF_V(1) / 16) << 10) | (19 << 5) | 16),
          "pinned ldr s1 no state store");
    /* BYELEM mla v0.8h,v1.8h,v9.h[2]: rm=9 unpinned borrows pinned
     * v7 (not rd/rn) with guest v7 synced to + restored from state. */
    uint32_t prog12e[] = {0x6F690020, 0xD65F03C0};
    put_insns(GUEST_BASE, prog12e, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r,
          0x3D800000u | ((OFF_V(7) / 16) << 10) | (19 << 5) | 7),
          "byelem borrow syncs guest v7 to state");
    CHECK(buf_contains(ctx, &r,
          0x3DC00000u | ((OFF_V(7) / 16) << 10) | (19 << 5) | 7),
          "byelem borrow restores guest v7");
    CHECK(buf_contains(ctx, &r, 0x6F670020u),
          "byelem host rm field is borrowed v7");

    /* Regression (gap_bfmlal_elem, build17 gate): BFMLALB/T
     * by-element is a 4-bit-Rm form (size3 opc15 U0, BF16 index
     * M/L/H). Emit must not treat M (bit20) as Rm bit4: odd index
     * with pinned Rm renames in place, host word unchanged. */
    uint32_t prog12f[] = {0x0FD2F020, 0xD65F03C0}; /* bfmlalb v0.4s,v1.8h,v2.h[1] */
    put_insns(GUEST_BASE, prog12f, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0x0FD2F020u),
          "bfmlalb elem odd idx pinned rm in place (M preserved)");
    /* Unpinned Rm v10 (idx5) borrows pinned v7 like other rm4
     * forms; guest v7 synced/restored, M/H index bits preserved. */
    uint32_t prog12g[] = {0x0FDAF820, 0xD65F03C0}; /* bfmlalb v0.4s,v1.8h,v10.h[5] */
    put_insns(GUEST_BASE, prog12g, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r,
          0x3D800000u | ((OFF_V(7) / 16) << 10) | (19 << 5) | 7),
          "bfmlalb elem borrow syncs guest v7 to state");
    CHECK(buf_contains(ctx, &r,
          0x3DC00000u | ((OFF_V(7) / 16) << 10) | (19 << 5) | 7),
          "bfmlalb elem borrow restores guest v7");
    CHECK(buf_contains(ctx, &r, 0x0FD7F820u),
          "bfmlalb elem host rm is borrowed v7, idx5 preserved");
    /* BFMLALT unpinned rd/rn/rm: rn->v16, acc preload rd->v18,
     * rm v10 borrows v7, idx7 (M/L/H) and Q preserved. */
    uint32_t prog12h[] = {0x4FFAFAB4, 0xD65F03C0}; /* bfmlalt v20.4s,v21.8h,v10.h[7] */
    put_insns(GUEST_BASE, prog12h, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0x4FF7FA12u),
          "bfmlalt elem host rn=v16 rm=v7 rd=v18, idx7 preserved");
    CHECK(buf_contains(ctx, &r,
          0x3DC00000u | ((OFF_V(20) / 16) << 10) | (19 << 5) | 18),
          "bfmlalt elem preloads acc v20 into v18");
    CHECK(buf_contains(ctx, &r,
          0x3D800000u | ((OFF_V(20) / 16) << 10) | (19 << 5) | 18),
          "bfmlalt elem commits v18 to guest v20 state");

    /* LD2 {v2.16b,v3.16b},[x1] (simd guest check 12, unmasked once
     * FMOV vector imm landed): host word renames Rt->v16, Rn->x14. */
    uint32_t prog13[] = {0x4C408022, 0xD65F03C0};
    put_insns(GUEST_BASE, prog13, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0x4C4081D0u),
          "ld2 host word Rt=v16 Rn=x14");

    /* LD1 {v2.b}[5],[x1]: lane load preloads pinned dest v2 into
     * scratch v16 by register move (build 15, no state traffic) so
     * the other lanes survive, then host lane load into v16 and
     * move back to pinned v2. */
    uint32_t prog14[] = {0x0D401422, 0xD65F03C0};
    put_insns(GUEST_BASE, prog14, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0x4EA21C50u),
          "ld1 lane preloads pinned dest by mov q16,q2");
    CHECK(buf_contains(ctx, &r, 0x4EB01E02u),
          "ld1 lane commits by mov q2,q16");
    CHECK(buf_contains(ctx, &r, 0x0D4015D0u),
          "ld1 lane host word Rt=v16 Rn=x14");

    /* Host/guest insn ratio for typical blocks (host includes stubs) */
    uint32_t loop[] = {
        0xF1000400, /* cmp x0,#1 */
        0x540000A3, /* b.ls done (+20) */
        0x8B010021, /* add x1,x1,x1? (placeholder arith) */
        0xD1000400, /* sub x0,x0,#1 */
        0x17FFFFFD, /* b loop (-12) */
        0xD65F03C0, /* ret */
    };
    put_insns(GUEST_BASE, loop, 6);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    printf("info: loop-head block guest=%d host=%zu (incl stubs)\n",
           r.guest_insns, r.host_words);
    /* Straight-line pinned DP block ending in ret */
    uint32_t dp[] = {0x8B020020, 0x8B030021, 0xCB040022, 0x9B027C23,
                     0x8A050024, 0xD1000400, 0x91000821, 0xD65F03C0};
    put_insns(GUEST_BASE, dp, 8);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    printf("info: pinned DP block guest=%d host=%zu (incl ret stub)\n",
           r.guest_insns, r.host_words);
    /* Load/store block */
    uint32_t ls[] = {0xF9400820, 0xF9000821, 0xF9400C22, 0xD65F03C0};
    put_insns(GUEST_BASE, ls, 4);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    printf("info: load/store block guest=%d host=%zu (incl stubs)\n",
           r.guest_insns, r.host_words);

    /* Load combining: ldr x0,[x1]; ldr x2,[x1,#8] -> ldp x23,x25,[x14] */
    uint32_t comb[] = {0xF9400020, 0xF9400422, 0xD65F03C0};
    put_insns(GUEST_BASE, comb, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0xA94065D7u), "combined ldp word");
    /* Store combining descending: str x2,[x1,#8]; str x0,[x1] -> stp */
    uint32_t comb2[] = {0xF9000422, 0xF9000020, 0xD65F03C0};
    put_insns(GUEST_BASE, comb2, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0xA90065D7u), "combined stp word");
    /* Non-consecutive offsets do not combine */
    uint32_t comb3[] = {0xF9400020, 0xF9400822, 0xD65F03C0};
    put_insns(GUEST_BASE, comb3, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(!buf_contains(ctx, &r, 0xA94065D7u),
          "gap offsets not combined");
    /* Branch-to-next merging: b +4; add x0,x0,#1; ret is one block */
    uint32_t merge[] = {0x14000001, 0x91000400, 0xD65F03C0};
    put_insns(GUEST_BASE, merge, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.guest_insns == 3 && r.n_exits == 0,
          "b-to-next merged guest=%d exits=%d", r.guest_insns, r.n_exits);
    /* cbz x0,+4; add; ret also merges (both outcomes = next) */
    uint32_t merge2[] = {0xB4000020, 0x91000400, 0xD65F03C0};
    put_insns(GUEST_BASE, merge2, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.guest_insns == 3 && r.n_exits == 0,
          "cbz-to-next merged guest=%d exits=%d", r.guest_insns, r.n_exits);
    /* Forward b.eq exit is direct-chain eligible; back-edge is
     * direct-eligible at emit time but runtime only patches it
     * direct in infinite-budget mode (budget stub otherwise). */
    uint32_t fwd[] = {0xF100001F, 0x54000060, 0xD65F03C0};
    put_insns(GUEST_BASE, fwd, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    /* Merged: fallthrough ret is in-block; taken exit direct-eligible. */
    CHECK(r.n_exits == 1 && r.exits[0].direct_word_off >= 0 &&
          r.exits[0].patch_kind == 2,
          "forward b.eq merged direct-eligible kind=%d",
          r.exits[0].patch_kind);
    uint32_t back[] = {0x91000400, 0xF1000400, 0x54FFFFA1};
    /* add x0,x0,#1; cmp x0,#1; b.ne -12 (back-edge) */
    put_insns(GUEST_BASE, back, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.n_exits == 1 && r.exits[0].direct_word_off >= 0 &&
          r.exits[0].backedge,
          "back-edge b.ne merged direct word + backedge flag");
    /* fib_iter regression (build 8, +88% on device): loop body
     * writes+reads unpinned x14 (intra-block cache slot, dirty at
     * the merged b.ne backedge, ret merged as fallthrough).
     * Deferring the cache commit to the taken stub set
     * cache_dirty_mask, disabling direct chaining, so every
     * iteration paid stub store + budget cbz + chain b. The
     * commit must be inline before the branch and the exit
     * direct-chain eligible. */
    uint32_t fibloop[] = {0x910005CE, /* add x14,x14,#1 */
                          0xCA0E0000, /* eor x0,x0,x14 */
                          0xF100041F, /* cmp x0,#1 */
                          0x54FFFFA1, /* b.ne loop */
                          0xD65F03C0}; /* ret (merged fallthrough) */
    put_insns(GUEST_BASE, fibloop, 5);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.guest_insns == 5 && r.n_exits == 1 &&
          r.exits[0].backedge &&
          r.exits[0].direct_word_off >= 0,
          "fib loop merged backedge direct-eligible guest=%d exits=%d direct=%d",
          r.guest_insns, r.n_exits,
          r.n_exits ? r.exits[0].direct_word_off : -99);
    {
        uint32_t commit = 0xF9000000u | ((OFF_X(14) / 8) << 10) |
                          (19 << 5) | 11; /* str x11,[x19,#x14] */
        int commit_idx = -1;
        for (size_t i = 0; i < r.host_words; i++)
            if (ctx->emit_buf[i] == commit) { commit_idx = (int)i; break; }
        CHECK(commit_idx >= 0 &&
              commit_idx < r.exits[0].direct_word_off,
              "fib loop cache commit inline before backedge idx=%d branch=%d",
              commit_idx, r.exits[0].direct_word_off);
    }
    /* Build 10 self-loop deferral: x14 written before read on
     * re-entry (csel dest, eor source), so dirty-slot commit
     * moves to fallthrough; taken backedge has no commit store. */
    uint32_t fibwf[] = {0x9A81000E, /* csel x14,x0,x1,eq */
                        0xCA0E0000, /* eor x0,x0,x14 */
                        0xF100041F, /* cmp x0,#1 */
                        0x54FFFFA1, /* b.ne loop */
                        0xD65F03C0}; /* ret */
    put_insns(GUEST_BASE, fibwf, 5);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.n_exits == 1 && r.exits[0].direct_word_off >= 0,
          "write-first self-loop direct-eligible");
    {
        uint32_t commit = 0xF9000000u | ((OFF_X(14) / 8) << 10) |
                          (19 << 5) | 11;
        int commit_idx = -1;
        for (size_t i = 0; i < r.host_words; i++)
            if (ctx->emit_buf[i] == commit) { commit_idx = (int)i; break; }
        CHECK(commit_idx > r.exits[0].direct_word_off,
              "write-first commit on fallthrough idx=%d branch=%d",
              commit_idx, r.exits[0].direct_word_off);
    }
    /* Build 11 regression: adjacent dirty cache slots (x19/x20,
     * fib_rec return shape) must commit as two plain str, never
     * one stp to state (build 10 stp commit pairing: fib_rec
     * +53.1% on device, stp->ldr forwarding). */
    uint32_t adj[] = {0x91000673, /* add x19,x19,#1 */
                      0x91000694, /* add x20,x20,#1 */
                      0x91000673, 0x91000694,
                      0xD65F03C0}; /* ret */
    put_insns(GUEST_BASE, adj, 5);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    {
        uint32_t str19 = 0xF9000000u | ((OFF_X(19) / 8) << 10) |
                         (19 << 5) | 11;
        uint32_t str20 = 0xF9000000u | ((OFF_X(20) / 8) << 10) |
                         (19 << 5) | 12;
        uint32_t stp = 0xA9000000u | (((OFF_X(19) / 8) & 0x7F) << 15) |
                       (12 << 10) | (19 << 5) | 11;
        CHECK(buf_contains(ctx, &r, str19) &&
              buf_contains(ctx, &r, str20) &&
              !buf_contains(ctx, &r, stp),
              "adjacent cache commits are plain str, no stp pairing");
    }
    dbt_destroy(ctx);
}

static void test_cache_chain_smc(void) {
    dbt_ctx *ctx = make_ctx();
    /* Block A at base: b +0x1000. Block B at base+0x1000: ret. */
    uint32_t a[] = {0x14000400}; /* b +0x1000 */
    uint32_t b[] = {0xD65F03C0};
    put_insns(GUEST_BASE, a, 1);
    put_insns(GUEST_BASE + 0x1000, b, 1);
    dbt_trap_kind trap;
    dbt_block *ba = dbt_translate_block(ctx, GUEST_BASE, &trap);
    dbt_block *bb = dbt_translate_block(ctx, GUEST_BASE + 0x1000, &trap);
    CHECK(ba && bb, "translate A/B");
    CHECK(dbt_lookup(ctx, GUEST_BASE) == ba, "hash lookup A");
    CHECK(ba->n_exits == 1 && ba->exits[0].target_pc == GUEST_BASE + 0x1000,
          "A exit target");
    uint32_t orig = *ba->exits[0].patch_site;
    CHECK(orig == 0xD503201Fu, "patch site nop before chain");
    CHECK(dbt_chain_exit(ctx, &ba->exits[0], bb), "chain A->B");
    /* Forward b with valid NZCV direct-chains: the body branch word
     * itself is patched to B, stub nop untouched. */
    CHECK(ba->exits[0].direct_site != NULL &&
          ba->exits[0].patched == ba->exits[0].direct_site,
          "direct chain site chosen");
    uint32_t patched = *ba->exits[0].direct_site;
    int64_t off = (int64_t)((uint8_t *)bb->host_code -
                            (uint8_t *)ba->exits[0].direct_site) / 4;
    CHECK(patched == (0x14000000u | ((uint32_t)off & 0x3FFFFFFu)),
          "direct word is b to B (%08x)", patched);
    CHECK(*ba->exits[0].patch_site == orig, "stub nop untouched");
    CHECK(bb->incoming == &ba->exits[0], "incoming list recorded");
    /* Translate filled indirect-cache entries for both blocks. */
    dbt_icache_entry *ea = &ctx->icache[dbt_icache_index(GUEST_BASE)];
    dbt_icache_entry *eb =
        &ctx->icache[dbt_icache_index(GUEST_BASE + 0x1000)];
    CHECK(ea->tag == GUEST_BASE && ea->host_code == ba->host_code,
          "icache entry A filled at translate");
    CHECK(eb->tag == (GUEST_BASE + 0x1000) &&
          eb->host_code == bb->host_code, "icache entry B filled");
    /* SMC invalidate B's page: must unchain A and drop B. */
    dbt_invalidate_range(ctx, GUEST_BASE + 0x1000, 4);
    CHECK(dbt_lookup(ctx, GUEST_BASE + 0x1000) == NULL, "B invalidated");
    CHECK(*ba->exits[0].patch_site == orig, "patch restored after SMC");
    CHECK(*ba->exits[0].direct_site == ba->exits[0].direct_orig,
          "direct branch restored to stub after SMC");
    CHECK(ba->exits[0].target == NULL, "exit unchained");
    CHECK(eb->tag == 0 &&
          eb->host_code == (uint8_t *)&dbt_icache_empty_miss,
          "icache entry B preset-empty on SMC invalidate");
    CHECK(ea->tag == GUEST_BASE, "icache entry A survives SMC of B");
    dbt_stats st;
    dbt_get_stats(ctx, &st);
    CHECK(st.blocks_translated == 2 && st.chain_patches == 1 &&
          st.invalidations == 1, "stats blocks=%llu patches=%llu inv=%llu",
          (unsigned long long)st.blocks_translated,
          (unsigned long long)st.chain_patches,
          (unsigned long long)st.invalidations);
    /* Flush resets cache. */
    dbt_flush_all(ctx);
    CHECK(dbt_lookup(ctx, GUEST_BASE) == NULL, "flush drops A");
    CHECK(ea->tag == 0 &&
          ea->host_code == (uint8_t *)&dbt_icache_empty_miss,
          "flush presets indirect cache empty");
    dbt_get_stats(ctx, &st);
    CHECK(st.code_cache_used == 0 && st.code_cache_flushes == 1,
          "flush stats");
    /* Out-of-range pc traps precisely. */
    dbt_block *bad = dbt_translate_block(ctx, GUEST_BASE - 0x1000, &trap);
    CHECK(bad == NULL && trap == DBT_TRAP_MEM_FAULT, "bad pc mem fault");
    dbt_destroy(ctx);
}

static void print_coverage(void) {
    printf("| Family | Status | Notes |\n|---|---|---|\n");
    for (int i = 0; i < dbt_coverage_count; i++)
        printf("| %s | %s | %s |\n", dbt_coverage[i].family,
               dbt_coverage[i].status, dbt_coverage[i].notes);
}


/* Build 7: CRC check-form regression + NEON idiom templates + PIC. */
static void test_build7(void) {
    dbt_ctx *ctx = make_ctx();
    dbt_emit_result r;
    /* crc loop (bench shape): cmp-form bounds check, no flag-free
     * and-mask sequence (build-6 regression: +37% on device). */
    uint32_t crc[] = {0x38706921,0x91000610,0xf144021f,0x4a110022,
                      0xca010252,0x92401c41,0x9b0c7e52,0xb8617801,
                      0x4a512031,0x54fffee1};
    put_insns(GUEST_BASE, crc, 10);
    ctx->emit_opt_level = 1;
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(!buf_contains(ctx, &r, 0x92689E10u),
          "crc: no flag-free and-mask bounds check");
    CHECK(buf_contains(ctx, &r, 0xEB1501FFu),
          "crc: cmp x15,x21 bounds check present");
    /* Idiom templates at tier 2. */
    ctx->emit_opt_level = 2;
    uint32_t zero[] = {0xf1000610,0x3800163f,0x54ffffc1};
    put_insns(GUEST_BASE, zero, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 1, "idiom zero/fill-byte matched");
    uint32_t copy[] = {0x8b120160,0x8b120122,0x91001231,0xf85f0001,
                       0xeb0e023f,0x91008252,0xf81f0041,0xf85f8001,
                       0xf81f8041,0xf9400001,0xf9000041,0xf9400400,
                       0xf9000440,0x54fffe63};
    put_insns(GUEST_BASE, copy, 14);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 1, "idiom copy matched");
    uint32_t fill[] = {0x8b000d21,0xeb0e001f,0x91001000,0xa9004832,
                       0xa9014832,0x54ffff63};
    put_insns(GUEST_BASE, fill, 6);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 1, "idiom fill-stp matched");
    uint32_t mm[] = {0xb8666887,0xb8666833,0x1b054ce7,0xb8266827,
                     0x910010c6,0xf10c00df,0x54ffff41};
    put_insns(GUEST_BASE, mm, 7);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 1, "idiom matmul matched");
    put_insns(GUEST_BASE, crc, 10);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 1, "idiom crc matched");
    /* Build 8: register-aliasing shapes must NOT match (written
     * reg aliasing an invariant changes semantics under the fast
     * loop; found by tests/idiom_diff.c). wzr pattern/scalar
     * roles remain exact and allowed. */
    uint32_t alias_k1[] = {0xf1000610,0x38001630,0x54ffffc1};
    put_insns(GUEST_BASE, alias_k1, 3); /* strb w16,[x17],#1 P==C */
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 0, "idiom k1 P==C rejected");
    uint32_t alias_k1b[] = {0xf1000610,0x38001631,0x54ffffc1};
    put_insns(GUEST_BASE, alias_k1b, 3); /* strb w17,[x17],#1 P==Ptr */
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 0, "idiom k1 P==Ptr rejected");
    uint32_t alias_k3[] = {0x8b000d29,0xeb0e001f,0x91001000,
                           0xa9004932,0xa9014932,0x54ffff63};
    put_insns(GUEST_BASE, alias_k3, 6); /* add x9,x9,x0,lsl3 T==B */
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 0, "idiom k3 T==B rejected");
    uint32_t alias_k4[] = {0xb8666887,0xb8666827,0x1b051ce7,
                           0xb8266827,0x910010c6,0xf10c00df,
                           0x54ffff41};
    put_insns(GUEST_BASE, alias_k4, 7); /* ldr w7 crow: A==D */
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 0, "idiom k4 A==D rejected");
    uint32_t wzr_k4[] = {0xb8666887,0xb8666833,0x1b1f4ce7,
                         0xb8266827,0x910010c6,0xf10c00df,
                         0x54ffff41};
    put_insns(GUEST_BASE, wzr_k4, 7); /* madd w7,w7,wzr,w19 */
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 1, "idiom k4 S==wzr allowed");
    uint32_t alias_k5[] = {0x38706921,0x91000610,0xf144021f,
                           0x4a110031,0xca010252,0x92401e21,
                           0x9b0c7e52,0xb8617801,0x4a512031,
                           0x54fffee1};
    put_insns(GUEST_BASE, alias_k5, 10); /* eor w17,w1,w17 U==Crc */
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 0, "idiom k5 U==Crc rejected");
    /* Tier 1: no idiom. */
    ctx->emit_opt_level = 1;
    put_insns(GUEST_BASE, zero, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_idiom == 0, "idiom tier-2 only");
    dbt_destroy(ctx);
}

/* Build 12: Tier-1 live values, R4 br budget, leaf template. */
static void test_build12(void) {
    dbt_ctx *ctx = make_ctx();
    dbt_emit_result r;
    ctx->emit_opt_level = 1;

    /* R4: br x16 has no in-code budget sequence; ret keeps it. */
    uint32_t brp[] = {0xD61F0200}; /* br x16 */
    put_insns(GUEST_BASE, brp, 1);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(!buf_contains(ctx, &r, 0xD1000508u),
          "R4 br: no budget sub x8");
    uint32_t retp[] = {0xD65F03C0};
    put_insns(GUEST_BASE, retp, 1);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0xD1000508u),
          "R4 ret: budget sub x8 kept (PIC)");

    /* Extract CSE: and x12,x13,#0xff ; and x16,x13,#0xff ; ret.
     * Second extract deleted, str x6 (pinned x12) to x16 state. */
    uint32_t ext[] = {0x92401DAC, 0x92401DB0, 0xD65F03C0};
    put_insns(GUEST_BASE, ext, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r,
          0xF9000000u | ((OFF_X(16) / 8) << 10) | (19 << 5) | 6),
          "extract CSE str live host to x16");
    CHECK(!buf_contains(ctx, &r, 0x92401DB0u),
          "extract CSE second and deleted");
    /* Invalidation: write src between extracts -> no CSE. */
    uint32_t ext2[] = {0x92401DAC, 0x9100046D, 0x92401DB0,
                       0xD65F03C0}; /* add x13,x3,#1 */
    put_insns(GUEST_BASE, ext2, 4);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0x92401CE9u), /* and x9,x7,#0xff */
          "extract CSE invalidated by src write");

    /* Scratch forwarding: slots taken by x20/x21, x18 uncached;
     * ldr x18,[x0] ; add x1,x1,x18 must not reload x18. */
    uint32_t fwd[] = {0xAA0003F4, 0xAA0003F5, 0x8B150294, 0x8B1402B5,
                      0xF9400012, 0x8B120021, 0xD65F03C0};
    put_insns(GUEST_BASE, fwd, 7);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(!buf_contains(ctx, &r,
          0xF9400000u | ((OFF_X(18) / 8) << 10) | (19 << 5) | 9) &&
          !buf_contains(ctx, &r,
          0xF9400000u | ((OFF_X(18) / 8) << 10) | (19 << 5) | 10),
          "scratch forwarding: no x18 reload");

    /* Addr CSE: ldr x0,[x1,#16] ; str x0,[x1,#16] forms addr once. */
    uint32_t adr[] = {0xF9400820, 0xF9000820, 0xD65F03C0};
    put_insns(GUEST_BASE, adr, 3);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    int n_form = 0;
    for (size_t i = 0; i < r.host_words; i++)
        if (ctx->emit_buf[i] == 0x9100430Du) n_form++; /* add x13,x24,#16 */
    CHECK(n_form == 1, "addr CSE formation once, got %d", n_form);
    /* Base write between accesses -> formation repeated. */
    uint32_t adr2[] = {0xF9400820, 0x91000421, 0xF9000820,
                       0xD65F03C0}; /* add x1,x1,#1 */
    put_insns(GUEST_BASE, adr2, 4);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    n_form = 0;
    for (size_t i = 0; i < r.host_words; i++)
        if (ctx->emit_buf[i] == 0x9100430Du) n_form++;
    CHECK(n_form >= 1, "addr CSE base-write shape emitted");

    /* add x0,x1,#0 -> mov x23,x24 */
    uint32_t add0[] = {0x91000020, 0xD65F03C0};
    put_insns(GUEST_BASE, add0, 2);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(buf_contains(ctx, &r, 0xAA1803F7u),
          "add imm0 -> mov x23,x24");

    /* Leaf template: fib shape at tier 2 only. */
    uint32_t fib[] = {0xA9BE7BFD,0xA9014FF4,0xAA0003F3,0xF100081F,
                      0x910003FD,0x54000062,0xAA1F03F4,0x14000008,
                      0xAA1F03F4,0xD1000660,0x97FFFFF6,0xD1000A73,
                      0x8B140014,0xF100067F,0x54FFFF68,0x8B140260,
                      0xA9414FF4,0xA8C27BFD,0xD65F03C0};
    put_insns(GUEST_BASE, fib, 19);
    ctx->emit_opt_level = 1;
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_leaf == 0 && r.dep_end == 0, "leaf tier-2 only");
    ctx->emit_opt_level = 2;
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_leaf == 1, "leaf matched fib shape");
    CHECK(r.dep_end == GUEST_BASE + 0x4C,
          "leaf dep_end ret+4, got %llx",
          (unsigned long long)r.dep_end);
    CHECK(ctx->emit_buf[0] == 0xD53B4211u,
          "leaf guard mrs nzcv at host_code+0");
    /* Reject: exit ldp order swapped (x19,x20). */
    fib[16] = 0xA94153F3; /* ldp x19,x20,[sp,#16] */
    put_insns(GUEST_BASE, fib, 19);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.stat_leaf == 0, "leaf rejects swapped exit ldp");
    dbt_destroy(ctx);
}

/* Build 16 win 4: duplicate-operand reuse + src-load alias
 * forwarding. Decoy adds (x14/x15, pinned dest) out-vote the test
 * regs for the two intra-block cache slots, so x20/x21 stay
 * unpinned/uncached and go through scratch alias forwarding. */
static void test_build16_win4(void) {
    dbt_ctx *ctx = make_ctx();
    dbt_emit_result r;
    ctx->emit_opt_level = 1;
    uint32_t prog[40];
    int n;
    /* add x0,x14,x1 / add x0,x15,x1 decoy pair. */
    #define DECOYS(k) do { n = 0; \
        for (int i = 0; i < (k); i++) { \
            prog[n++] = 0x8B0101C0u; prog[n++] = 0x8B0101E0u; } \
    } while (0)

    /* Duplicate operand: extr x21,x20,x20,#7 (ror) loads x20 once,
     * rm reuses the same scratch; add x22,x20,x20 then forwards
     * across insns with both operands on the alias. */
    DECOYS(6);
    prog[n++] = 0x93D41E95u; /* extr x21,x20,x20,#7 */
    prog[n++] = 0x8B140296u; /* add x22,x20,x20 */
    prog[n++] = 0xD65F03C0u; /* ret */
    put_insns(GUEST_BASE, prog, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(count_word(ctx, &r, state_ldr(20, 9)) == 1 &&
          count_word(ctx, &r, state_ldr(20, 10)) == 0,
          "win4 dup extr: x20 state loaded once");
    CHECK(buf_contains(ctx, &r, 0x93C91D2Au),
          "win4 dup extr: host extr x10,x9,x9,#7");
    CHECK(buf_contains(ctx, &r, 0x8B09012Au),
          "win4 dup add: host add x10,x9,x9 (forwarded)");
    CHECK(r.stat_spill_loads == 1,
          "win4 dup: spill_ld %u != 1", r.stat_spill_loads);

    /* Forwarding + reservation (build 12 clobber shape): x20 in
     * x9 via src-load, x21 in x10 via commit; a later dest alloc
     * and a combined store pair must not reuse/clobber x9/x10. */
    DECOYS(3);
    prog[n++] = 0x8B000295u; /* add x21,x20,x0 */
    prog[n++] = 0x8B150296u; /* add x22,x20,x21 */
    prog[n++] = 0xF9000014u; /* str x20,[x0] */
    prog[n++] = 0xF9000415u; /* str x21,[x0,#8] */
    prog[n++] = 0xD65F03C0u; /* ret */
    put_insns(GUEST_BASE, prog, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(count_word(ctx, &r, state_ldr(20, 9)) == 1 &&
          count_word(ctx, &r, state_ldr(21, 9)) == 0 &&
          count_word(ctx, &r, state_ldr(21, 10)) == 0,
          "win4 fwd: no x20/x21 reload");
    CHECK(buf_contains(ctx, &r, 0x8B0A012Cu),
          "win4 fwd: host add x12,x9,x10 (dest alloc reserved)");
    CHECK(buf_contains(ctx, &r, 0xA90029C9u),
          "win4 fwd: host stp x9,x10,[x14] (combine data intact)");
    CHECK(r.stat_spill_loads == 1,
          "win4 fwd: spill_ld %u != 1", r.stat_spill_loads);

    /* Write invalidation: add x20,x20,x20 (src alias x9 = old,
     * commit alias x10 = new); next read must take x10, never
     * the stale x9. */
    DECOYS(5);
    prog[n++] = 0x8B140294u; /* add x20,x20,x20 */
    prog[n++] = 0x8B010280u; /* add x0,x20,x1 */
    prog[n++] = 0xD65F03C0u; /* ret */
    put_insns(GUEST_BASE, prog, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(count_word(ctx, &r, state_ldr(20, 9)) == 1 &&
          count_word(ctx, &r, state_ldr(20, 10)) == 0,
          "win4 inval: x20 loaded once");
    CHECK(buf_contains(ctx, &r, 0x8B180157u) &&
          !buf_contains(ctx, &r, 0x8B180137u),
          "win4 inval: read takes new-value alias x10, not stale x9");

    /* Preload forwarding: x21 live in x10 (src-load alias);
     * movk x21 preloads via mov x9,x10, not a state reload. */
    DECOYS(3);
    prog[n++] = 0x8B150280u; /* add x0,x20,x21 */
    prog[n++] = 0xF2824695u; /* movk x21,#0x1234 */
    prog[n++] = 0xD65F03C0u; /* ret */
    put_insns(GUEST_BASE, prog, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(count_word(ctx, &r, state_ldr(21, 10)) == 1 &&
          count_word(ctx, &r, state_ldr(21, 9)) == 0,
          "win4 preload: x21 loaded once, no preload reload");
    CHECK(buf_contains(ctx, &r, 0xAA0A03E9u),
          "win4 preload: mov x9,x10 present");
    CHECK(buf_contains(ctx, &r, 0xF2824689u),
          "win4 preload: host movk x9,#0x1234");
    #undef DECOYS
    dbt_destroy(ctx);
}

/* Build 16 win 3: SMC hi=+inf + proof-window lookahead stat
 * checks. Encodings assembler-verified. */
static dbt_ctx *make_ctx_cfg(uint64_t guest_size, bool wrap) {
    memset(guest_mem, 0, sizeof guest_mem);
    dbt_config cfg = {0};
    cfg.guest_mem = guest_mem;
    cfg.guest_base = GUEST_BASE;
    cfg.guest_size = guest_size;
    cfg.code_cache = code_cache;
    cfg.code_cache_size = sizeof code_cache;
    cfg.wrap_mask_memory = wrap;
    return dbt_create(&cfg);
}
static void test_build16_win3(void) {
    dbt_ctx *ctx = make_ctx();
    dbt_emit_result r;
    ctx->emit_opt_level = 1;
#define EMIT(prog) do { \
        put_insns(GUEST_BASE, prog, sizeof(prog) / 4); \
        dbt_emit_block(ctx, GUEST_BASE, &r); } while (0)
    /* SMC inf: one check covers +128 and +1024 (pow2 one-sided).
     * Bounds: lookahead window caps at 512, so +1024 rechecks. */
    uint32_t p1[] = {0xF9000020, 0xF9004020, 0xF9020020, 0xD65F03C0};
    EMIT(p1);
    CHECK(r.stat_smc_checks == 1 && r.stat_mem_checks == 2,
          "win3 smc inf smc=%u mem=%u", r.stat_smc_checks,
          r.stat_mem_checks);
    /* lo never extends down: +128 proof does not cover +0. */
    uint32_t p2[] = {0xF9004020, 0xF9000020, 0xD65F03C0};
    EMIT(p2);
    CHECK(r.stat_smc_checks == 2, "win3 smc lo smc=%u",
          r.stat_smc_checks);
    /* Base rewrite kills SMC proof. */
    uint32_t p3[] = {0xF9000020, 0x91002021, 0xF9004020, 0xD65F03C0};
    EMIT(p3);
    CHECK(r.stat_smc_checks == 2, "win3 smc base-write smc=%u",
          r.stat_smc_checks);
    /* Index-keyed proof: reuse, then index rewrite kills. */
    uint32_t p4[] = {0xF8226820, 0xF8226820, 0xD65F03C0};
    EMIT(p4);
    CHECK(r.stat_smc_checks == 1, "win3 smc index reuse smc=%u",
          r.stat_smc_checks);
    uint32_t p5[] = {0xF8226820, 0x91002042, 0xF8226820, 0xD65F03C0};
    EMIT(p5);
    CHECK(r.stat_smc_checks == 2, "win3 smc index-write smc=%u",
          r.stat_smc_checks);
    /* Pair SMC inf. */
    uint32_t p6[] = {0xA9000C20, 0xA9080C20, 0xD65F03C0};
    EMIT(p6);
    CHECK(r.stat_smc_checks == 1, "win3 smc pair inf smc=%u",
          r.stat_smc_checks);
    /* Lookahead: window widened to 96 covers +80/+88. */
    uint32_t p7[] = {0xF9400020, 0xF9402820, 0xF9402C20, 0xD65F03C0};
    EMIT(p7);
    CHECK(r.stat_mem_checks == 1 && r.stat_mem_proven == 2,
          "win3 lookahead mem=%u proven=%u", r.stat_mem_checks,
          r.stat_mem_proven);
    /* sp/x29 never widen (exact access windows). */
    uint32_t p8[] = {0xF94003E0, 0xF9402BE0, 0xF9402FE0, 0xD65F03C0};
    EMIT(p8);
    CHECK(r.stat_mem_checks == 3, "win3 sp no widen mem=%u",
          r.stat_mem_checks);
    uint32_t p9[] = {0xF94003A0, 0xF9402BA0, 0xF9402FA0, 0xD65F03C0};
    EMIT(p9);
    CHECK(r.stat_mem_checks == 3, "win3 x29 no widen mem=%u",
          r.stat_mem_checks);
    /* Cap 512: +504 end=512 proven, +600 rechecks. */
    uint32_t p10[] = {0xF9400020, 0xF940FC20, 0xD65F03C0};
    EMIT(p10);
    CHECK(r.stat_mem_checks == 1, "win3 cap edge mem=%u",
          r.stat_mem_checks);
    uint32_t p11[] = {0xF9400020, 0xF9412C20, 0xD65F03C0};
    EMIT(p11);
    CHECK(r.stat_mem_checks == 2, "win3 cap >512 mem=%u",
          r.stat_mem_checks);
    /* Scan stops: base write / load-dest=base / writeback future
     * (collected, then stop) / current dest=base gate. */
    uint32_t p12[] = {0xF9400020, 0x91002021, 0xF9402820, 0xD65F03C0};
    EMIT(p12);
    CHECK(r.stat_mem_checks == 2, "win3 scan base-write mem=%u",
          r.stat_mem_checks);
    uint32_t p13[] = {0xF9400020, 0xF9402821, 0xF9402C20, 0xD65F03C0};
    EMIT(p13);
    CHECK(r.stat_mem_checks == 2, "win3 scan dest=base mem=%u",
          r.stat_mem_checks);
    uint32_t p14[] = {0xF9400020, 0xF8450C20, 0xF9402C20, 0xD65F03C0};
    EMIT(p14);
    CHECK(r.stat_mem_checks == 2, "win3 scan writeback mem=%u",
          r.stat_mem_checks);
    uint32_t p15[] = {0xF9400021, 0xF9402820, 0xD65F03C0};
    EMIT(p15);
    CHECK(r.stat_mem_checks == 2, "win3 cur dest=base mem=%u",
          r.stat_mem_checks);
    /* Consumers: pair future, pair current, combine current. */
    uint32_t p16[] = {0xF9400020, 0xA9451023, 0xD65F03C0};
    EMIT(p16);
    CHECK(r.stat_mem_checks == 1, "win3 pair future mem=%u",
          r.stat_mem_checks);
    uint32_t p17[] = {0xA9400C20, 0xF9402820, 0xD65F03C0};
    EMIT(p17);
    CHECK(r.stat_mem_checks == 1, "win3 pair current mem=%u",
          r.stat_mem_checks);
    uint32_t p18[] = {0xF9400020, 0xF9400423, 0xF9402820, 0xD65F03C0};
    EMIT(p18);
    CHECK(r.stat_mem_checks == 1, "win3 combine current mem=%u",
          r.stat_mem_checks);
    /* Frame: sp/writeback gate keeps default; future rechecks. */
    uint32_t p19[] = {0xA9BE7BFD, 0xA90153F3, 0xF9402BE0, 0xD65F03C0};
    EMIT(p19);
    CHECK(r.stat_mem_checks == 2, "win3 frame no widen mem=%u",
          r.stat_mem_checks);
    /* Quad current (tier 2): default 128 widened to 168. */
    ctx->emit_opt_level = 2;
    uint32_t p20[] = {0xF9400020, 0xF9400423, 0xF9400824, 0xF9400C25,
                      0xF9405020, 0xD65F03C0};
    EMIT(p20);
    CHECK(r.stat_mem_checks == 1, "win3 quad current mem=%u",
          r.stat_mem_checks);
    ctx->emit_opt_level = 1;
    dbt_destroy(ctx);

    /* Small guest (<=1024): no widen. */
    ctx = make_ctx_cfg(1024, false);
    ctx->emit_opt_level = 1;
    EMIT(p7);
    CHECK(r.stat_mem_checks == 2, "win3 small guest mem=%u",
          r.stat_mem_checks);
    dbt_destroy(ctx);

    /* Non-pow2: bounds-proven store is two-sided, finite proof
     * retained (+128 rechecks SMC); unproven store is one-sided
     * (cmp vs span_end), inf proof (+128 skips). */
    ctx = make_ctx_cfg(100000, false);
    ctx->emit_opt_level = 1;
    uint32_t p21[] = {0xF9400020, 0xF9000020, 0xF9004020, 0xD65F03C0};
    EMIT(p21);
    CHECK(r.stat_smc_checks == 2 && r.stat_mem_checks == 1,
          "win3 nonpow2 two-sided smc=%u mem=%u",
          r.stat_smc_checks, r.stat_mem_checks);
    uint32_t p22[] = {0xF9000020, 0xF9004020, 0xD65F03C0};
    EMIT(p22);
    CHECK(r.stat_smc_checks == 1, "win3 nonpow2 one-sided smc=%u",
          r.stat_smc_checks);
    dbt_destroy(ctx);

    /* Merge gap: finite [0,64) + inf at +128 must not merge
     * across [64,128); +64 store rechecks SMC. Small guest also
     * disables lookahead so +128 bounds-checks (one-sided). */
    ctx = make_ctx_cfg(1000, false);
    ctx->emit_opt_level = 1;
    uint32_t p23[] = {0xF9400020, 0xF9000020, 0xF9004020, 0xF9002020,
                      0xD65F03C0};
    EMIT(p23);
    CHECK(r.stat_smc_checks == 3 && r.stat_mem_checks == 3,
          "win3 merge gap smc=%u mem=%u", r.stat_smc_checks,
          r.stat_mem_checks);
    dbt_destroy(ctx);

    /* Wrap-mask: SMC proof never recorded/skipped, single or
     * pair (pair guard aligned with single). */
    ctx = make_ctx_cfg(GUEST_SIZE, true);
    ctx->emit_opt_level = 1;
    uint32_t p24[] = {0xF9000020, 0xF9001020, 0xD65F03C0};
    EMIT(p24);
    CHECK(r.stat_smc_checks == 2, "win3 wrap single smc=%u",
          r.stat_smc_checks);
    uint32_t p25[] = {0xA9000C20, 0xA9020C20, 0xD65F03C0};
    EMIT(p25);
    CHECK(r.stat_smc_checks == 2, "win3 wrap pair smc=%u",
          r.stat_smc_checks);
    dbt_destroy(ctx);
#undef EMIT
}


/* ---- tier-2 loop regalloc (P0 carry + P1 pin remap) ---- */
static uint32_t enc_add_imm(int rd, int rn, int imm) {
    return 0x91000000u | ((uint32_t)imm << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t enc_sub_imm(int rd, int rn, int imm) {
    return 0xD1000000u | ((uint32_t)imm << 10) | ((uint32_t)rn << 5) | (uint32_t)rd;
}
static uint32_t enc_cbnz(int rt, int off_insns) {
    return 0xB5000000u | (((uint32_t)off_insns & 0x7FFFFu) << 5) | (uint32_t)rt;
}
static uint32_t enc_b(int off_insns) {
    return 0x14000000u | ((uint32_t)off_insns & 0x3FFFFFFu);
}
static void test_loop_regalloc(void) {
    dbt_ctx *ctx = make_ctx();
    dbt_emit_result r;
    /* Hot unpinned loop: x14/x15/x16 hammered, x22 counter,
     * x0-x13 zero-mention. Tier-2 must form a loop version with
     * remaps; tier-1 must not. */
    uint32_t hot[16]; int n = 0;
    for (int k = 0; k < 4; k++) {
        hot[n++] = enc_add_imm(14, 14, 1);
        hot[n++] = enc_add_imm(15, 15, 2);
        hot[n++] = enc_add_imm(16, 16, 3);
    }
    hot[n++] = enc_sub_imm(22, 22, 1);
    hot[n++] = enc_cbnz(22, -(n)); /* back to head: this insn is n */
    hot[n++] = enc_b(4);
    ctx->emit_opt_level = 2;
    put_insns(GUEST_BASE, hot, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
#if DBT_LOOP_REMAP
    CHECK(r.loop_entry_off >= 0, "loop version formed (entry %ld)",
          r.loop_entry_off);
    CHECK(r.loop_remaps >= 3, "loop remaps %d >= 3", r.loop_remaps);
    CHECK(r.loop_remaps <= 8, "loop remaps %d <= cap 8", r.loop_remaps);
    CHECK(r.stat_loop_shuffle >= (uint32_t)(2 * r.loop_remaps),
          "shuffle words %u", r.stat_loop_shuffle);
    /* self-backedge exit flagged; fallthrough b exit not */
    {
        int back = 0, other = 0;
        for (int i = 0; i < r.n_exits; i++)
            if (r.exits[i].loop_backedge) back++; else other++;
        CHECK(back == 1 && other >= 1, "loop exits back=%d other=%d",
              back, other);
    }
    /* entry shuffle: first words spill displaced pins then load
     * remapped regs; no stp in shuffle (plain str/ldr). */
    CHECK((ctx->emit_buf[0] & 0xFFC00000u) == 0xF9000000u,
          "shuffle starts with str %08x", ctx->emit_buf[0]);
#elif DBT_LOOP_CARRY
    CHECK(r.loop_entry_off >= 0 && r.loop_remaps == 0,
          "P0-only loop version entry=%ld remaps=%d",
          r.loop_entry_off, r.loop_remaps);
#else
    /* Flags off: no loop version at all. Byte-identity vs the
     * pre-feature tier-2 is asserted by the flags-off metrics
     * (host_emitted/spill identical to baseline on every bench)
     * plus this inactivity check in a flags-off unit build. */
    /* With only DBT_LOOP_PROOF on, this mem-free loop is
     * profitability-rejected (counted); with all flags off the
     * decision never runs. Either way: no loop version. */
    CHECK(r.loop_entry_off < 0 && r.loop_remaps == 0 &&
          r.loop_rejected == (DBT_LOOP_PROOF != 0) &&
          r.stat_loop_shuffle == 0,
          "flags-off: no loop version entry=%ld remaps=%d",
          r.loop_entry_off, r.loop_remaps);
#endif
    /* Tier-1: never a loop version. */
    ctx->emit_opt_level = 1;
    put_insns(GUEST_BASE, hot, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.loop_entry_off < 0 && r.loop_remaps == 0,
          "tier-1 no loop version entry=%ld", r.loop_entry_off);
    ctx->emit_opt_level = 2;

    /* Pinned-only loop: no candidates, no cache slot -> rejected
     * (profitability), plain tier-2. */
    uint32_t pinned[] = { enc_add_imm(0, 0, 1), enc_sub_imm(2, 2, 1),
                          enc_cbnz(2, -2), enc_b(4) };
    put_insns(GUEST_BASE, pinned, 4);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.loop_entry_off < 0, "pinned loop no version");
#if DBT_LOOP_CARRY || DBT_LOOP_REMAP || DBT_LOOP_PROOF
    CHECK(r.loop_rejected, "pinned loop counted rejected");
#endif

    /* Exclusions: BL / MRS / indirect br in an otherwise hot
     * self-loop -> plain tier-2, no version. */
    uint32_t with_bl[18]; int m = 0;
    for (int k = 0; k < 4; k++) {
        with_bl[m++] = enc_add_imm(14, 14, 1);
        with_bl[m++] = enc_add_imm(15, 15, 2);
        with_bl[m++] = enc_add_imm(16, 16, 3);
    }
    with_bl[m++] = 0x94000002u; /* bl +8 */
    with_bl[m++] = enc_sub_imm(22, 22, 1);
    with_bl[m++] = enc_cbnz(22, -(m));
    with_bl[m++] = enc_b(4);
    put_insns(GUEST_BASE, with_bl, m);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.loop_entry_off < 0, "BL loop excluded");

    uint32_t with_mrs[18]; m = 0;
    for (int k = 0; k < 4; k++) {
        with_mrs[m++] = enc_add_imm(14, 14, 1);
        with_mrs[m++] = enc_add_imm(15, 15, 2);
        with_mrs[m++] = enc_add_imm(16, 16, 3);
    }
    with_mrs[m++] = 0xD53B4214u; /* mrs x20, nzcv */
    with_mrs[m++] = enc_sub_imm(22, 22, 1);
    with_mrs[m++] = enc_cbnz(22, -(m));
    with_mrs[m++] = enc_b(4);
    put_insns(GUEST_BASE, with_mrs, m);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.loop_entry_off < 0, "MRS loop excluded");

    /* No self-loop (branch elsewhere): no version. */
    uint32_t noself[16]; n = 0;
    for (int k = 0; k < 4; k++) {
        noself[n++] = enc_add_imm(14, 14, 1);
        noself[n++] = enc_add_imm(15, 15, 2);
        noself[n++] = enc_add_imm(16, 16, 3);
    }
    noself[n++] = enc_sub_imm(22, 22, 1);
    noself[n++] = enc_cbnz(22, 2); /* forward, not self */
    noself[n++] = enc_b(4);
    put_insns(GUEST_BASE, noself, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.loop_entry_off < 0, "non-self loop no version");

    /* Max-remap headroom: 8 hot regs x14-x21, 4 mentions each,
     * counter x22. Remaps capped at 8, emission well inside the
     * 8192-word buffer. */
    uint32_t wide[40]; n = 0;
    for (int k = 0; k < 4; k++)
        for (int g = 14; g <= 21; g++)
            wide[n++] = enc_add_imm(g, g, 1);
    wide[n++] = enc_sub_imm(22, 22, 1);
    wide[n++] = enc_cbnz(22, -(n));
    wide[n++] = enc_b(4);
    put_insns(GUEST_BASE, wide, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
#if DBT_LOOP_REMAP
    CHECK(r.loop_remaps == 8, "wide loop remaps %d == cap 8",
          r.loop_remaps);
#endif
    CHECK(r.host_words < 4096, "wide loop host_words %zu headroom",
          r.host_words);
    dbt_destroy(ctx);
}

/* ---- build 19 loop-carried mem proofs (emission shape) ---- */
static void test_loop_proof(void) {
    dbt_ctx *ctx = make_ctx();
    dbt_emit_result r, r2;
    /* Invariant-base store+load loop: x0 never written in body,
     * hot x14-x16 for remap/cache acceptance. Tier-2 must seed a
     * proof for x0: one fewer mem check and SMC check than the
     * same emission with proofs suppressed (demoted shape). */
    uint32_t prog[24]; int n = 0;
    for (int k = 0; k < 4; k++) {
        prog[n++] = enc_add_imm(14, 14, 1);
        prog[n++] = enc_add_imm(15, 15, 2);
        prog[n++] = enc_add_imm(16, 16, 3);
    }
    prog[n++] = 0xF900000Eu; /* str x14, [x0] */
    prog[n++] = 0xF940000Eu; /* ldr x14, [x0] */
    prog[n++] = enc_sub_imm(22, 22, 1);
    { int at = n; prog[n++] = enc_cbnz(22, -at); }
    prog[n++] = enc_b(4);
    ctx->emit_opt_level = 2;
    put_insns(GUEST_BASE, prog, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
#if DBT_LOOP_PROOF
    CHECK(r.loop_proofs == 1, "loop proof formed %d", r.loop_proofs);
    CHECK(r.stat_loop_guard > 0, "guard words %u", r.stat_loop_guard);
    /* pow2 guest: guard is flag-free, first word is the base
     * materialize (mov x13, x23 for pinned guest x0), not mrs. */
    CHECK(ctx->emit_buf[0] == 0xAA1703EDu,
          "guard starts mov x13,x23 %08x", ctx->emit_buf[0]);
    ctx->emit_suppress_loop_proof = true;
    put_insns(GUEST_BASE, prog, n);
    dbt_emit_block(ctx, GUEST_BASE, &r2);
    ctx->emit_suppress_loop_proof = false;
    CHECK(r2.loop_proofs == 0 && r2.stat_loop_guard == 0,
          "suppressed: no proof/guard %d/%u",
          r2.loop_proofs, r2.stat_loop_guard);
    CHECK(r.stat_mem_checks + 1 == r2.stat_mem_checks,
          "proof saves one mem check %u vs %u",
          r.stat_mem_checks, r2.stat_mem_checks);
    CHECK(r.stat_smc_checks + 1 == r2.stat_smc_checks,
          "proof saves one smc check %u vs %u",
          r.stat_smc_checks, r2.stat_smc_checks);
    CHECK(r.stat_mem_proven == r2.stat_mem_proven + 1,
          "seeded proof: both accesses proven (suppressed: "
          "second only, in-body) %u vs %u",
          r.stat_mem_proven, r2.stat_mem_proven);
#else
    CHECK(r.loop_proofs == 0 && r.stat_loop_guard == 0,
          "flags-off: no loop proof %d", r.loop_proofs);
#endif
    /* Tier-1: never a loop proof. */
    ctx->emit_opt_level = 1;
    put_insns(GUEST_BASE, prog, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.loop_proofs == 0, "tier-1 no loop proof %d", r.loop_proofs);
    ctx->emit_opt_level = 2;
    /* Written base: add x0,x0,#1 in body kills invariance. */
    prog[n - 5] = 0x91000400u; /* add x0, x0, #1 (was str) */
    put_insns(GUEST_BASE, prog, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.loop_proofs == 0, "written base no proof %d", r.loop_proofs);
    /* Reg-offset store: index varies, no proof. */
    prog[n - 5] = 0xF821680Eu; /* str x14, [x0, x1] */
    prog[n - 4] = 0xF821680Eu;
    put_insns(GUEST_BASE, prog, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.loop_proofs == 0, "reg-offset no proof %d", r.loop_proofs);
    dbt_destroy(ctx);
    /* Non-pow2 guest size: cmp-form guard with mrs NZCV save. */
    ctx = make_ctx_cfg(0x180000u, false);
    ctx->emit_opt_level = 2;
    n = 0;
    for (int k = 0; k < 4; k++) {
        prog[n++] = enc_add_imm(14, 14, 1);
        prog[n++] = enc_add_imm(15, 15, 2);
        prog[n++] = enc_add_imm(16, 16, 3);
    }
    prog[n++] = 0xF900000Eu; /* str x14, [x0] */
    prog[n++] = enc_sub_imm(22, 22, 1);
    { int at = n; prog[n++] = enc_cbnz(22, -at); }
    prog[n++] = enc_b(4);
    put_insns(GUEST_BASE, prog, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
#if DBT_LOOP_PROOF
    CHECK(r.loop_proofs == 1, "non-pow2 loop proof %d", r.loop_proofs);
    CHECK(ctx->emit_buf[0] == 0xD53B4211u,
          "non-pow2 guard starts mrs x17,nzcv %08x", ctx->emit_buf[0]);
#endif
    dbt_destroy(ctx);
    /* Wrap-mask mode: no loop version, no proof. */
    ctx = make_ctx_cfg(GUEST_SIZE, true);
    ctx->emit_opt_level = 2;
    put_insns(GUEST_BASE, prog, n);
    dbt_emit_block(ctx, GUEST_BASE, &r);
    CHECK(r.loop_proofs == 0 && r.loop_entry_off < 0,
          "wrap-mask no loop proof/version %d/%ld",
          r.loop_proofs, r.loop_entry_off);
    dbt_destroy(ctx);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--coverage") == 0) {
        print_coverage();
        return 0;
    }
    test_decode();
    test_emit();
    test_cache_chain_smc();
    test_build7();
    test_build12();
    test_build16_win4();
    test_build16_win3();
    test_loop_regalloc();
    test_loop_proof();
    printf("dbt_unit_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
