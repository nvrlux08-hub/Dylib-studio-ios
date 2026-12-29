/* LazyDBT Phase 4 system mode: shared EL1 semantics (see dbt_sys.h).
 * Walker + exception entry/ERET + sysreg/TLBI/AT/DC dispatch + PSCI,
 * used identically by the DBT runtime slow path and the interpreter
 * oracle. Portable C11, no allocation, no host dependencies beyond the
 * machine callback table.
 */
#include "dbt_sys.h"
#include <string.h>

#define SCTLR_M    (1ull << 0)
#define SCTLR_A    (1ull << 1)
#define SCTLR_SA   (1ull << 3)
#define SCTLR_SA0  (1ull << 4)
#define SCTLR_DZE  (1ull << 14)
#define SCTLR_NTWI (1ull << 16)
#define SCTLR_NTWE (1ull << 18)
#define SCTLR_WXN  (1ull << 19)
#define SCTLR_UCI  (1ull << 26) /* EL0 cache-maintenance enable:
                                   UCI=0 traps EL0 DC/IC to EL1 */
#define SCTLR_RES1 0x30D00800ull
#define SCTLR_WRITABLE 0x37FFDFFFu /* M/A/C/SA/SA0/CP15BEN/ITD/SED/UMA/
                                      I/DZE/UCT/nTWI/nTWE/WXN/SPAN/UCI
                                      and friends; EE/E0E (bits 25/24)
                                      are forced 0 (little-endian only):
                                      an EE=1 write is stored masked,
                                      documented deviation — Linux never
                                      sets EE on a LE kernel. */

void dbt_sys_reset_state(dbt_state *st, uint64_t pc, uint64_t x0_dtb)
{
    memset(st, 0, sizeof *st);
    st->pc = pc;
    st->x[0] = x0_dtb;
    st->sys.el = 1;
    st->sys.spsel = 1;
    st->sys.daif = 0xF;
    st->sys.sctlr_el1 = SCTLR_RES1;
    st->sys.cpacr_el1 = 0; /* FPEN=0: FP traps until kernel enables */
}
void dbt_sys_reset_state_cpu(dbt_state *st, uint64_t pc, uint64_t x0,
                             unsigned cpu_id)
{
    dbt_sys_reset_state(st, pc, x0);
    st->sys.cpu_id = cpu_id;
    st->sys.event_reg = 0;
}

uint64_t dbt_sys_current_asid(const dbt_state *st)
{
    uint64_t ttbr = (st->sys.tcr_el1 & (1ull << 22)) /* TCR.A1 */
                        ? st->sys.ttbr1_el1 : st->sys.ttbr0_el1;
    return ttbr >> 48;
}

static bool va_is_high(uint64_t va) { return (int64_t)va < 0; }

uint64_t dbt_sys_block_class(const dbt_state *st, uint64_t va)
{
    uint64_t asid = va_is_high(va) ? 0x10000ull
                                   : dbt_sys_current_asid(st);
    return (asid << 1) | (st->sys.el & 1);
}
uint64_t dbt_sys_tlb_class(const dbt_state *st)
{
    return (dbt_sys_current_asid(st) << 1) | (st->sys.el & 1);
}

static int current_bank(const dbt_state *st)
{
    /* 0 = SP_EL0, 1 = SP_EL1 */
    return (st->sys.el == 1 && st->sys.spsel) ? 1 : 0;
}
void dbt_sys_sync_sp(dbt_state *st)
{
    if (current_bank(st)) st->sys.sp_el1 = st->sp;
    else st->sys.sp_el0 = st->sp;
}
static void load_bank_sp(dbt_state *st)
{
    st->sp = current_bank(st) ? st->sys.sp_el1 : st->sys.sp_el0;
}

/* PSTATE <-> SPSR packing: NZCV[31:28], DAIF[9:6], EL[3:2], SPSel[0]. */
static uint64_t pack_spsr(const dbt_state *st)
{
    return (st->nzcv & 0xF0000000ull) | ((st->sys.daif & 0xF) << 6) |
           ((st->sys.el & 3) << 2) | (st->sys.spsel & 1);
}

void dbt_sys_exception_entry(dbt_state *st, int kind, uint32_t ec,
                             uint32_t iss, uint64_t far,
                             uint64_t return_pc)
{
    unsigned from_el = (unsigned)st->sys.el;
    unsigned from_spsel = (unsigned)st->sys.spsel;
    dbt_sys_sync_sp(st);
    st->sys.elr_el1 = return_pc;
    st->sys.spsr_el1 = pack_spsr(st);
    st->sys.esr_el1 = ((uint64_t)ec << 26) | (1ull << 25) | iss;
    st->sys.far_el1 = far;
    st->sys.daif = 0xF;
    st->sys.el = 1;
    st->sys.spsel = 1;
    load_bank_sp(st);
    uint64_t off;
    if (from_el == 0) off = 0x400;
    else off = from_spsel ? 0x200 : 0x000;
    off += (uint64_t)kind * 0x80;
    st->pc = st->sys.vbar_el1 + off;
    st->sys.exc_count++;
    st->sys.last_exc_pc = return_pc;
    st->sys.last_exc_esr = st->sys.esr_el1;
    if (kind == DBT_SYS_EXC_IRQ || kind == DBT_SYS_EXC_FIQ)
        st->sys.irq_count++;
}

bool dbt_sys_eret(dbt_state *st)
{
    uint64_t spsr = st->sys.spsr_el1;
    unsigned el = (unsigned)((spsr >> 2) & 3);
    if (el > 1) return false;
    dbt_sys_sync_sp(st);
    st->nzcv = spsr & 0xF0000000ull;
    st->sys.daif = (spsr >> 6) & 0xF;
    st->sys.el = el;
    st->sys.spsel = el == 0 ? 0 : (spsr & 1);
    load_bank_sp(st);
    st->pc = st->sys.elr_el1;
    return true;
}

bool dbt_sys_poll_irq(dbt_state *st, const dbt_sys_callbacks *cb)
{
    if (!cb) return false;
    if (!(st->sys.daif & 1) && cb->fiq_pending &&
        cb->fiq_pending(cb->opaque, (unsigned)st->sys.cpu_id)) {
        dbt_sys_exception_entry(st, DBT_SYS_EXC_FIQ, 0, 0, 0, st->pc);
        return true;
    }
    if (!(st->sys.daif & 2) && cb->irq_pending &&
        cb->irq_pending(cb->opaque, (unsigned)st->sys.cpu_id)) {
        dbt_sys_exception_entry(st, DBT_SYS_EXC_IRQ, 0, 0, 0, st->pc);
        return true;
    }
    return false;
}

/* ---------------- stage-1 walker ---------------- */

static bool pa_is_ram(const dbt_sys_callbacks *cb, uint64_t pa)
{
    return cb && pa >= cb->ram_base && pa - cb->ram_base < cb->ram_size;
}

static dbt_sys_walk_result walk_fault(uint32_t dfsc, bool s1ptw)
{
    dbt_sys_walk_result r;
    memset(&r, 0, sizeof r);
    r.dfsc = dfsc;
    r.s1ptw = s1ptw;
    return r;
}

/* DFSC classes (level in low 2 bits). */
#define DFSC_ADDRSZ(l)  (0x00u | (l))
#define DFSC_TRANS(l)   (0x04u | (l))
#define DFSC_ACCESS(l)  (0x08u | (l))
#define DFSC_PERM(l)    (0x0Cu | (l))
#define DFSC_EXTABT(l)  (0x10u | (l))
#define DFSC_ALIGN      0x21u

dbt_sys_walk_result dbt_sys_walk(dbt_state *st,
                                 const dbt_sys_callbacks *cb,
                                 uint64_t va, int access, unsigned el)
{
    dbt_sys_walk_result r;
    memset(&r, 0, sizeof r);
    if (!(st->sys.sctlr_el1 & SCTLR_M)) {
        /* MMU off: PA = VA. EL0 with MMU off still runs (kernel
         * idmap-less early user is not a thing, but bare-metal c_svc
         * drops to EL0 with MMU off). Device-ness by PA range. */
        r.ok = true;
        r.pa = va;
        r.flags = DBT_SYS_PF_WRITABLE | DBT_SYS_PF_USER |
                  DBT_SYS_PF_EXEC | DBT_SYS_PF_GLOBAL;
        if (!pa_is_ram(cb, va)) r.flags |= DBT_SYS_PF_DEVICE;
        return r;
    }
    uint64_t tcr = st->sys.tcr_el1;
    bool high = va_is_high(va);
    unsigned tsz = high ? (unsigned)((tcr >> 16) & 0x3F)
                        : (unsigned)(tcr & 0x3F);
    unsigned tg = high ? (unsigned)((tcr >> 30) & 3)
                       : (unsigned)((tcr >> 14) & 3);
    bool epd = high ? (tcr & (1ull << 23)) != 0 : (tcr & (1ull << 7)) != 0;
    /* 4K granule only: TG0=00, TG1=10. */
    if (tg != (high ? 2u : 0u)) return walk_fault(DFSC_ADDRSZ(0), false);
    if (tsz < 16 || tsz > 48) return walk_fault(DFSC_ADDRSZ(0), false);
    unsigned va_bits = 64 - tsz; /* 16..48 */
    /* TBI: ignore the top byte tag. */
    uint64_t eva = va;
    if (!high && (tcr & (1ull << 37))) eva = va & 0x00FFFFFFFFFFFFFFull;
    if (high && (tcr & (1ull << 38))) eva = va | 0xFF00000000000000ull;
    /* Canonical check. */
    if (!high) {
        if (eva >> va_bits) return walk_fault(DFSC_ADDRSZ(0), false);
    } else {
        uint64_t top = eva >> va_bits;
        if (top != (~0ull >> va_bits))
            return walk_fault(DFSC_ADDRSZ(0), false);
    }
    if (epd) return walk_fault(DFSC_TRANS(0), false);
    uint64_t ttbr = high ? st->sys.ttbr1_el1 : st->sys.ttbr0_el1;
    uint64_t table = ttbr & 0x0000FFFFFFFFF000ull;
    /* Starting level from VA size: L0 covers bits 47:39, etc. */
    int level = va_bits > 39 ? 0 : va_bits > 30 ? 1 : va_bits > 21 ? 2 : 3;
    /* Accumulated table permissions. */
    bool tbl_no_user = false, tbl_ro = false;
    bool tbl_pxn = false, tbl_uxn = false;
    static const unsigned shift_of[4] = {39, 30, 21, 12};
    for (;; level++) {
        unsigned shift = shift_of[level];
        unsigned idx = (unsigned)((eva >> shift) & 0x1FF);
        uint64_t desc_pa = table + idx * 8;
        uint64_t desc;
        if (!cb || !cb->bus_read(cb->opaque, desc_pa, 8, &desc))
            return walk_fault(DFSC_EXTABT(level), true);
        if (!(desc & 1)) return walk_fault(DFSC_TRANS(level), false);
        bool is_table = (desc & 2) != 0;
        if (level < 3 && is_table) {
            unsigned apt = (unsigned)((desc >> 61) & 3);
            if (apt == 1 || apt == 3) tbl_no_user = true;
            if (apt >= 2) tbl_ro = true;
            if (desc & (1ull << 59)) tbl_pxn = true;
            if (desc & (1ull << 60)) tbl_uxn = true;
            table = desc & 0x0000FFFFFFFFF000ull;
            continue;
        }
        if (level == 3 && !is_table)
            return walk_fault(DFSC_TRANS(3), false);
        /* Leaf: block (level 1/2) or page (level 3). Level-0 block
         * does not exist in 4K granule. */
        if (level == 0) return walk_fault(DFSC_TRANS(0), false);
        uint64_t oa_mask = level == 1 ? 0x0000FFFFC0000000ull
                           : level == 2 ? 0x0000FFFFFFE00000ull
                                        : 0x0000FFFFFFFFF000ull;
        uint64_t page_mask = level == 1 ? 0x3FFFFFFFull
                             : level == 2 ? 0x1FFFFFull : 0xFFFull;
        uint64_t pa = (desc & oa_mask) | (eva & page_mask);
        /* IPS PA cap: encodings 0..5 = 32/36/40/42/44/48 bits. */
        static const unsigned ips_bits[8] = {32, 36, 40, 42, 44, 48, 48, 48};
        unsigned cap = ips_bits[(tcr >> 32) & 7];
        if (cap < 48 && (pa >> cap))
            return walk_fault(DFSC_ADDRSZ(level), false);
        unsigned ap = (unsigned)((desc >> 6) & 3); /* AP[2:1] */
        bool user = (ap & 1) && !tbl_no_user;
        bool writable = !(ap & 2) && !tbl_ro;
        bool pxn = tbl_pxn || (desc & (1ull << 53));
        bool uxn = tbl_uxn || (desc & (1ull << 54));
        if ((st->sys.sctlr_el1 & SCTLR_WXN) && writable) pxn = true;
        unsigned attr_idx = (unsigned)((desc >> 2) & 7);
        unsigned mair_byte =
            (unsigned)((st->sys.mair_el1 >> (attr_idx * 8)) & 0xFF);
        bool device = (mair_byte >> 4) == 0;
        /* Access-flag / dirty handling before permission verdicts
         * that depend on them (HA/HD update the descriptor). */
        bool af = (desc & (1ull << 10)) != 0;
        if (!af) {
            if (tcr & (1ull << 39)) { /* HA */
                uint64_t nd = desc | (1ull << 10);
                if (cb->bus_write(cb->opaque, desc_pa, 8, nd))
                    desc = nd;
            } else {
                return walk_fault(DFSC_ACCESS(level), false);
            }
        }
        if (access == DBT_SYS_ACC_WRITE && !writable &&
            (desc & (1ull << 51)) && (tcr & (1ull << 40)) && !tbl_ro) {
            /* HD: DBM leaf becomes dirty/writable. Only when the
             * read-only-ness is the dirty bit, not a table RO. */
            if (el == 0 && !user)
                return walk_fault(DFSC_PERM(level), false);
            uint64_t nd = desc & ~(1ull << 7); /* AP[2] = 0 */
            if (cb->bus_write(cb->opaque, desc_pa, 8, nd)) desc = nd;
            writable = true;
        }
        /* Permission verdict. */
        bool perm_ok;
        if (access == DBT_SYS_ACC_EXEC) {
            if (device) perm_ok = false;
            else if (el == 0) perm_ok = user && !uxn;
            /* AP[1]=1 (EL0-accessible) implies PXN for EL1. */
            else perm_ok = !pxn && !(ap & 1);
        } else if (access == DBT_SYS_ACC_WRITE) {
            perm_ok = writable && (el == 1 || user);
        } else {
            perm_ok = el == 1 || user;
        }
        if (!perm_ok) return walk_fault(DFSC_PERM(level), false);
        r.ok = true;
        r.pa = pa;
        r.flags = (writable ? DBT_SYS_PF_WRITABLE : 0) |
                  (user ? DBT_SYS_PF_USER : 0) |
                  (device ? DBT_SYS_PF_DEVICE : 0) |
                  (((el == 0) ? (user && !uxn) : (!pxn && !(ap & 1)))
                       ? DBT_SYS_PF_EXEC : 0) |
                  ((desc & (1ull << 11)) ? 0 : DBT_SYS_PF_GLOBAL);
        return r;
    }
}

void dbt_sys_data_abort(dbt_state *st, uint64_t va, bool write,
                        uint32_t dfsc, bool s1ptw, uint64_t insn_pc)
{
    unsigned el = (unsigned)st->sys.el;
    uint32_t ec = el == 0 ? 0x24 : 0x25;
    uint32_t iss = (dfsc & 0x3F) | (write ? (1u << 6) : 0) |
                   (s1ptw ? (1u << 7) : 0);
    /* ISV=0: no access-size syndrome (Linux handles it). */
    dbt_sys_exception_entry(st, DBT_SYS_EXC_SYNC, ec, iss, va, insn_pc);
}
void dbt_sys_insn_abort(dbt_state *st, uint64_t va, uint32_t ifsc,
                        bool s1ptw, uint64_t insn_pc)
{
    unsigned el = (unsigned)st->sys.el;
    uint32_t ec = el == 0 ? 0x20 : 0x21;
    uint32_t iss = (ifsc & 0x3F) | (s1ptw ? (1u << 7) : 0);
    dbt_sys_exception_entry(st, DBT_SYS_EXC_SYNC, ec, iss, va, insn_pc);
}

/* ---------------- guest memory access ---------------- */

bool dbt_sys_mem_access(dbt_state *st, const dbt_sys_callbacks *cb,
                        uint64_t va, unsigned n, bool write,
                        uint8_t *buf, unsigned align, uint64_t insn_pc,
                        bool unprivileged)
{
    unsigned el = unprivileged ? 0 : (unsigned)st->sys.el;
    /* Alignment: SCTLR.A (data) — checked before translation order
     * is architecturally translation-first for some cases; Linux
     * does not depend on the ordering. */
    if (align > 1 && (va & (align - 1)) &&
        (st->sys.sctlr_el1 & SCTLR_A)) {
        dbt_sys_data_abort(st, va, write, DFSC_ALIGN, false, insn_pc);
        return false;
    }
    unsigned done = 0;
    while (done < n) {
        uint64_t cur = va + done;
        unsigned chunk = n - done;
        /* Do not cross a 4K page in one walk. */
        unsigned to_page_end = 4096 - (unsigned)(cur & 0xFFF);
        if (chunk > to_page_end) chunk = to_page_end;
        dbt_sys_walk_result w = dbt_sys_walk(
            st, cb, cur, write ? DBT_SYS_ACC_WRITE : DBT_SYS_ACC_READ, el);
        if (!w.ok) {
            dbt_sys_data_abort(st, cur, write, w.dfsc, w.s1ptw, insn_pc);
            return false;
        }
        if (w.flags & DBT_SYS_PF_DEVICE) {
            /* Device: single naturally-sized access, alignment
             * required, never byte-looped. A multi-byte access that
             * is not a power of two / crosses the register is split
             * into aligned pieces of at most 8 (pair/structure to
             * device is architecturally unpredictable; splitting is
             * the documented model). */
            unsigned sz = chunk;
            if (sz > 8) sz = 8;
            while (sz > 1 && (sz & (sz - 1))) sz--;
            if (cur & (sz - 1)) {
                dbt_sys_data_abort(st, cur, write, DFSC_ALIGN, false,
                                   insn_pc);
                return false;
            }
            uint64_t val = 0;
            if (write) {
                memcpy(&val, buf + done, sz);
                if (!cb->bus_write(cb->opaque, w.pa, sz, val)) {
                    dbt_sys_data_abort(st, cur, true, DFSC_EXTABT(0),
                                       false, insn_pc);
                    return false;
                }
            } else {
                if (!cb->bus_read(cb->opaque, w.pa, sz, &val)) {
                    dbt_sys_data_abort(st, cur, false, DFSC_EXTABT(0),
                                       false, insn_pc);
                    return false;
                }
                memcpy(buf + done, &val, sz);
            }
            done += sz;
            continue;
        }
        /* RAM (or normal-memory MMIO window): bus in <=8B pieces.
         * The machine bus memcpy's RAM, so this is exact; the DBT
         * fast path bypasses this entirely for TLB hits. */
        unsigned off = 0;
        while (off < chunk) {
            unsigned sz = chunk - off;
            if (sz > 8) sz = 8;
            uint64_t val = 0;
            if (write) {
                memcpy(&val, buf + done + off, sz);
                if (!cb->bus_write(cb->opaque, w.pa + off, sz, val)) {
                    dbt_sys_data_abort(st, cur + off, true,
                                       DFSC_EXTABT(0), false, insn_pc);
                    return false;
                }
                st->sys.last_store_pa = w.pa + off;
                st->sys.last_store_size = sz;
            } else {
                if (!cb->bus_read(cb->opaque, w.pa + off, sz, &val)) {
                    dbt_sys_data_abort(st, cur + off, false,
                                       DFSC_EXTABT(0), false, insn_pc);
                    return false;
                }
                memcpy(buf + done + off, &val, sz);
            }
            off += sz;
        }
        done += chunk;
    }
    return true;
}

bool dbt_sys_fetch(dbt_state *st, const dbt_sys_callbacks *cb,
                   uint32_t *insn_out)
{
    uint64_t pc = st->pc;
    if (pc & 3) {
        dbt_sys_exception_entry(st, DBT_SYS_EXC_SYNC, 0x22, 0, pc, pc);
        return false;
    }
    dbt_sys_walk_result w =
        dbt_sys_walk(st, cb, pc, DBT_SYS_ACC_EXEC, (unsigned)st->sys.el);
    if (!w.ok) {
        dbt_sys_insn_abort(st, pc, w.dfsc, w.s1ptw, pc);
        return false;
    }
    uint64_t val = 0;
    if (!cb->bus_read(cb->opaque, w.pa, 4, &val)) {
        dbt_sys_insn_abort(st, pc, DFSC_EXTABT(0), false, pc);
        return false;
    }
    *insn_out = (uint32_t)val;
    return true;
}

/* ---------------- FP trap ---------------- */

bool dbt_sys_fp_trapped(const dbt_state *st)
{
    unsigned fpen = (unsigned)((st->sys.cpacr_el1 >> 20) & 3);
    if (fpen == 3) return false;
    if (fpen == 0) return true;
    if (fpen == 1) return st->sys.el == 0;
    return st->sys.el == 1; /* FPEN=2 */
}
bool dbt_sys_is_fp_insn(uint32_t insn)
{
    /* FP/SIMD data-processing: op0[28:25] = x111. */
    if (((insn >> 25) & 7) == 7) return true;
    /* AdvSIMD structure load/store: 0Q001100/0Q001101 top byte. */
    if (!(insn >> 31) && (((insn >> 24) & 0x3F) == 0x0C ||
                          ((insn >> 24) & 0x3F) == 0x0D))
        return true;
    /* FP load/store single (111,V=1), pair (101,V=1), literal
     * (011,V=1) in bits[29:26]. */
    unsigned b = (insn >> 26) & 0xF;
    if (b == 0xF || b == 0xB || b == 0x7) {
        /* bits29:27 = 111/101/011 and V=1; but DP-imm/branch spaces
         * also land here — restrict to load/store op0 x1x0. */
        unsigned op0 = (insn >> 25) & 0xF;
        if (op0 == 4 || op0 == 6 || op0 == 12 || op0 == 14) return true;
    }
    return false;
}
void dbt_sys_fp_trap(dbt_state *st, uint64_t pc)
{
    dbt_sys_exception_entry(st, DBT_SYS_EXC_SYNC, 0x07, 0, 0, pc);
}

/* ---------------- sysreg / system instruction dispatch ---------------- */

/* ID-register constants: exactly what is implemented (dbt_sys.h).
 * MIDR part 0xD08 (Cortex-A72 class) per SYS_DESIGN.md section 4:
 * kernels apply that part's errata workarounds, which are harmless
 * here. CSV2/CSV3 = 1: a translator has no guest-visible speculation
 * to harden against, and it keeps the kernel from issuing firmware
 * SMC hardening calls. */
#define ID_MIDR  DBT_ID_MIDR
#define ID_PFR0  DBT_ID_PFR0
#define ID_PFR1  DBT_ID_PFR1
#define ID_MMFR0 DBT_ID_MMFR0 /* TGran4=0 supp, TGran64=F absent,
                                 TGran16=0 absent (inverted enc),
                                 ASID16, PA40; see dbt_sys.h */
#define ID_MMFR1 DBT_ID_MMFR1 /* HAFDBS: HA+HD */
#define ID_MMFR2 DBT_ID_MMFR2 /* LSM=1 (LSMAOE/nTLSMD), AT=0:
                                 no FEAT_LSE2 advertised */
#define ID_ISAR0 DBT_ID_ISAR0
#define ID_ISAR1 DBT_ID_ISAR1
#define ID_CTR   DBT_ID_CTR   /* 64B lines, IDC=DIC=1 */
#define ID_DCZID DBT_ID_DCZID /* 64B ZVA block, DZP=0 */

static void undef_exc(dbt_state *st, uint32_t insn, uint64_t pc)
{
    st->sys.last_undef_pc = pc;
    st->sys.last_undef_insn = insn;
    dbt_sys_exception_entry(st, DBT_SYS_EXC_SYNC, 0x00, 0, 0, pc);
}
static void sysreg_trap_exc(dbt_state *st, uint32_t insn, uint64_t pc,
                            bool is_read)
{
    unsigned op0 = 2 + ((insn >> 19) & 1);
    unsigned op1 = (insn >> 16) & 7, crn = (insn >> 12) & 0xF;
    unsigned crm = (insn >> 8) & 0xF, op2 = (insn >> 5) & 7;
    unsigned rt = insn & 31;
    uint32_t iss = (op0 << 20) | (op2 << 17) | (op1 << 14) |
                   (crn << 10) | (crm << 6) | (rt << 1) |
                   (is_read ? 1u : 0u);
    dbt_sys_exception_entry(st, DBT_SYS_EXC_SYNC, 0x18, iss, 0, pc);
}

static uint64_t get_rt(dbt_state *st, unsigned rt)
{
    return rt == 31 ? 0 : st->x[rt];
}
static void set_rt(dbt_state *st, unsigned rt, uint64_t v)
{
    if (rt != 31) st->x[rt] = v;
}

static void inv(const dbt_sys_hooks *hooks, int kind, uint64_t va,
                uint64_t asid)
{
    if (hooks && hooks->invalidate)
        hooks->invalidate(hooks->opaque, kind, va, asid);
}

/* PSCI over HVC (SYS_DESIGN.md section 8). Returns trap kind. */
static dbt_trap_kind handle_hvc(dbt_state *st,
                                const dbt_sys_callbacks *cb,
                                uint32_t insn, uint64_t pc)
{
    unsigned imm = (insn >> 5) & 0xFFFF;
    if (imm != 0) { undef_exc(st, insn, pc); return DBT_TRAP_NONE; }
    uint64_t fn = st->x[0] & 0xFFFFFFFFull;
    const int64_t NOT_SUPPORTED = -1, SUCCESS = 0;
    st->pc = pc + 4;
    switch (fn) {
    case 0x84000000: /* PSCI_VERSION: 1.1 */
        st->x[0] = (1ull << 16) | 1;
        return DBT_TRAP_NONE;
    case 0x8400000A: { /* PSCI_FEATURES */
        uint64_t q = st->x[1] & 0xFFFFFFFFull;
        switch (q) {
        case 0x84000000: case 0x84000002: case 0x84000008:
        case 0x84000009: case 0x8400000A: case 0xC4000001:
        case 0x84000001: case 0xC4000004: case 0x84000004:
            st->x[0] = 0;
            break;
        case 0xC4000003: case 0x84000003: /* CPU_ON if multicore */
            st->x[0] = cb && cb->psci_cpu_on ? 0
                                             : (uint64_t)NOT_SUPPORTED;
            break;
        default:
            st->x[0] = (uint64_t)NOT_SUPPORTED;
            break;
        }
        return DBT_TRAP_NONE;
    }
    case 0x84000008: /* SYSTEM_OFF */
        return DBT_TRAP_SYS_OFF;
    case 0x84000009: /* SYSTEM_RESET */
        return DBT_TRAP_SYS_RESET;
    case 0x84000002: /* CPU_OFF */
        /* Multicore embedder: this vCPU stops, machine stays up.
         * Single vCPU: CPU_OFF is poweroff (Phase 4 behaviour). */
        return cb && cb->psci_cpu_on ? DBT_TRAP_CPU_OFF
                                     : DBT_TRAP_SYS_OFF;
    case 0xC4000001: case 0x84000001: /* CPU_SUSPEND: idle as WFI */
        st->x[0] = (uint64_t)SUCCESS;
        st->sys.wfi_count++;
        return DBT_TRAP_WFI;
    case 0xC4000004: case 0x84000004: /* AFFINITY_INFO */
        if (cb && cb->psci_affinity_info)
            st->x[0] = (uint64_t)(int64_t)cb->psci_affinity_info(
                cb->opaque, st->x[1]);
        else
            st->x[0] = st->x[1] == st->sys.cpu_id ? 0 : 1; /* ON/OFF */
        return DBT_TRAP_NONE;
    case 0xC4000003: case 0x84000003: /* CPU_ON (Phase 5) */
        if (cb && cb->psci_cpu_on) {
            /* x1 = target MPIDR, x2 = entry, x3 = context_id.
             * The embedder starts the vCPU thread; it must not
             * block waiting for it to run guest code. */
            int r = cb->psci_cpu_on(cb->opaque, st->x[1], st->x[2],
                                    st->x[3]);
            st->x[0] = (uint64_t)(int64_t)r;
            return DBT_TRAP_NONE;
        }
        st->x[0] = (uint64_t)NOT_SUPPORTED;
        return DBT_TRAP_NONE;
    default:
        if ((fn & 0xFFFF0000ull) == 0x84000000ull ||
            (fn & 0xFFFF0000ull) == 0xC4000000ull) {
            st->x[0] = (uint64_t)NOT_SUPPORTED;
            return DBT_TRAP_NONE;
        }
        undef_exc(st, insn, pc);
        return DBT_TRAP_NONE;
    }
}

/* SYS/SYSL: TLBI, AT, DC, IC. op fields from the encoding. */
static dbt_trap_kind handle_sys_op(dbt_state *st,
                                   const dbt_sys_callbacks *cb,
                                   const dbt_sys_hooks *hooks,
                                   uint32_t insn, uint64_t pc)
{
    unsigned rt = insn & 31;
    unsigned op1 = (insn >> 16) & 7, crn = (insn >> 12) & 0xF;
    unsigned crm = (insn >> 8) & 0xF, op2 = (insn >> 5) & 7;
    uint64_t val = get_rt(st, rt);
    st->pc = pc + 4;
    if (st->sys.el == 0) {
        /* EL0 SYS ops: DC ZVA (DZE-gated), and the EL0 cache
         * maintenance set DC CVAC/CVAU/CVAP/CIVAC + IC IVAU
         * (Linux clear_cache / HWCAP_DCPOP persistent-memory
         * userspace), gated on SCTLR_EL1.UCI: UCI=0 traps the
         * whole set to EL1 (EC 0x18). DC CVAP is EL0-legal
         * because ISAR1.DPB=1 (FEAT_DPB); DC CVADP (crm 13)
         * needs DPB=2 (FEAT_DPB2), not advertised, so it traps
         * even with UCI=1. Everything else traps. Note the DBT
         * emitter inlines EL0 DC CVAC/CVAU/CIVAC as NOP and must
         * bake the same UCI check (docs/hardening-csdb-patch.md);
         * CVAP/IC IVAU already exit here. */
        bool zva = (insn & 0xFFFFFFE0u) == 0xD50B7420u;
        bool dc_user = crn == 7 && op1 == 3 &&
                       (crm == 10 || crm == 11 || crm == 12 ||
                        crm == 14) && op2 == 1;
        bool ic_user = (insn & 0xFFFFFFE0u) == 0xD50B7520u;
        if (zva && !(st->sys.sctlr_el1 & SCTLR_DZE)) {
            sysreg_trap_exc(st, insn, pc, false);
            return DBT_TRAP_NONE;
        }
        if ((dc_user || ic_user) &&
            !(st->sys.sctlr_el1 & SCTLR_UCI)) {
            sysreg_trap_exc(st, insn, pc, false);
            return DBT_TRAP_NONE;
        }
        if (!zva && !dc_user && !ic_user) {
            sysreg_trap_exc(st, insn, pc, false);
            return DBT_TRAP_NONE;
        }
    }
    if (crn == 8) { /* TLBI (op1 0 = EL1, 4 = EL1&0/all forms) */
        if (op1 != 0 && op1 != 4) { undef_exc(st, insn, pc); return DBT_TRAP_NONE; }
        uint64_t asid = val >> 48;
        /* TLBI operand: VA[55:12] in Xt[43:0], ASID in Xt[63:48];
         * reconstruct by sign-extending from VA bit 55. */
        uint64_t va = (val & ((1ull << 44) - 1)) << 12;
        if (va & (1ull << 55)) va |= 0xFF00000000000000ull;
        switch (crm) {
        case 3: case 7: /* IS / non-IS single forms */
            switch (op2) {
            case 0: /* VMALLE1 */
                inv(hooks, DBT_SYS_INV_VMALLE1, 0, 0);
                break;
            case 1: case 5: /* VAE1 / VALE1 */
                inv(hooks, DBT_SYS_INV_VA_ASID, va, asid);
                break;
            case 2: /* ASIDE1 */
                inv(hooks, DBT_SYS_INV_ASID, 0, asid);
                break;
            case 3: case 7: /* VAAE1 / VAALE1 */
                inv(hooks, DBT_SYS_INV_VA_ALL, va, 0);
                break;
            case 4: /* ALLE1 (op1=4) */
                inv(hooks, DBT_SYS_INV_VMALLE1, 0, 0);
                break;
            default:
                inv(hooks, DBT_SYS_INV_VMALLE1, 0, 0);
                break;
            }
            break;
        default:
            /* Range TLBI (TTL, CRm=2/6) and anything else: flush
             * all is always architecturally sufficient. TTL is not
             * advertised in ID regs, so Linux should not emit these;
             * correctness first if it does. */
            inv(hooks, DBT_SYS_INV_VMALLE1, 0, 0);
            break;
        }
        return DBT_TRAP_NONE;
    }
    if (crn == 7 && op1 == 0 && (crm == 8 || crm == 9)) { /* AT */
        int access; unsigned el;
        if (crm == 8) {
            switch (op2) {
            case 0: access = DBT_SYS_ACC_READ; el = 1; break;
            case 1: access = DBT_SYS_ACC_WRITE; el = 1; break;
            case 2: access = DBT_SYS_ACC_READ; el = 0; break;
            case 3: access = DBT_SYS_ACC_WRITE; el = 0; break;
            default: undef_exc(st, insn, pc); return DBT_TRAP_NONE;
            }
        } else { /* S1E1RP/WP: privileged, PAN not implemented */
            access = op2 == 0 ? DBT_SYS_ACC_READ : DBT_SYS_ACC_WRITE;
            el = 1;
        }
        dbt_sys_walk_result w = dbt_sys_walk(st, cb, val, access, el);
        if (w.ok) {
            /* PAR_EL1 success: PA[47:12], SH[8:7]=inner, ATTR[63:56]
             * left 0 (Normal WB encoding is implementation detail
             * Linux only checks F bit + PA). */
            st->sys.par_el1 = (w.pa & 0x0000FFFFFFFFF000ull) | (3ull << 7);
        } else {
            st->sys.par_el1 = 1 | ((uint64_t)w.dfsc << 1) |
                              (w.s1ptw ? (1ull << 9) : 0);
        }
        return DBT_TRAP_NONE;
    }
    if (crn == 7) { /* DC / IC */
        if ((insn & 0xFFFFFFE0u) == 0xD50B7420u) { /* DC ZVA */
            uint64_t addr = val & ~63ull;
            uint8_t zeros[64] = {0};
            /* Device ZVA must fault, not zero a device: walk first. */
            dbt_sys_walk_result w = dbt_sys_walk(
                st, cb, addr, DBT_SYS_ACC_WRITE, (unsigned)st->sys.el);
            if (!w.ok) {
                dbt_sys_data_abort(st, addr, true, w.dfsc, w.s1ptw, pc);
                return DBT_TRAP_NONE;
            }
            if (w.flags & DBT_SYS_PF_DEVICE) {
                dbt_sys_data_abort(st, addr, true, DFSC_EXTABT(0),
                                   false, pc);
                return DBT_TRAP_NONE;
            }
            dbt_sys_mem_access(st, cb, addr, 64, true, zeros, 1, pc,
                               false);
            return DBT_TRAP_NONE;
        }
        /* IC IALLU / IALLUIS / IVAU: the architected SMC sequence
         * (store, DC CVAU, DSB, IC IVAU, DSB, ISB) must invalidate
         * translated blocks on every vCPU, not just the storing
         * one (Phase 5). IALLU/IALLUIS flush-all; IVAU is
         * page-scoped (below). The runtime hook broadcasts to
         * peers. DC ops and
         * set/way forms stay no-ops (coherent host caches). */
        bool ic_iallu = op1 == 0 && crm == 5 && op2 == 0;
        bool ic_ialluis = op1 == 0 && crm == 1 && op2 == 0;
        bool ic_ivau = op1 == 3 && crm == 5 && op2 == 1;
        if (ic_ivau)
            /* Iter6 page-scoping: IVAU names one VA; invalidate
             * blocks covering that VA page (every ASID) instead of
             * flushing the whole code cache. The architected SMC
             * sequence stores first (SMC-by-PA already dropped
             * alias blocks), so VA-page scope is sufficient and
             * exact for the executing VA. Flush-all per IVAU was
             * a retranslation storm (boot10: 126 flushes, 458K
             * blocks translated). Broadcast still applies. */
            inv(hooks, DBT_SYS_INV_VA_ALL, val, 0);
        else if (ic_iallu || ic_ialluis)
            inv(hooks, DBT_SYS_INV_ALL, 0, 0);
        return DBT_TRAP_NONE;
    }
    undef_exc(st, insn, pc);
    return DBT_TRAP_NONE;
}

/* MRS/MSR register dispatch. key = insn with L and Rt cleared. */
static dbt_trap_kind handle_sysreg(dbt_state *st,
                                   const dbt_sys_callbacks *cb,
                                   const dbt_sys_hooks *hooks,
                                   uint32_t insn, uint64_t pc)
{
    bool is_read = (insn >> 21) & 1;
    unsigned rt = insn & 31;
    uint32_t key = insn & 0xFFDFFFE0u;
    uint64_t val = get_rt(st, rt);
    st->pc = pc + 4;

    /* EL0-accessible set first. */
    switch (key) {
    case 0xD51B4200: /* NZCV */
        if (is_read) set_rt(st, rt, st->nzcv);
        else st->nzcv = val & 0xF0000000ull;
        return DBT_TRAP_NONE;
    case 0xD51B4400: /* FPCR */
        if (is_read) set_rt(st, rt, st->fpcr); else st->fpcr = val;
        return DBT_TRAP_NONE;
    case 0xD51B4420: /* FPSR */
        if (is_read) set_rt(st, rt, st->fpsr); else st->fpsr = val;
        return DBT_TRAP_NONE;
    case 0xD51BD040: /* TPIDR_EL0 */
        if (is_read) set_rt(st, rt, st->sys.tpidr_el0);
        else st->sys.tpidr_el0 = val;
        return DBT_TRAP_NONE;
    case 0xD51BD060: /* TPIDRRO_EL0: EL0 read-only, EL1 writable
                        (Linux el1 entry writes it on stack switch) */
        if (is_read) { set_rt(st, rt, st->sys.tpidrro_el0); return DBT_TRAP_NONE; }
        if (st->sys.el == 1) { st->sys.tpidrro_el0 = val; return DBT_TRAP_NONE; }
        sysreg_trap_exc(st, insn, pc, false);
        return DBT_TRAP_NONE;
    case 0xD51B0020: /* CTR_EL0 */
        if (is_read) { set_rt(st, rt, ID_CTR); return DBT_TRAP_NONE; }
        break;
    case 0xD51B00E0: /* DCZID_EL0 */
        if (is_read) { set_rt(st, rt, ID_DCZID); return DBT_TRAP_NONE; }
        break;
    case 0xD51BE000: /* CNTFRQ_EL0 */
        if (is_read) {
            set_rt(st, rt, cb && cb->cntfrq ? cb->cntfrq(cb->opaque)
                                            : 62500000ull);
            return DBT_TRAP_NONE;
        }
        break;
    case 0xD51BE040: /* CNTVCT_EL0 */
    case 0xD51BE020: /* CNTPCT_EL0 */
        if (is_read) {
            unsigned gate = key == 0xD51BE040 ? 1 : 0; /* CNTKCTL bits */
            if (st->sys.el == 0 &&
                !(st->sys.cntkctl_el1 & (1ull << gate))) {
                sysreg_trap_exc(st, insn, pc, true);
                return DBT_TRAP_NONE;
            }
            set_rt(st, rt, cb && cb->cntvct ? cb->cntvct(cb->opaque) : 0);
            return DBT_TRAP_NONE;
        }
        break;
    case 0xD51BE320: case 0xD51BE340: case 0xD51BE300: /* CNTV_* */
    case 0xD51BE220: case 0xD51BE240: case 0xD51BE200: { /* CNTP_* */
        bool virt = (key & 0x100) != 0;
        unsigned gate = virt ? 8 : 9; /* EL0VTEN / EL0PTEN */
        if (st->sys.el == 0 &&
            !(st->sys.cntkctl_el1 & (1ull << gate))) {
            sysreg_trap_exc(st, insn, pc, is_read);
            return DBT_TRAP_NONE;
        }
        if (!cb) { if (is_read) set_rt(st, rt, 0); return DBT_TRAP_NONE; }
        unsigned which = (key >> 5) & 3; /* TVAL0 CTL1 CVAL2 */
        if (is_read) {
            uint64_t v = which == 1 ? cb->timer_read_ctl(cb->opaque, virt)
                         : which == 2 ? cb->timer_read_cval(cb->opaque, virt)
                         : (uint64_t)cb->timer_read_tval(cb->opaque, virt);
            set_rt(st, rt, v);
        } else {
            if (which == 1) cb->timer_write_ctl(cb->opaque, virt, val);
            else if (which == 2) cb->timer_write_cval(cb->opaque, virt, val);
            else cb->timer_write_tval(cb->opaque, virt, val);
        }
        return DBT_TRAP_NONE;
    }
    default:
        break;
    }

    /* Everything below is EL1-only. */
    if (st->sys.el == 0) {
        sysreg_trap_exc(st, insn, pc, is_read);
        return DBT_TRAP_NONE;
    }
    /* Debug breakpoint/watchpoint regs DBGBVR/BCR/WVR/WCRn_EL1
     * (n=0..15): RAZ/WI. ID regs report minimal debug, but Linux
     * hw_breakpoint still resets the regs it thinks exist. */
    if (key >= 0xD5100000u && key < 0xD5101000u) {
        if (is_read) set_rt(st, rt, 0);
        return DBT_TRAP_NONE;
    }
    if (key == 0xD5130100u) { /* MDCCSR_EL0 */
        if (is_read) set_rt(st, rt, 0);
        return DBT_TRAP_NONE;
    }
#define RW(field) do { if (is_read) set_rt(st, rt, (field)); \
                       else (field) = val; return DBT_TRAP_NONE; } while (0)
#define RO(constant) do { if (is_read) { set_rt(st, rt, (constant)); \
                              return DBT_TRAP_NONE; } break; } while (0)
    switch (key) {
    case 0xD5184240: RO(st->sys.el << 2);              /* CurrentEL */
    case 0xD51B4220: /* DAIF */
        if (is_read) set_rt(st, rt, (st->sys.daif & 0xF) << 6);
        else {
            st->sys.daif = (val >> 6) & 0xF;
            /* Unmask point: take a pending IRQ now. Polling only
             * at dispatcher/budget points can alias with the idle
             * loop's masked WFI window and starve RX/timer IRQs
             * forever (Linux shell input, Phase 5). */
            dbt_sys_poll_irq(st, cb);
        }
        return DBT_TRAP_NONE;
    case 0xD5184200: /* SPSel (register form) */
        if (is_read) set_rt(st, rt, st->sys.spsel);
        else {
            dbt_sys_sync_sp(st);
            st->sys.spsel = val & 1;
            load_bank_sp(st);
        }
        return DBT_TRAP_NONE;
    case 0xD5184100: /* SP_EL0: EL1 with SPSel=1 only; at EL1t
                        (SPSel=0) it is the current SP and MRS/MSR
                        SP_EL0 undefs (qemu-system o_sysreg). */
        if (!st->sys.spsel) {
            sysreg_trap_exc(st, insn, pc, is_read);
            return DBT_TRAP_NONE;
        }
        if (is_read) set_rt(st, rt, st->sys.sp_el0);
        else st->sys.sp_el0 = val;
        return DBT_TRAP_NONE;
    case 0xD51C4100: /* SP_EL1: EL2+ only; undef at EL0/EL1
                        (qemu-system o_sysreg caught the old allow) */
        sysreg_trap_exc(st, insn, pc, is_read);
        return DBT_TRAP_NONE;
    case 0xD5184020: RW(st->sys.elr_el1);
    case 0xD5184000: /* SPSR_EL1: mask to implemented PSTATE bits */
        if (is_read) set_rt(st, rt, st->sys.spsr_el1);
        else st->sys.spsr_el1 = val & 0xF00003C5ull;
        return DBT_TRAP_NONE;
    case 0xD5185200: RW(st->sys.esr_el1);
    case 0xD5186000: RW(st->sys.far_el1);
    case 0xD518C000: /* VBAR_EL1 */
        if (is_read) set_rt(st, rt, st->sys.vbar_el1);
        else st->sys.vbar_el1 = val & ~0x7FFull;
        return DBT_TRAP_NONE;
    case 0xD5181000: { /* SCTLR_EL1 */
        if (is_read) { set_rt(st, rt, st->sys.sctlr_el1); return DBT_TRAP_NONE; }
        uint64_t nv = (val & SCTLR_WRITABLE) | SCTLR_RES1;
        if (nv != st->sys.sctlr_el1) {
            st->sys.sctlr_el1 = nv;
            /* M/A/WXN/SA change emitted memory sequences: flush. */
            inv(hooks, DBT_SYS_INV_ALL_LOCAL, 0, 0);
        }
        return DBT_TRAP_NONE;
    }
    case 0xD5182000: RW(st->sys.ttbr0_el1);
    case 0xD5182020: RW(st->sys.ttbr1_el1);
    case 0xD5182040: /* TCR_EL1 */
        if (is_read) set_rt(st, rt, st->sys.tcr_el1);
        else if (val != st->sys.tcr_el1) {
            st->sys.tcr_el1 = val;
            inv(hooks, DBT_SYS_INV_ALL_LOCAL, 0, 0);
        }
        return DBT_TRAP_NONE;
    case 0xD518A200: /* MAIR_EL1 */
        if (is_read) set_rt(st, rt, st->sys.mair_el1);
        else if (val != st->sys.mair_el1) {
            st->sys.mair_el1 = val;
            inv(hooks, DBT_SYS_INV_TLB_ALL, 0, 0);
        }
        return DBT_TRAP_NONE;
    case 0xD518A300: RW(st->sys.amair_el1);
    case 0xD5181040: /* CPACR_EL1: FPEN change flushes blocks (FP
                        trap behaviour is baked at translate time) */
        if (is_read) set_rt(st, rt, st->sys.cpacr_el1);
        else if ((val ^ st->sys.cpacr_el1) & (3ull << 20)) {
            st->sys.cpacr_el1 = val & (3ull << 20);
            inv(hooks, DBT_SYS_INV_ALL_LOCAL, 0, 0);
        } else st->sys.cpacr_el1 = val & (3ull << 20);
        return DBT_TRAP_NONE;
    case 0xD518E100: /* CNTKCTL_EL1: EL0 timer gating is baked into
                        translated CNTVCT reads; flush on change */
        if (is_read) set_rt(st, rt, st->sys.cntkctl_el1);
        else if (val != st->sys.cntkctl_el1) {
            st->sys.cntkctl_el1 = val;
            inv(hooks, DBT_SYS_INV_ALL_LOCAL, 0, 0);
        }
        return DBT_TRAP_NONE;
    case 0xD518D080: RW(st->sys.tpidr_el1);
    case 0xD518D020: RW(st->sys.contextidr_el1);
    case 0xD5187400: RW(st->sys.par_el1);
    case 0xD5185100: RW(st->sys.afsr0_el1);
    case 0xD5185120: RW(st->sys.afsr1_el1);
    case 0xD5180000: RO(ID_MIDR);
    case 0xD51800A0: /* MPIDR_EL1 */
        RO(0x80000000ull | (st->sys.cpu_id & 0xFF) |
           ((cb && cb->psci_cpu_on) ? 0 : (1ull << 30)));
    case 0xD51800C0: RO(0);                    /* REVIDR_EL1 */
    case 0xD5180400: RO(ID_PFR0);
    case 0xD5180420: RO(ID_PFR1);
    case 0xD5180440: RO(0);                    /* ID_AA64PFR2 */
    case 0xD5180480: RO(0);                    /* ID_AA64ZFR0 (no SVE) */
    case 0xD51804A0: RO(0);                    /* ID_AA64SMFR0 (no SME) */
    case 0xD51804E0: RO(0);                    /* ID_AA64FPFR0 (no FP8) */
    case 0xD5180500: RO(0);                    /* ID_AA64DFR0 (no debug/PMU) */
    case 0xD5180520: RO(0);                    /* ID_AA64DFR1 */
    case 0xD5180540: RO(0);                    /* ID_AA64DFR2 */
    case 0xD5180580: RO(0);                    /* ID_AA64AFR0 */
    case 0xD51805A0: RO(0);                    /* ID_AA64AFR1 */
    case 0xD5180600: RO(ID_ISAR0);
    case 0xD5180620: RO(ID_ISAR1);
    case 0xD5180640: RO(0);                    /* ID_AA64ISAR2 */
    case 0xD5180660: RO(0);                    /* ID_AA64ISAR3 */
    case 0xD5180700: RO(ID_MMFR0);
    case 0xD5180720: RO(ID_MMFR1);
    case 0xD5180740: RO(ID_MMFR2);
    case 0xD5180760: RO(0);                    /* ID_AA64MMFR3 */
    case 0xD5180780: RO(0);                    /* ID_AA64MMFR4 */
    /* AArch32 ID regs (kernel reads some for compat hwcap): RAZ is
     * wrong for a few (ID_PFR0 etc.) but Linux only uses them to
     * build 32-bit hwcaps; no AArch32 execution exists here. Give
     * plausible values for the ones with feature meaning. */
    case 0xD5180100: RO(0x00000131ull);        /* ID_PFR0 */
    case 0xD5180120: RO(0x00000011ull);        /* ID_PFR1 */
    case 0xD5180140: RO(0);                    /* ID_DFR0 */
    case 0xD5180160: RO(0);                    /* ID_AFR0 */
    case 0xD5180180: RO(0x00000105ull);        /* ID_MMFR0 */
    case 0xD51801A0: RO(0x20000000ull);        /* ID_MMFR1 */
    case 0xD51801C0: RO(0x01260000ull);        /* ID_MMFR2 */
    case 0xD51801E0: RO(0x02102211ull);        /* ID_MMFR3 */
    case 0xD51802C0: RO(0);                    /* ID_MMFR4 */
    case 0xD5180200: RO(0x02101110ull);        /* ID_ISAR0 */
    case 0xD5180220: RO(0x13112111ull);        /* ID_ISAR1 */
    case 0xD5180240: RO(0x21232041ull);        /* ID_ISAR2 */
    case 0xD5180260: RO(0x11112131ull);        /* ID_ISAR3 */
    case 0xD5180280: RO(0x00011131ull);        /* ID_ISAR4 */
    case 0xD51802A0: RO(0x00000011ull);        /* ID_ISAR5 */
    case 0xD5180300: RO(0x10110222ull);        /* MVFR0 */
    case 0xD5180320: RO(0x00013111ull);        /* MVFR1 */
    case 0xD5180340: RO(0x00000043ull);        /* MVFR2 */
    case 0xD5190020: RO(0x01240003ull);        /* CLIDR_EL1 */
    case 0xD5190000: RO(0xE0000000ull | (511ull << 13) | (7ull << 3) | 2);
    case 0xD51A0000: RW(st->sys.csselr_el1);   /* CSSELR_EL1 */
    case 0xD51900E0: RO(0);                    /* AIDR_EL1 */
    /* Debug/perf: ID regs say absent; RAZ/WI storage so kernel
     * probe paths that touch them anyway do not undef. */
    case 0xD5100240: RW(st->sys.mdscr_el1);    /* MDSCR_EL1 */
    case 0xD5101080: /* OSLAR_EL1 write-only */
        if (!is_read) return DBT_TRAP_NONE;
        break;
    case 0xD5101180: RO(0);                    /* OSLSR_EL1: unlocked */
    case 0xD5101380: /* OSDLR_EL1: write-ignore, read 0 (clear_os_lock) */
        if (is_read) set_rt(st, rt, 0);
        return DBT_TRAP_NONE;
    case 0xD5101480: RO(0);                    /* DBGPRCR_EL1 */
    case 0xD51B9C00: /* PMCR_EL0 */
        if (is_read) set_rt(st, rt, st->sys.pmcr_el0);
        else st->sys.pmcr_el0 = val & 0xFF;
        return DBT_TRAP_NONE;
    case 0xD51B9C20: RW(st->sys.pmcntenset_el0); /* PMCNTENSET_EL0 */
    case 0xD51B9C40: RO(0);                    /* PMCNTENCLR_EL0 read */
    case 0xD51B9C60: RO(0);                    /* PMOVSCLR_EL0 */
    case 0xD51B9CA0: RW(st->sys.pmselr_el0);   /* PMSELR_EL0 */
    case 0xD51B9D00: RO(0);                    /* PMCCNTR_EL0 */
    case 0xD51B9D20: RW(st->sys.pmxevtyper_el0);
    case 0xD51B9D40: RO(0);                    /* PMXEVCNTR_EL0 */
    case 0xD51B9E00: RW(st->sys.pmuserenr_el0);/* PMUSERENR_EL0 */
    case 0xD5189E20: RW(st->sys.pminten_el1);  /* PMINTENSET_EL1 */
    case 0xD5189E40: /* PMINTENCLR_EL1 */
        if (is_read) set_rt(st, rt, st->sys.pminten_el1);
        else st->sys.pminten_el1 &= ~val;
        return DBT_TRAP_NONE;
    default:
        break;
    }
#undef RW
#undef RO
    undef_exc(st, insn, pc);
    return DBT_TRAP_NONE;
}

dbt_trap_kind dbt_sys_handle_insn(dbt_state *st,
                                  const dbt_sys_callbacks *cb,
                                  const dbt_sys_hooks *hooks,
                                  uint32_t insn, uint64_t pc)
{
    /* FP/SIMD trap takes priority over decode classification: the
     * DBT exits here for FP kinds it baked as trapped, and for any
     * FP encoding the decoder lumped into UNIMPL. */
    if (dbt_sys_fp_trapped(st) && dbt_sys_is_fp_insn(insn)) {
        dbt_sys_fp_trap(st, pc);
        return DBT_TRAP_NONE;
    }
    /* Exception generation: 11010100 opc imm16 op2 LL */
    if ((insn & 0xFF000000u) == 0xD4000000u) {
        unsigned opc = (insn >> 21) & 7, ll = insn & 3;
        unsigned imm = (insn >> 5) & 0xFFFF;
        if (((insn >> 2) & 7) != 0) { undef_exc(st, insn, pc); return DBT_TRAP_NONE; }
        if (opc == 0 && ll == 1) { /* SVC */
            /* Always-on tracing (see dbt.h): record before exception
             * entry overwrites EL/PC. x8 = Linux syscall nr. */
            uint64_t nr = st->x[8];
            st->sys.svc_count++;
            st->sys.svc_last_nr = nr;
            st->sys.svc_last_pc = pc;
            st->sys.svc_hist[nr < 511 ? nr : 511]++;
            st->sys.svc_ring[st->sys.svc_ring_head].nr = nr;
            st->sys.svc_ring[st->sys.svc_ring_head].pc = pc;
            st->sys.svc_ring[st->sys.svc_ring_head].x0 = st->x[0];
            st->sys.svc_ring[st->sys.svc_ring_head].el = st->sys.el;
            st->sys.svc_ring_head = (st->sys.svc_ring_head + 1) & 15;
            dbt_sys_exception_entry(st, DBT_SYS_EXC_SYNC, 0x15, imm, 0,
                                    pc + 4);
            return DBT_TRAP_NONE;
        }
        if (opc == 0 && ll == 2) return handle_hvc(st, cb, insn, pc);
        if (opc == 0 && ll == 3) { /* SMC: embedder trap */
            st->pc = pc;
            st->trap_kind = DBT_TRAP_SMC;
            st->trap_insn = insn;
            return DBT_TRAP_SMC;
        }
        if (opc == 1 && ll == 0) { /* BRK */
            dbt_sys_exception_entry(st, DBT_SYS_EXC_SYNC, 0x3C, imm, 0, pc);
            return DBT_TRAP_NONE;
        }
        if (opc == 2 && ll == 0) { /* HLT: semihosting / embedder exit */
            st->pc = pc;
            st->trap_kind = DBT_TRAP_HLT;
            st->trap_insn = insn;
            return DBT_TRAP_HLT;
        }
        undef_exc(st, insn, pc);
        return DBT_TRAP_NONE;
    }
    if (insn == 0xD69F03E0u) { /* ERET */
        if (st->sys.el == 0) { undef_exc(st, insn, pc); return DBT_TRAP_NONE; }
        if (!dbt_sys_eret(st)) { undef_exc(st, insn, pc); return DBT_TRAP_NONE; }
        dbt_sys_poll_irq(st, cb); /* ERET unmask point (see DAIF) */
        return DBT_TRAP_NONE;
    }
    if ((insn & 0xFF000000u) != 0xD5000000u) {
        undef_exc(st, insn, pc);
        return DBT_TRAP_NONE;
    }
    /* System space. */
    if ((insn & 0xFFFFF01Fu) == 0xD503201Fu) { /* HINT */
        unsigned imm7 = (insn >> 5) & 0x7F;
        st->pc = pc + 4;
        if (imm7 == 3) { /* WFI */
            if (st->sys.el == 0 && !(st->sys.sctlr_el1 & SCTLR_NTWI)) {
                dbt_sys_exception_entry(st, DBT_SYS_EXC_SYNC, 0x01, 0,
                                        0, pc);
                return DBT_TRAP_NONE;
            }
            st->sys.wfi_count++;
            st->trap_kind = DBT_TRAP_WFI;
            st->trap_insn = insn;
            return DBT_TRAP_WFI;
        }
        if (imm7 == 2 && st->sys.el == 0 &&
            !(st->sys.sctlr_el1 & SCTLR_NTWE)) { /* WFE trap */
            dbt_sys_exception_entry(st, DBT_SYS_EXC_SYNC, 0x01, 1, 0, pc);
            return DBT_TRAP_NONE;
        }
        if (imm7 == 2) { /* WFE (Phase 5 event register) */
            if (__atomic_load_n(&st->sys.event_reg, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&st->sys.event_reg, 0, __ATOMIC_RELEASE);
                return DBT_TRAP_NONE;
            }
            if (cb && cb->sev_broadcast) {
                /* Multicore: sleep in the embedder until SEV/IRQ.
                 * trap_insn distinguishes WFE from WFI. Spurious
                 * wake is architecturally allowed. */
                st->sys.wfi_count++;
                st->trap_kind = DBT_TRAP_WFI;
                st->trap_insn = insn;
                return DBT_TRAP_WFI;
            }
            return DBT_TRAP_NONE; /* single vCPU: spurious wake */
        }
        if (imm7 == 4 || imm7 == 5) { /* SEV / SEVL */
            __atomic_store_n(&st->sys.event_reg, 1, __ATOMIC_RELEASE);
            if (imm7 == 4 && cb && cb->sev_broadcast)
                cb->sev_broadcast(cb->opaque); /* SEVL is local */
            return DBT_TRAP_NONE;
        }
        return DBT_TRAP_NONE; /* NOP/YIELD/PAC/BTI hints */
    }
    if ((insn & 0xFFFFF01Fu) == 0xD503301Fu) { /* barriers/CLREX/SB */
        st->pc = pc + 4;
        /* DSB completes TLB/IC maintenance: flush the runtime's
         * deferred cross-vCPU broadcasts before the guest
         * resumes (lane B). Interpreter oracle passes NULL hooks
         * (no queue); DMB/ISB/CLREX/SB do not complete
         * maintenance and do not flush. Translated code only
         * exits here when the pending flag is nonzero, so this
         * is not a per-DSB dispatcher tax. */
        if (dbt_sys_is_dsb(insn) && hooks && hooks->barrier)
            hooks->barrier(hooks->opaque, insn);
        return DBT_TRAP_NONE;
    }
    /* MSR immediate (PSTATE): DAIFSet/Clr, SPSel, PAN/UAO/DIT/SSBS/TCO
     * (the latter are not advertised; stored as no-ops so a kernel
     * that writes them under an alternative does not undef). */
    if ((insn & 0xFFFFF0FFu) == 0xD50340DFu ||
        (insn & 0xFFFFF0FFu) == 0xD50340FFu) {
        unsigned imm4 = (insn >> 8) & 0xF;
        st->pc = pc + 4;
        if (st->sys.el == 0) { undef_exc(st, insn, pc); return DBT_TRAP_NONE; }
        if ((insn & 0x20u) == 0) st->sys.daif |= imm4;  /* DAIFSet */
        else st->sys.daif &= ~imm4;                    /* DAIFClr */
        st->sys.daif &= 0xF;
        if (insn & 0x20u) dbt_sys_poll_irq(st, cb); /* unmask point */
        return DBT_TRAP_NONE;
    }
    if ((insn & 0xFFFFFE1Fu) == 0xD500401Fu) { /* SPSel imm */
        st->pc = pc + 4;
        if (st->sys.el == 0) { undef_exc(st, insn, pc); return DBT_TRAP_NONE; }
        dbt_sys_sync_sp(st);
        st->sys.spsel = (insn >> 8) & 1;
        load_bank_sp(st);
        return DBT_TRAP_NONE;
    }
    if ((insn & 0xFFF8F01Fu) == 0xD500401Fu) {
        /* Other MSR-immediate PSTATE fields (PAN/UAO/DIT/SSBS/TCO):
         * no-op store. */
        st->pc = pc + 4;
        if (st->sys.el == 0) undef_exc(st, insn, pc);
        return DBT_TRAP_NONE;
    }
    unsigned l = (insn >> 21) & 1;
    if (l == 0 && ((insn >> 19) & 3) != 3) {
        /* SYS (op0 = 01): TLBI/AT/DC/IC. MSR register has op0=11
         * (bit19 set with bit20); SYS has bit20=0. */
        if (!((insn >> 20) & 1))
            return handle_sys_op(st, cb, hooks, insn, pc);
    }
    if (((insn >> 20) & 1) && ((insn >> 22) & 3) == 0)
        return handle_sysreg(st, cb, hooks, insn, pc);
    if (l == 1 && !((insn >> 20) & 1)) {
        /* SYSL: implementation-defined read; undef. */
        undef_exc(st, insn, pc);
        return DBT_TRAP_NONE;
    }
    undef_exc(st, insn, pc);
    return DBT_TRAP_NONE;
}
