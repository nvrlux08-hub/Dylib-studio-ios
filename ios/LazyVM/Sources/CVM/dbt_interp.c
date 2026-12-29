/* LazyDBT reference interpreter. See dbt_interp.h for the contract.
 *
 * Coverage (v1, matching DESIGN.md): integer DP imm/reg (shifted +
 * extended), move-wide, bitfield/extract, multiply/divide, CRC32,
 * conditional select/compare, ADC/SBC, branches (direct/indirect/
 * conditional/compare-and-branch/test-and-branch), loads/stores (all
 * addressing modes, pairs, literal, sign-extending, exclusives, LSE
 * atomics basics, CAS/CASP), FP scalar (arith, compare, convert, move,
 * min/max, sqrt, fused, FRINT, half precision via float), AdvSIMD
 * common (three-same int/FP, two-reg misc, shift-by-imm, modified
 * immediate, three-different widening, across-lanes, scalar forms,
 * DUP/INS/UMOV/SMOV/EXT/ZIP/UZP/TRN, LD/ST structure multi +
 * single-lane LD1-LD4/ST1-ST4 + LDxR replicate), MRS/MSR
 * NZCV/FPCR/FPSR, HINT/barriers as NOP.
 * Everything else traps precisely: DBT_TRAP_UNIMPLEMENTED (encoding not
 * covered / unallocated) or DBT_TRAP_SYSTEM (privileged/system), with
 * pc + raw encoding in state. Never silently misexecute.
 *
 * Known oracle limits (documented, not hidden):
 *  - FP arithmetic uses host IEEE float/double. NaN payload propagation
 *    follows the host; FPCR.DN (default NaN) is honoured. FPCR.FZ
 *    (S/D denormal flush in+out, FPSR.IDC on flushed input, UFC on
 *    flushed output) and FPCR.FZ16 (same for half data-processing,
 *    but no IDC, and FCVT to/from half is exempt) are modelled, as
 *    is FPCR.RMode including half narrowing. Estimate instructions
 *    (FRECPE/FRSQRTE/URECPE/URSQRTE) are exact, not the ARM estimate
 *    table. BFCVT/BFCVTN narrowing is round-to-nearest-even here
 *    regardless of RMode. FPCR bits this oracle does not model
 *    (AHP, Stride/Len, trap enables, EBF, AFP AH/NEP/FIZ, RES0) are
 *    masked to zero on the interpreter MSR/MRS FPCR path; the DBT
 *    path (dbt_emit.c, host FPCR pass-through) and the system-mode
 *    path (dbt_sys.c) do not mask yet, so a guest setting those bits
 *    can still diverge DBT-vs-interpreter until those paths mask
 *    too. FPSR cumulative flags are mapped from host exception
 *    flags (IOC/DZC/OFC/UFC/IXC) plus modelled IDC; FPSR.QC (bit 27)
 *    is set when a saturating AdvSIMD op clamps.
 *  - Multicore (Phase 5, system mode): a shared exclusive-monitor
 *    registry keyed by PA + a global atomic lock around LSE/CAS/
 *    STXR read-modify-write make interpreter vCPUs on host threads
 *    coherent with each other. Mixing interpreter and DBT vCPUs on
 *    one guest is NOT coherent (DBT uses host monitors/atomics and
 *    does not clear interpreter reservations); run all vCPUs in
 *    one mode. EL0 mode stays single-threaded exact.
 *  - Unaligned accesses are permitted (SCTLR.A=0 EL0 semantics).
 *  - SP alignment is not checked (SCTLR.SA=0 semantics).
 */
#include "dbt_interp.h"

#include <string.h>
#include <math.h>
#include <fenv.h>
#include <limits.h>

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static uint64_t mask_w(unsigned w) { return w >= 64 ? ~0ull : ((1ull << w) - 1); }

static uint64_t sext(uint64_t v, unsigned bits)
{
    if (bits >= 64) return v;
    v &= (1ull << bits) - 1;
    uint64_t m = 1ull << (bits - 1);
    return (v ^ m) - m;
}

static int64_t sext_i(uint64_t v, unsigned bits) { return (int64_t)sext(v, bits); }

/* Register access: r==31 is SP when sp_ok, else XZR. */
static uint64_t get_x(const interp_ctx *c, unsigned r, bool sp_ok)
{
    if (r == 31) return sp_ok ? c->st.sp : 0;
    return c->st.x[r];
}
static void set_x(interp_ctx *c, unsigned r, uint64_t v, bool sp_ok)
{
    if (r == 31) { if (sp_ok) c->st.sp = v; return; }
    c->st.x[r] = v;
}
/* W register write zero-extends. */
static void set_w(interp_ctx *c, unsigned r, uint32_t v, bool sp_ok)
{
    set_x(c, r, v, sp_ok);
}

static uint64_t get_vlo(const interp_ctx *c, unsigned r) { return (uint64_t)c->st.v[r]; }
static uint64_t get_vhi(const interp_ctx *c, unsigned r) { return (uint64_t)(c->st.v[r] >> 64); }
static void set_v(interp_ctx *c, unsigned r, __uint128_t v) { c->st.v[r] = v; }
static void set_vlo(interp_ctx *c, unsigned r, uint64_t v) { c->st.v[r] = v; } /* zero hi */
static uint64_t get_lane(const interp_ctx *c, unsigned r, unsigned esize, unsigned idx)
{
    __uint128_t v = c->st.v[r];
    unsigned sh = idx * esize;
    if (esize == 64) return sh ? get_vhi(c, r) : get_vlo(c, r);
    return (uint64_t)(v >> sh) & mask_w(esize);
}
static void set_lane(interp_ctx *c, unsigned r, unsigned esize, unsigned idx, uint64_t val)
{
    unsigned sh = idx * esize;
    __uint128_t m = (__uint128_t)mask_w(esize) << sh;
    c->st.v[r] = (c->st.v[r] & ~m) | (((__uint128_t)(val & mask_w(esize))) << sh);
}

static bool cond_holds(uint64_t nzcv, unsigned cond)
{
    bool n = (nzcv >> 31) & 1, z = (nzcv >> 30) & 1;
    bool cc = (nzcv >> 29) & 1, v = (nzcv >> 28) & 1;
    bool r;
    switch (cond >> 1) {
    case 0: r = z; break;                 /* EQ/NE */
    case 1: r = cc; break;                /* CS/CC */
    case 2: r = n; break;                 /* MI/PL */
    case 3: r = v; break;                 /* VS/VC */
    case 4: r = cc && !z; break;          /* HI/LS */
    case 5: r = (n == v); break;          /* GE/LT */
    case 6: r = (n == v) && !z; break;    /* GT/LE */
    default: r = true; break;             /* AL/NV */
    }
    if ((cond & 1) && cond != 0xF) r = !r;
    return r;
}

static uint64_t nzcv_of(bool n, bool z, bool cc, bool v)
{
    return ((uint64_t)n << 31) | ((uint64_t)z << 30) |
           ((uint64_t)cc << 29) | ((uint64_t)v << 28);
}

/* Add with carry at width w (32/64). Returns result (masked); if nzcv
 * non-NULL, stores flags. This is the ARM AddWithCarry pseudocode. */
static uint64_t add_carry(uint64_t x, uint64_t y, unsigned carry, unsigned w,
                          uint64_t *nzcv)
{
    uint64_t m = mask_w(w);
    x &= m; y &= m;
    __uint128_t usum = (__uint128_t)x + y + carry;
    uint64_t r = (uint64_t)usum & m;
    if (nzcv) {
        bool n = (r >> (w - 1)) & 1;
        bool z = r == 0;
        bool cc = (usum >> w) != 0;
        /* signed overflow: sign(x)==sign(y) && sign(r)!=sign(x), with
         * carry-in folded in via the standard identity below. */
        uint64_t sx = sext(x, w), sy = sext(y, w);
        __int128 ssum = (__int128)(int64_t)sx + (int64_t)sy + (int)carry;
        bool v = ssum != (__int128)sext_i(r, w);
        *nzcv = nzcv_of(n, z, cc, v);
    }
    return r;
}

static uint64_t shift_reg(uint64_t v, unsigned type, unsigned amt, unsigned w)
{
    v &= mask_w(w);
    amt &= (w - 1);
    switch (type) {
    case 0: return (v << amt) & mask_w(w);                          /* LSL */
    case 1: return v >> amt;                                        /* LSR */
    case 2: return (uint64_t)(sext_i(v, w) >> amt) & mask_w(w);     /* ASR */
    default: /* ROR */ return amt ? ((v >> amt) | (v << (w - amt))) & mask_w(w) : v;
    }
}

/* Extend register value per option (UXTB..SXTX), then shift left. */
static uint64_t extend_reg(uint64_t v, unsigned option, unsigned sh)
{
    unsigned bits = 8u << (option & 3); /* 8,16,32,64 */
    if (option & 4) v = sext(v, bits);
    else v &= mask_w(bits);
    return v << sh;
}

/* DecodeBitMasks: returns false if unallocated. */
static bool decode_bitmask(unsigned sf, unsigned n, unsigned immr, unsigned imms,
                           uint64_t *out)
{
    unsigned len;
    uint32_t levels;
    if (n) { len = 6; }
    else {
        unsigned x = (~imms) & 0x3F;
        if (x == 0) return false;
        /* highest set bit of ~imms determines element size */
        len = 31 - __builtin_clz(x);        /* position of highest 1 */
        if (len < 1) return false;
    }
    unsigned esize = 1u << len;
    if (!sf && esize == 64) return false;
    levels = esize - 1;
    unsigned s = imms & levels;
    unsigned r = immr & levels;
    if (s == levels) return false;          /* reserved */
    uint64_t welem = mask_w(s + 1);
    /* rotate right by r within esize */
    if (r) welem = ((welem >> r) | (welem << (esize - r))) & mask_w(esize);
    uint64_t res = 0;
    for (unsigned i = 0; i < 64; i += esize) res |= welem << i;
    *out = sf ? res : (res & 0xFFFFFFFFull);
    return true;
}

/* ------------------------------------------------------------------ */
/* Guest memory                                                        */
/* ------------------------------------------------------------------ */

/* Translate + bounds-check [addr, addr+n). On success *host points into
 * guest RAM (wrap mode: returns false with *host NULL but *ok_wrap set
 * via separate path — see mem_read/mem_write byte loops). */
static bool mem_check(interp_ctx *c, uint64_t addr, uint64_t n, uint8_t **host)
{
    uint64_t off = addr - c->base;
    if (off < c->size && n <= c->size - off) {
        *host = c->mem + off;
        return true;
    }
    return false;
}

static dbt_trap_kind mem_fault(interp_ctx *c, uint32_t insn, uint64_t addr)
{
    c->st.trap_kind = DBT_TRAP_MEM_FAULT;
    c->st.trap_insn = insn;
    c->st.fault_addr = addr;
    return DBT_TRAP_MEM_FAULT;
}

static bool wrap_active(const interp_ctx *c)
{
    return c->wrap_mask && c->size && (c->size & (c->size - 1)) == 0;
}

/* ---- Phase 5 shared exclusive monitor (system mode) ----
 * Reservations keyed by PA (VA in EL0 mode, unused there), one per
 * vCPU. Any vCPU store clears peer reservations overlapping the
 * stored range (global monitor). LSE/CAS/STXR hold excl_lock across
 * read-modify-write so interpreter threads cannot lose updates.
 * Spinlock via atomics: freestanding-safe, uncontended in the
 * common single-vCPU case (fast path checks excl_any first). */
static volatile int excl_lock_v;
static volatile int excl_any;
static struct { bool valid; uint64_t addr; unsigned size; unsigned cpu; }
    excl_res[16];
static void excl_lock(void) {
    while (__atomic_exchange_n(&excl_lock_v, 1, __ATOMIC_ACQUIRE)) ;
}
static void excl_unlock(void) {
    __atomic_store_n(&excl_lock_v, 0, __ATOMIC_RELEASE);
}
static void excl_clear_peers_locked(unsigned cpu, uint64_t addr,
                                    unsigned n) {
    bool any = false;
    for (int i = 0; i < 16; i++) {
        if (!excl_res[i].valid) continue;
        if (excl_res[i].cpu != cpu &&
            addr < excl_res[i].addr + excl_res[i].size &&
            excl_res[i].addr < addr + n)
            excl_res[i].valid = false;
        if (excl_res[i].valid) any = true;
    }
    __atomic_store_n(&excl_any, any ? 1 : 0, __ATOMIC_RELEASE);
}
static void excl_clear_self(interp_ctx *c) {
    c->excl_valid = false;
    if (!c->system_mode) return;
    if (!__atomic_load_n(&excl_any, __ATOMIC_ACQUIRE)) return;
    excl_lock();
    for (int i = 0; i < 16; i++)
        if (excl_res[i].valid &&
            excl_res[i].cpu == (unsigned)c->st.sys.cpu_id)
            excl_res[i].valid = false;
    excl_clear_peers_locked(~0u, 0, 0); /* recompute excl_any */
    excl_unlock();
}
/* PA of a guest VA for monitor keying (system mode); VA itself if
 * the walk fails (the access itself will raise the abort). */
static uint64_t excl_pa(interp_ctx *c, uint64_t va, bool write,
                        bool *walk_ok) {
    if (!c->system_mode) { *walk_ok = true; return va; }
    dbt_sys_walk_result w = dbt_sys_walk(&c->st, c->sys_cb, va,
        write ? DBT_SYS_ACC_WRITE : DBT_SYS_ACC_READ,
        (unsigned)c->st.sys.el);
    *walk_ok = w.ok;
    return w.ok ? w.pa : va;
}

/* Read n (1..16) bytes little-endian into buf. Returns trap kind. */
static dbt_trap_kind mem_read(interp_ctx *c, uint32_t insn, uint64_t addr,
                              unsigned n, uint8_t *buf)
{
    if (c->system_mode) {
        /* Abort raised inside (pc = vector); MEM_FAULT is the signal
         * to interp_step that the guest took an exception. */
        bool ok = dbt_sys_mem_access(&c->st, c->sys_cb, addr, n, false,
                                     buf, c->mem_align, c->st.pc,
                                     c->mem_unpriv);
        c->mem_align = 0; c->mem_unpriv = false;
        (void)insn;
        return ok ? DBT_TRAP_NONE : DBT_TRAP_MEM_FAULT;
    }
    uint8_t *host;
    if (mem_check(c, addr, n, &host)) { memcpy(buf, host, n); return DBT_TRAP_NONE; }
    if (wrap_active(c)) {
        uint64_t m = c->size - 1;
        for (unsigned i = 0; i < n; i++)
            buf[i] = c->mem[(addr - c->base + i) & m];
        return DBT_TRAP_NONE;
    }
    return mem_fault(c, insn, addr);
}

static dbt_trap_kind mem_write(interp_ctx *c, uint32_t insn, uint64_t addr,
                               unsigned n, const uint8_t *buf)
{
    if (c->system_mode) {
        bool ok = dbt_sys_mem_access(&c->st, c->sys_cb, addr, n, true,
                                     (uint8_t *)buf, c->mem_align,
                                     c->st.pc, c->mem_unpriv);
        (void)insn;
        if (ok && __atomic_load_n(&excl_any, __ATOMIC_ACQUIRE)) {
            /* Global monitor: this store clears peer reservations
             * on the stored PA range. */
            uint64_t pa = c->st.sys.last_store_pa;
            unsigned sz = (unsigned)c->st.sys.last_store_size;
            if (sz) {
                if (!c->excl_lock_held) excl_lock();
                excl_clear_peers_locked((unsigned)c->st.sys.cpu_id,
                                        pa, sz);
                if (!c->excl_lock_held) excl_unlock();
            }
        }
        return ok ? DBT_TRAP_NONE : DBT_TRAP_MEM_FAULT;
    }
    uint8_t *host;
    if (mem_check(c, addr, n, &host)) { memcpy(host, buf, n); return DBT_TRAP_NONE; }
    if (wrap_active(c)) {
        uint64_t m = c->size - 1;
        for (unsigned i = 0; i < n; i++)
            c->mem[(addr - c->base + i) & m] = buf[i];
        return DBT_TRAP_NONE;
    }
    return mem_fault(c, insn, addr);
}

static dbt_trap_kind mem_read_int(interp_ctx *c, uint32_t insn, uint64_t addr,
                                  unsigned n, uint64_t *out)
{
    uint8_t buf[8] = {0};
    dbt_trap_kind t = mem_read(c, insn, addr, n, buf);
    if (t) return t;
    uint64_t v = 0;
    memcpy(&v, buf, n); /* host is little-endian on supported targets;
                            byte-assemble to be safe below if not */
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap64(v) >> (64 - 8 * n);
#endif
    *out = v;
    return DBT_TRAP_NONE;
}

static dbt_trap_kind mem_write_int(interp_ctx *c, uint32_t insn, uint64_t addr,
                                   unsigned n, uint64_t v)
{
    uint8_t buf[8];
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    uint64_t bv = __builtin_bswap64(v << (64 - 8 * n));
    memcpy(buf, &bv, 8);
#else
    memcpy(buf, &v, 8);
#endif
    return mem_write(c, insn, addr, n, buf);
}

static dbt_trap_kind trap(interp_ctx *c, dbt_trap_kind k, uint32_t insn)
{
    c->st.trap_kind = k;
    c->st.trap_insn = insn;
    return k;
}
#define UNIMPL() return trap(c, DBT_TRAP_UNIMPLEMENTED, insn)
#define SYSTEM() return trap(c, DBT_TRAP_SYSTEM, insn)

/* ------------------------------------------------------------------ */
/* FP helpers                                                          */
/* ------------------------------------------------------------------ */
/* FP type field: 0=single, 1=double, 3=half. */

static float half_to_float(uint16_t h)
{
    unsigned sign = (h >> 15) & 1, exp = (h >> 10) & 0x1F, frac = h & 0x3FF;
    uint32_t bits;
    if (exp == 0) {
        if (frac == 0) bits = sign << 31;
        else { /* denormal: normalize */
            int e = -14;
            while (!(frac & 0x400)) { frac <<= 1; e--; }
            frac &= 0x3FF;
            bits = (sign << 31) | ((uint32_t)(e + 127) << 23) | (frac << 13);
        }
    } else if (exp == 31) {
        bits = (sign << 31) | (0xFFu << 23) | (frac << 13);
    } else {
        bits = (sign << 31) | ((uint32_t)(exp - 15 + 127) << 23) | (frac << 13);
    }
    float f; memcpy(&f, &bits, 4); return f;
}

static uint16_t float_to_bf16(float f);

/* FPCR fields this oracle models. Everything else (AHP bit26,
 * Stride/Len, IDE/EBF/trap-enable bits, AFP AH/NEP/FIZ bits2:0,
 * RES0) reads as zero on the interpreter MSR/MRS path: masking is
 * the honest route for unmodelled/unadvertised bits. The DBT path
 * (dbt_emit.c host pass-through) and system-mode path (dbt_sys.c)
 * do not mask yet -- documented divergence until they do. */
#define FPCR_DN    (1ull << 25)
#define FPCR_FZ    (1ull << 24)
#define FPCR_FZ16  (1ull << 19)
#define FPCR_MODELLED_MASK \
    (FPCR_DN | FPCR_FZ | (3ull << 22) /* RMode */ | FPCR_FZ16)
/* FPSR cumulative bits. */
#define FPSR_IOC (1ull << 0)
#define FPSR_DZC (1ull << 1)
#define FPSR_OFC (1ull << 2)
#define FPSR_UFC (1ull << 3)
#define FPSR_IXC (1ull << 4)
#define FPSR_IDC (1ull << 7)

/* Map host exception flags into FPSR cumulative bits and clear the
 * host flags, so each lane/result harvests only its own flags.
 * suppress drops host UFC/IXC: a flushed denormal output sets UFC
 * only, never IXC, even when the unflushed result was inexact. */
static void fp_harvest(interp_ctx *c, bool suppress)
{
    int ex = fetestexcept(FE_ALL_EXCEPT);
    if (!ex) return;
    feclearexcept(FE_ALL_EXCEPT);
    if (ex & FE_INVALID)   c->st.fpsr |= FPSR_IOC;
    if (ex & FE_DIVBYZERO) c->st.fpsr |= FPSR_DZC;
    if (ex & FE_OVERFLOW)  c->st.fpsr |= FPSR_OFC;
    if (!suppress) {
        if (ex & FE_UNDERFLOW) c->st.fpsr |= FPSR_UFC;
        if (ex & FE_INEXACT)   c->st.fpsr |= FPSR_IXC;
    }
}

/* Narrow a double to half precision under an explicit rounding mode
 * (0=RN ties-even, 1=RP, 2=RM, 3=RZ), accumulating FPSR
 * OFC/UFC/IXC/IOC into *flags (NULL = no flags, for raw writes).
 * flush16 flushes a denormal/zero tiny result to signed zero with
 * UFC only. Exact integer arithmetic on the double significand, so
 * D->H does not double-round through float. Overflow delivers
 * inf or max-finite per mode/sign, with OFC only when the
 * exponent-unbounded rounded result exceeds max-finite (65519 RM
 * -> 65504 is IXC only; 70000 RM -> 65504 is OFC+IXC). Underflow
 * is tininess-before-rounding plus inexact. */
static uint16_t narrow_half(double v, unsigned rmode, bool flush16,
                            uint64_t *flags)
{
    uint64_t bits64; memcpy(&bits64, &v, 8);
    unsigned sign = (unsigned)(bits64 >> 63);
    unsigned efield = (unsigned)((bits64 >> 52) & 0x7FF);
    uint64_t frac = bits64 & ((1ull << 52) - 1);
    uint64_t fl = 0;
    uint16_t out;
    if (efield == 0x7FF) { /* inf / NaN (payload not preserved) */
        if (frac) {
            if (!(frac & (1ull << 51))) fl |= FPSR_IOC; /* sNaN */
            out = (uint16_t)((sign << 15) | 0x7E00);
        } else {
            out = (uint16_t)((sign << 15) | 0x7C00);
        }
        if (flags) *flags |= fl;
        return out;
    }
    if (v == 0.0) return (uint16_t)(sign << 15);
    int exp_v = (int)efield - 1023; /* floor(log2|v|); denorm double
                                       has efield 0, exp_v -1023 */
    if (exp_v >= 16) { /* overflow, unbounded result >> max-finite */
        fl |= FPSR_OFC | FPSR_IXC;
        bool inf = rmode == 0 || (rmode == 1 && !sign) ||
                   (rmode == 2 && sign);
        out = (uint16_t)((sign << 15) | (inf ? 0x7C00 : 0x7BFF));
        if (flags) *flags |= fl;
        return out;
    }
    if (exp_v <= -26) { /* |v| < 2^-25: below halfway to min denorm */
        bool up = (rmode == 1 && !sign) || (rmode == 2 && sign);
        fl |= FPSR_UFC | FPSR_IXC;
        out = (uint16_t)((sign << 15) | (up ? 1 : 0));
        if (flush16) { out = (uint16_t)(sign << 15); fl = FPSR_UFC; }
        if (flags) *flags |= fl;
        return out;
    }
    uint64_t sig = (1ull << 52) | frac;
    unsigned shift = exp_v >= -14 ? 42u : (unsigned)(28 - exp_v);
    uint64_t u = sig >> shift;
    uint64_t rem = sig & ((1ull << shift) - 1);
    uint64_t halfway = 1ull << (shift - 1);
    bool inexact = rem != 0;
    bool up;
    switch (rmode) {
    case 1: up = !sign && inexact; break;
    case 2: up = sign && inexact; break;
    case 3: up = false; break;
    default: up = rem > halfway || (rem == halfway && (u & 1)); break;
    }
    if (up) u++;
    if (inexact) {
        fl |= FPSR_IXC;
        if (exp_v < -14) fl |= FPSR_UFC; /* tiny + inexact */
    }
    if (exp_v == 15 && u >= 2048) { /* rounded past max-finite */
        fl |= FPSR_OFC | FPSR_IXC;
        bool inf = rmode == 0 || (rmode == 1 && !sign) ||
                   (rmode == 2 && sign);
        out = (uint16_t)((sign << 15) | (inf ? 0x7C00 : 0x7BFF));
        if (flags) *flags |= fl;
        return out;
    }
    if (exp_v < -14) {
        out = (uint16_t)u; /* denorm, or 0x0400 min-normal on round-up */
    } else {
        if (u == 2048) { u = 1024; exp_v++; } /* carried to next binade */
        out = (uint16_t)(((unsigned)(exp_v + 15) << 10) | (u - 1024));
    }
    if (flush16 && out < 0x0400) { /* denormal or zero tiny result */
        out = 0;
        fl = FPSR_UFC; /* flushed output: UFC only, IXC suppressed */
    }
    if (flags) *flags |= fl;
    return (uint16_t)((sign << 15) | out);
}

/* Flush a denormal FP input to signed zero when the governing
 * control is set: FZ for single/double (sets FPSR.IDC), FZ16 for
 * half data-processing (no IDC -- verified against qemu/native).
 * Callers that must not flush (FCVT from half, FABS/FNEG, FCSEL)
 * use the raw operand readers instead. */
static double fp_flush_in(interp_ctx *c, double v, unsigned esize)
{
    if (v == 0.0 || isnan(v) || isinf(v)) return v;
    double min_norm = esize == 16 ? 0x1p-14
                    : esize == 32 ? 0x1p-126 : 0x1p-1022;
    if (fabs(v) >= min_norm) return v;
    if (esize == 16) {
        if (!(c->st.fpcr & FPCR_FZ16)) return v;
    } else {
        if (!(c->st.fpcr & FPCR_FZ)) return v;
        c->st.fpsr |= FPSR_IDC;
    }
    return copysign(0.0, v);
}

static unsigned fp_type_esize(unsigned type)
{
    return type == 1 ? 64 : type == 0 ? 32 : 16;
}

/* Exact widening of an FP operand bit pattern to double. */
static double fp_bits_to_double(uint64_t bits, unsigned esize)
{
    if (esize == 64) { double d; memcpy(&d, &bits, 8); return d; }
    if (esize == 16) return half_to_float((uint16_t)bits);
    uint32_t b = (uint32_t)bits; float f; memcpy(&f, &b, 4); return f;
}

/* Read scalar FP operand as double (exact for S and H), flushing a
 * denormal input per FZ/FZ16. The raw form never flushes and never
 * sets IDC (FCVT from half, FABS/FNEG). */
static double get_fp_raw(const interp_ctx *c, unsigned r, unsigned type)
{
    return fp_bits_to_double(get_vlo(c, r), fp_type_esize(type));
}
static double get_fp(interp_ctx *c, unsigned r, unsigned type)
{
    return fp_flush_in(c, get_fp_raw(c, r, type), fp_type_esize(type));
}
static float get_f32(interp_ctx *c, unsigned r)
{
    return (float)get_fp(c, r, 0);
}

/* Result bit pattern for an FP write: applies FPCR.DN, RMode half
 * narrowing, and denormal-output flushing (FZ for S/D, FZ16 for
 * half unless conv -- FCVT to half is exempt from FZ16 output
 * flush, verified against qemu/native), and harvests host
 * exception flags into FPSR. A flushed output sets UFC only. */
static uint64_t fp_result_bits(interp_ctx *c, unsigned esize, double v,
                               bool conv)
{
    bool dn = (c->st.fpcr & FPCR_DN) != 0;
    if (esize == 16) {
        uint64_t flags = 0;
        bool flush16 = !conv && (c->st.fpcr & FPCR_FZ16) != 0;
        uint16_t h = narrow_half(v, (unsigned)((c->st.fpcr >> 22) & 3),
                                 flush16, &flags);
        if (dn && isnan(v)) h = 0x7E00;
        c->st.fpsr |= flags;
        /* Host flags from the double computation (DZC/IOC, and IXC
         * when the true result is inexact but the double result
         * rounded exactly to a half value); suppressed UFC/IXC
         * when the output was flushed to zero. */
        fp_harvest(c, flush16 && v != 0.0 && (h & 0x7FFF) == 0 &&
                      !isnan(v) && !isinf(v));
        return h;
    }
    if (esize == 32) {
        float f = (float)v;
        uint32_t b; memcpy(&b, &f, 4);
        bool denorm = (b & 0x7F800000u) == 0 && (b & 0x7FFFFFu) != 0;
        bool flush = (c->st.fpcr & FPCR_FZ) != 0 &&
                     (denorm || (f == 0.0f && v != 0.0) ||
                      (f == 0.0f && v == 0.0 &&
                       (fetestexcept(FE_UNDERFLOW) != 0)));
        if (dn && isnan(f)) b = 0x7FC00000u;
        else if (flush) b &= 0x80000000u;
        if (flush && !isnan(f)) c->st.fpsr |= FPSR_UFC;
        fp_harvest(c, flush && !isnan(f));
        return b;
    }
    uint64_t b; memcpy(&b, &v, 8);
    bool denorm = (b & 0x7FF0000000000000ull) == 0 &&
                  (b & 0x000FFFFFFFFFFFFFull) != 0;
    bool flush = (c->st.fpcr & FPCR_FZ) != 0 &&
                 (denorm || (v == 0.0 &&
                             (fetestexcept(FE_UNDERFLOW) != 0)));
    if (dn && isnan(v)) b = 0x7FF8000000000000ull;
    else if (flush) b &= 0x8000000000000000ull;
    if (flush && !isnan(v)) c->st.fpsr |= FPSR_UFC;
    fp_harvest(c, flush && !isnan(v));
    return b;
}

/* Raw result bits: no DN, no flush, no flags (FMOV immediate). */
static uint64_t fp_result_bits_raw(unsigned esize, double v)
{
    if (esize == 16) return narrow_half(v, 0, false, NULL);
    if (esize == 32) {
        float f = (float)v; uint32_t b; memcpy(&b, &f, 4); return b;
    }
    uint64_t b; memcpy(&b, &v, 8); return b;
}

/* Write scalar FP result; zeroes bits above the element size. */
static void set_fp(interp_ctx *c, unsigned r, unsigned type, double v)
{
    set_vlo(c, r, fp_result_bits(c, fp_type_esize(type), v, false));
}
/* FCVT destination write: half output is exempt from FZ16 flush. */
static void set_fp_conv(interp_ctx *c, unsigned r, unsigned type, double v)
{
    set_vlo(c, r, fp_result_bits(c, fp_type_esize(type), v, true));
}
static void set_f32(interp_ctx *c, unsigned r, float f) { set_fp(c, r, 0, f); }
static void set_f64(interp_ctx *c, unsigned r, double d) { set_fp(c, r, 1, d); }

/* Rounding-mode scope: set host rounding from FPCR.RMode, clear host
 * exception flags; fp_end harvests any remainder into FPSR. Result
 * writes harvest per-lane (see fp_result_bits), so fp_end normally
 * finds nothing. */
static int fp_begin(interp_ctx *c)
{
    int prev = fegetround();
    static const int modes[4] = { FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO };
    fesetround(modes[(c->st.fpcr >> 22) & 3]);
    feclearexcept(FE_ALL_EXCEPT);
    return prev;
}
static void fp_end(interp_ctx *c, int prev)
{
    fp_harvest(c, false);
    fesetround(prev);
}

/* ARM FMAXNM/FMINNM (maximumNumber): NaN operand yields the other
 * operand; -0/+0: max=+0, min=-0. FMAX/FMIN propagate NaN instead. */
/* Round to integral value in an explicit mode, independent of the
 * host rounding mode (nearbyint()+fesetround is unreliable in the
 * freestanding aarch64 build: clang emits frintn for nearbyint
 * without -frounding-math, silently ignoring fesetround -- found by
 * fp_convert vector FRINTP under qemu).
 * kind: 0=N ties-even, 1=P ceil, 2=M floor, 3=Z trunc, 4=A ties-away. */
static double frint_mode(double v, unsigned kind) {
    if (isnan(v) || isinf(v) || v == 0.0) return v;
    switch (kind) {
    case 1: return ceil(v);
    case 2: return floor(v);
    case 3: return trunc(v);
    case 4: return v >= 0 ? floor(v + 0.5) : ceil(v - 0.5);
    default: { /* ties to even */
        double f = floor(v), diff = v - f;
        if (diff < 0.5) return f;
        if (diff > 0.5) return f + 1.0;
        double h = f * 0.5; return h == trunc(h) ? f : f + 1.0;
    }
    }
}

static double fp_max(double a, double b)
{
    if (isnan(a)) return b;
    if (isnan(b)) return a;
    if (a == b) return signbit(a) ? b : a; /* +0 wins */
    return a > b ? a : b;
}
static double fp_min(double a, double b)
{
    if (isnan(a)) return b;
    if (isnan(b)) return a;
    if (a == b) return signbit(a) ? a : b; /* -0 wins */
    return a < b ? a : b;
}
/* FMAX/FMIN: NaN propagates. */
static double fp_max_prop(double a, double b)
{
    if (isnan(a)) return a;
    if (isnan(b)) return b;
    return fp_max(a, b);
}
static double fp_min_prop(double a, double b)
{
    if (isnan(a)) return a;
    if (isnan(b)) return b;
    return fp_min(a, b);
}

/* Expand FP immediate (FMOV imm / vector FMOV imm): imm8 -> double. */
static double fp_imm_expand(unsigned imm8)
{
    unsigned sign = (imm8 >> 7) & 1;
    unsigned b6 = (imm8 >> 6) & 1;
    /* ARM bit replication (single): sign, NOT b6, b6 x5, bits5-4,
     * bits3-0 as fraction top, zeros. */
    uint32_t bits = (sign << 31) | (((b6 ^ 1) & 1) << 30)
                  | (b6 ? 0x3E000000u : 0)
                  | (((imm8 >> 4) & 3) << 23) | ((imm8 & 0xF) << 19);
    float f; memcpy(&f, &bits, 4); return f;
}

/* Scale by 2^n exactly (n in [-64, 64]) via bit construction. */
static double scale_pow2(double v, int n)
{
    if (v == 0 || isnan(v) || isinf(v)) return v;
    while (n > 0) { int step = n > 500 ? 500 : n; uint64_t b = (uint64_t)(step + 1023) << 52;
                    double f; memcpy(&f, &b, 8); v *= f; n -= step; }
    while (n < 0) { int step = n < -500 ? -500 : n; uint64_t b = (uint64_t)(step + 1023) << 52;
                    double f; memcpy(&f, &b, 8); v *= f; n -= step; }
    return v;
}

/* Convert FP to integer with ARM rounding kind:
 * 0=nearest-even 1=+inf 2=-inf 3=zero 4=nearest-away.
 * Saturates; NaN -> 0. Sets FPSR IOC/IXC as ARM does. scale = fbits.
 * Exact: input is float/double, scaling by 2^scale is exact, rounding
 * to an integer-valued double is exact, limits are powers of two. */
static uint64_t fp_to_int(interp_ctx *c, double v, unsigned kind,
                          bool sf, bool unsig, unsigned scale)
{
    if (isnan(v)) { c->st.fpsr |= 1ull << 0; return 0; }
    double x = scale_pow2(v, (int)scale);
    double r;
    switch (kind) {
    case 1: r = ceil(x); break;
    case 2: r = floor(x); break;
    case 3: r = trunc(x); break;
    case 4: r = fabs(x) >= 4503599627370496.0 ? x
              : x >= 0 ? floor(x + 0.5) : ceil(x - 0.5); break;
    default: { int prev = fegetround(); fesetround(FE_TONEAREST);
               r = nearbyint(x); fesetround(prev); } break;
    }
    if (r != x) c->st.fpsr |= 1ull << 4; /* IXC */
    unsigned w = sf ? 64 : 32;
    if (unsig) {
        double hi = scale_pow2(1.0, (int)w); /* 2^w */
        if (r >= hi) { c->st.fpsr |= 1ull << 0; return mask_w(w); }
        if (r <= 0) { if (r < 0) c->st.fpsr |= 1ull << 0; return 0; }
        return (uint64_t)r;
    } else {
        double hi = scale_pow2(1.0, (int)w - 1); /* 2^(w-1) */
        if (r >= hi) { c->st.fpsr |= 1ull << 0; return (1ull << (w - 1)) - 1; }
        if (r < -hi) { c->st.fpsr |= 1ull << 0; return (1ull << (w - 1)) & mask_w(w); }
        return (uint64_t)(int64_t)r & mask_w(w);
    }
}

/* Convert integer to FP. dest_type 0=float, 1=double, 3=half.
 * Returns a double holding the value rounded for the destination
 * (for half, the double value is narrowed under RMode by the
 * caller's set_fp/set_flane, so no float intermediate). scale =
 * fbits. Host rounding mode must be set by caller. */
static double int_to_fp_t(uint64_t v, bool sf, bool unsig, unsigned scale,
                          unsigned dest_type)
{
    if (dest_type == 0) {
        float f = unsig ? (sf ? (float)v : (float)(uint32_t)v)
                        : (sf ? (float)(int64_t)v : (float)(int32_t)v);
        return scale_pow2((double)f, -(int)scale);
    }
    double d = unsig ? (sf ? (double)v : (double)(uint32_t)v)
                     : (sf ? (double)(int64_t)v : (double)(int32_t)v);
    return scale_pow2(d, -(int)scale);
}

/* ------------------------------------------------------------------ */
/* Integer data processing                                             */
/* ------------------------------------------------------------------ */
/* Handlers return trap kind; on DBT_TRAP_NONE *next is the next pc. */

static dbt_trap_kind exec_dp_imm(interp_ctx *c, uint32_t insn, uint64_t pc, uint64_t *next)
{
    unsigned sf = insn >> 31, opc = (insn >> 29) & 3;
    unsigned group = (insn >> 23) & 0x3F; /* bits28-23 */
    unsigned rd = insn & 31, rn = (insn >> 5) & 31;
    unsigned w = sf ? 64 : 32;
    (void)next;

    if ((insn & 0x1F000000u) == 0x10000000u) { /* ADR/ADRP */
        int64_t imm = sext_i((((uint64_t)((insn >> 5) & 0x7FFFF)) << 2) |
                             ((insn >> 29) & 3), 21);
        if (insn >> 31) /* ADRP */
            set_x(c, rd, (pc & ~0xFFFull) + (uint64_t)(imm << 12), false);
        else
            set_x(c, rd, pc + (uint64_t)imm, false);
        return DBT_TRAP_NONE;
    }
    switch (group) {
    case 0x22: { /* ADD/SUB immediate */
        unsigned sh = (insn >> 22) & 3;
        if (sh > 1) UNIMPL();
        uint64_t imm = ((insn >> 10) & 0xFFF) << (sh * 12);
        bool sub = (insn >> 30) & 1, setf = (insn >> 29) & 1;
        uint64_t a = get_x(c, rn, true);
        uint64_t nzcv;
        uint64_t r = sub ? add_carry(a, ~imm, 1, w, &nzcv)
                         : add_carry(a, imm, 0, w, &nzcv);
        if (setf) { c->st.nzcv = nzcv; set_x(c, rd, r, false); }
        else set_x(c, rd, r, true);
        /* 32-bit form zero-extends; rd=31 with setf is XZR (cmp/cmn),
         * never SP -- truncating via get_x(sp_ok) corrupted SP. */
        if (!sf && !(setf && rd == 31))
            set_x(c, rd, (uint32_t)get_x(c, rd, true), rd == 31);
        return DBT_TRAP_NONE;
    }
    case 0x24: { /* Logical immediate */
        unsigned n = (insn >> 22) & 1;
        unsigned immr = (insn >> 16) & 0x3F, imms = (insn >> 10) & 0x3F;
        uint64_t imm;
        if (!decode_bitmask(sf, n, immr, imms, &imm)) UNIMPL();
        uint64_t a = get_x(c, rn, false) & mask_w(w);
        uint64_t r;
        switch (opc) {
        case 0: r = a & imm; break;
        case 1: r = a | imm; break;
        case 2: r = a ^ imm; break;
        default: r = a & imm; /* ANDS */
            c->st.nzcv = nzcv_of((r >> (w - 1)) & 1, r == 0, false, false);
            break;
        }
        set_x(c, rd, r & mask_w(w), opc != 3);
        return DBT_TRAP_NONE;
    }
    case 0x25: { /* Move wide */
        unsigned hw = (insn >> 21) & 3;
        uint64_t imm16 = (insn >> 5) & 0xFFFF;
        if (!sf && hw >= 2) UNIMPL();
        uint64_t r;
        if (opc == 0) r = ~(imm16 << (hw * 16));            /* MOVN */
        else if (opc == 2) r = imm16 << (hw * 16);          /* MOVZ */
        else if (opc == 3) {                                 /* MOVK */
            r = get_x(c, rd, false);
            r = (r & ~(0xFFFFull << (hw * 16))) | (imm16 << (hw * 16));
        } else UNIMPL();
        set_x(c, rd, r & mask_w(w), false);
        return DBT_TRAP_NONE;
    }
    case 0x26: { /* Bitfield SBFM/BFM/UBFM */
        unsigned n = (insn >> 22) & 1;
        unsigned immr = (insn >> 16) & 0x3F, imms = (insn >> 10) & 0x3F;
        if (sf != n) UNIMPL();
        if (!sf && (immr >= 32 || imms >= 32)) UNIMPL();
        if (opc == 3) UNIMPL();
        /* wmask/tmask per ARM pseudocode */
        unsigned len = 31 - __builtin_clz((n << 6) | (~imms & 0x3F));
        /* len = highest set bit of (N:~imms) ; esize = 1<<len */
        unsigned esize = 1u << len;
        unsigned levels = esize - 1;
        unsigned s = imms & levels, r_ = immr & levels;
        uint64_t welem = mask_w(s + 1);
        uint64_t wmask = r_ ? ((welem >> r_) | (welem << (esize - r_))) & mask_w(esize) : welem;
        /* tmask element has ((S-R) mod esize)+1 ones (ARM DecodeBitMasks) */
        uint64_t tmask = mask_w(((s - r_) & levels) + 1);
        for (unsigned i = esize; i < 64; i += esize) { wmask |= wmask << i; tmask |= tmask << i; }
        wmask &= mask_w(w); tmask &= mask_w(w);
        uint64_t src = get_x(c, rn, false) & mask_w(w);
        uint64_t dst = get_x(c, rd, false) & mask_w(w);
        uint64_t rot = shift_reg(src, 3, immr, w);
        uint64_t bot = (rot & wmask) | (opc == 1 ? (dst & ~wmask) : 0);
        uint64_t top = opc == 1 ? dst
                     : (opc == 0 && ((src >> s) & 1)) ? mask_w(w) : 0;
        uint64_t r = (top & ~tmask) | (bot & tmask);
        set_x(c, rd, r & mask_w(w), false);
        return DBT_TRAP_NONE;
    }
    case 0x27: { /* EXTR */
        unsigned n = (insn >> 22) & 1, o0 = (insn >> 21) & 1;
        unsigned rm = (insn >> 16) & 31, imms = (insn >> 10) & 0x3F;
        if (sf != n || o0) UNIMPL();
        if (!sf && imms >= 32) UNIMPL();
        uint64_t a = get_x(c, rn, false) & mask_w(w);
        uint64_t b = get_x(c, rm, false) & mask_w(w);
        uint64_t r = imms == 0 ? a
            : ((a << (w - imms)) | (b >> imms)) & mask_w(w);
        /* EXTR: Rd = Rn:Rm >> imms (Rn high) — check: EXTR Rd,Rn,Rm,#s
         * = (Rn << (w-s)) | (Rm >> s). ROR alias has Rn==Rm. */
        set_x(c, rd, r, false);
        return DBT_TRAP_NONE;
    }
    default:
        UNIMPL();
    }
}

static uint64_t crc32_update(uint32_t crc, uint64_t data, unsigned nbytes, bool castagnoli)
{
    uint32_t poly = castagnoli ? 0x82F63B78u : 0xEDB88320u;
    for (unsigned i = 0; i < nbytes; i++) {
        crc ^= (uint8_t)(data >> (8 * i));
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (poly & (uint32_t)-(int32_t)(crc & 1));
    }
    return crc;
}

static dbt_trap_kind exec_dp_reg(interp_ctx *c, uint32_t insn, uint64_t *next)
{
    unsigned sf = insn >> 31, w = sf ? 64 : 32;
    unsigned rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
    (void)next;

    /* Logical / add-sub shifted register: bits28-24 = 01010 / 01011 */
    unsigned g5 = (insn >> 24) & 0x1F;
    if (g5 == 0x0A || (g5 == 0x0B && !((insn >> 21) & 1))) {
        unsigned shift = (insn >> 22) & 3, imm6 = (insn >> 10) & 0x3F;
        if (!sf && imm6 >= 32) UNIMPL();
        if (g5 == 0x0B && shift == 3) UNIMPL(); /* reserved for add/sub */
        uint64_t b = shift_reg(get_x(c, rm, false), shift, imm6, w);
        uint64_t a = get_x(c, rn, false) & mask_w(w);
        if (g5 == 0x0A) {
            unsigned opc = (insn >> 29) & 3, n = (insn >> 21) & 1;
            if (n) b = ~b & mask_w(w);
            uint64_t r;
            switch (opc) {
            case 0: r = a & b; break;
            case 1: r = a | b; break;
            case 2: r = a ^ b; break;
            default: r = a & b;
                c->st.nzcv = nzcv_of((r >> (w - 1)) & 1, (r & mask_w(w)) == 0, false, false);
                break;
            }
            set_x(c, rd, r & mask_w(w), false);
        } else {
            bool sub = (insn >> 30) & 1, setf = (insn >> 29) & 1;
            uint64_t nzcv;
            uint64_t r = sub ? add_carry(a, ~b, 1, w, &nzcv)
                             : add_carry(a, b, 0, w, &nzcv);
            if (setf) c->st.nzcv = nzcv;
            set_x(c, rd, r, false);
        }
        return DBT_TRAP_NONE;
    }
    /* Add/sub extended register */
    if (g5 == 0x0B && ((insn >> 21) & 1)) {
        if (((insn >> 22) & 3) != 0) UNIMPL();
        unsigned option = (insn >> 13) & 7, imm3 = (insn >> 10) & 7;
        if (imm3 > 4) UNIMPL();
        uint64_t b = extend_reg(get_x(c, rm, false), option, imm3) & mask_w(w);
        uint64_t a = get_x(c, rn, true) & mask_w(w);
        bool sub = (insn >> 30) & 1, setf = (insn >> 29) & 1;
        uint64_t nzcv;
        uint64_t r = sub ? add_carry(a, ~b, 1, w, &nzcv)
                         : add_carry(a, b, 0, w, &nzcv);
        if (setf) { c->st.nzcv = nzcv; set_x(c, rd, r, false); }
        else set_x(c, rd, r, true);
        return DBT_TRAP_NONE;
    }
    /* DP 3-source: bits28-24 = 11011 */
    if (g5 == 0x1B) {
        unsigned op31 = (insn >> 21) & 7, ra = (insn >> 10) & 31, o0 = (insn >> 15) & 1;
        uint64_t a = get_x(c, rn, false), b = get_x(c, rm, false);
        uint64_t acc = get_x(c, ra, false);
        uint64_t r;
        switch (op31) {
        case 0: /* MADD/MSUB */
            r = (acc + (o0 ? -(a * b) : a * b)) & mask_w(w);
            break;
        case 1: /* SMADDL/SMSUBL */
            if (!sf) UNIMPL();
            r = acc + (o0 ? -(uint64_t)((int64_t)(int32_t)a * (int32_t)b)
                          : (uint64_t)((int64_t)(int32_t)a * (int32_t)b));
            break;
        case 2: /* SMULH */
            if (!sf || o0 || ra != 31) UNIMPL();
            r = (uint64_t)((__int128)(int64_t)a * (int64_t)b >> 64);
            break;
        case 5: /* UMADDL/UMSUBL */
            if (!sf) UNIMPL();
            r = acc + (o0 ? -((uint64_t)(uint32_t)a * (uint32_t)b)
                          : (uint64_t)(uint32_t)a * (uint32_t)b);
            break;
        case 6: /* UMULH */
            if (!sf || o0 || ra != 31) UNIMPL();
            r = (uint64_t)(((unsigned __int128)a * b) >> 64);
            break;
        default: UNIMPL();
        }
        set_x(c, rd, r & mask_w(w), false);
        return DBT_TRAP_NONE;
    }
    /* Groups keyed on bits28-21 */
    unsigned g8 = (insn >> 21) & 0xFF;
    if (g8 == 0xD0) { /* ADC/SBC (+ADCS/SBCS) */
        if (((insn >> 10) & 0x3F) != 0) UNIMPL();
        bool sub = (insn >> 30) & 1, setf = (insn >> 29) & 1;
        unsigned carry = (c->st.nzcv >> 29) & 1;
        uint64_t a = get_x(c, rn, false), b = get_x(c, rm, false);
        uint64_t nzcv;
        uint64_t r = sub ? add_carry(a, ~b, carry, w, &nzcv)
                         : add_carry(a, b, carry, w, &nzcv);
        if (setf) c->st.nzcv = nzcv;
        set_x(c, rd, r, false);
        return DBT_TRAP_NONE;
    }
    if (g8 == 0xD2) { /* CCMP/CCMN reg+imm */
        if (!((insn >> 29) & 1)) UNIMPL();
        unsigned cond = (insn >> 12) & 0xF;
        unsigned imm_form = (insn >> 11) & 1;
        if (((insn >> 10) & 1) || ((insn >> 4) & 1)) UNIMPL();
        if (cond_holds(c->st.nzcv, cond)) {
            uint64_t a = get_x(c, rn, false) & mask_w(w);
            uint64_t b = imm_form ? rm : (get_x(c, rm, false) & mask_w(w));
            bool sub = (insn >> 30) & 1; /* CCMP op=1, CCMN op=0 */
            uint64_t nzcv;
            if (sub) add_carry(a, ~b, 1, w, &nzcv);
            else add_carry(a, b, 0, w, &nzcv);
            c->st.nzcv = nzcv;
        } else {
            c->st.nzcv = (uint64_t)(insn & 0xF) << 28;
        }
        return DBT_TRAP_NONE;
    }
    if (g8 == 0xD4) { /* Conditional select */
        if ((insn >> 29) & 1) UNIMPL();
        unsigned cond = (insn >> 12) & 0xF, op2 = (insn >> 10) & 3;
        bool op = (insn >> 30) & 1;
        uint64_t a = get_x(c, rn, false) & mask_w(w);
        uint64_t b = get_x(c, rm, false) & mask_w(w);
        uint64_t alt;
        if (!op && op2 == 0) alt = b;                    /* CSEL */
        else if (!op && op2 == 1) alt = (b + 1) & mask_w(w); /* CSINC */
        else if (op && op2 == 0) alt = ~b & mask_w(w);   /* CSINV */
        else if (op && op2 == 1) alt = (~b + 1) & mask_w(w); /* CSNEG */
        else UNIMPL();
        set_x(c, rd, cond_holds(c->st.nzcv, cond) ? a : alt, false);
        return DBT_TRAP_NONE;
    }
    if (g8 == 0xD6) { /* DP 1-source (bit30=1) / 2-source (bit30=0) */
        if ((insn >> 29) & 1) UNIMPL();
        if ((insn >> 30) & 1) { /* 1-source */
            unsigned opcode2 = (insn >> 16) & 0x1F, opcode = (insn >> 10) & 0x3F;
            if (opcode2 != 0) UNIMPL();
            uint64_t a = get_x(c, rn, false) & mask_w(w);
            uint64_t r;
            switch (opcode) {
            case 0: /* RBIT */
                r = 0;
                for (unsigned i = 0; i < w; i++) if ((a >> i) & 1) r |= 1ull << (w - 1 - i);
                break;
            case 1: /* REV16 */
                r = 0;
                for (unsigned i = 0; i < w; i += 16) {
                    uint64_t h = (a >> i) & 0xFFFF;
                    r |= ((h >> 8) | (h << 8)) << i & (0xFFFFull << i);
                }
                break;
            case 2: /* REV (32) / REV32 (64) */
                if (!sf) r = __builtin_bswap32((uint32_t)a);
                else r = ((uint64_t)__builtin_bswap32((uint32_t)a) << 32) |
                         __builtin_bswap32((uint32_t)(a >> 32));
                break;
            case 3: /* REV (64) */
                if (!sf) UNIMPL();
                r = __builtin_bswap64(a);
                break;
            case 4: /* CLZ */
                r = a ? __builtin_clzll(a) - (64 - w) : w;
                break;
            case 5: { /* CLS */
                if (a == 0 || a == mask_w(w)) r = w - 1;
                else {
                    unsigned sign = (a >> (w - 1)) & 1;
                    uint64_t x = sign ? ~a : a;
                    r = __builtin_clzll(x & mask_w(w)) - (64 - w) - 1;
                }
                break;
            }
            default: UNIMPL();
            }
            set_x(c, rd, r & mask_w(w), false);
            return DBT_TRAP_NONE;
        } else { /* 2-source */
            unsigned opcode = (insn >> 10) & 0x3F;
            uint64_t a = get_x(c, rn, false) & mask_w(w);
            uint64_t b = get_x(c, rm, false) & mask_w(w);
            uint64_t r;
            switch (opcode) {
            case 0x02: /* UDIV */
                r = b ? a / b : 0; break;
            case 0x03: { /* SDIV */
                int64_t sa = sext_i(a, w), sb = sext_i(b, w);
                if (sb == 0) r = 0;
                else if (sa == INT64_MIN && sb == -1 && w == 64) r = (uint64_t)INT64_MIN;
                else if (w == 32 && sa == INT32_MIN && sb == -1) r = 0x80000000ull;
                else r = (uint64_t)(sa / sb) & mask_w(w);
                break;
            }
            case 0x08: r = shift_reg(a, 0, b & (w - 1), w); break; /* LSLV */
            case 0x09: r = shift_reg(a, 1, b & (w - 1), w); break; /* LSRV */
            case 0x0A: r = shift_reg(a, 2, b & (w - 1), w); break; /* ASRV */
            case 0x0B: r = shift_reg(a, 3, b & (w - 1), w); break; /* RORV */
            case 0x10: case 0x11: case 0x12: case 0x13: /* CRC32B/H/W/X */
            case 0x14: case 0x15: case 0x16: case 0x17: { /* CRC32CB/H/W/X */
                unsigned sz = opcode & 3;
                if (sz == 3 && !sf) UNIMPL();
                if (sz < 3 && sf) UNIMPL();
                unsigned nbytes = 1u << sz;
                r = crc32_update((uint32_t)a, b, nbytes, opcode >= 0x14);
                break;
            }
            default: UNIMPL();
            }
            set_x(c, rd, r & mask_w(w), false);
            return DBT_TRAP_NONE;
        }
    }
    UNIMPL();
}

/* ------------------------------------------------------------------ */
/* Branches, exceptions, system                                        */
/* ------------------------------------------------------------------ */

static dbt_trap_kind exec_branch_sys(interp_ctx *c, uint32_t insn, uint64_t pc, uint64_t *next)
{
    if (c->system_mode &&
        ((insn & 0xFF000000u) == 0xD4000000u ||
         (insn & 0xFF000000u) == 0xD5000000u ||
         insn == 0xD69F03E0u)) {
        dbt_trap_kind t = dbt_sys_handle_insn(&c->st, c->sys_cb, NULL,
                                              insn, pc);
        *next = c->st.pc;
        return t;
    }
    /* Exception generation: 11010100 opc imm16 op2 LL */
    if ((insn & 0xFF000000u) == 0xD4000000u) {
        unsigned opc = (insn >> 21) & 7, ll = insn & 3, op2 = (insn >> 2) & 7;
        if (op2 != 0) UNIMPL();
        if (opc == 0 && ll == 1) return trap(c, DBT_TRAP_SVC, insn);
        if (opc == 0 && ll == 2) SYSTEM();          /* HVC */
        if (opc == 0 && ll == 3) SYSTEM();          /* SMC */
        if (opc == 1 && ll == 0) return trap(c, DBT_TRAP_BRK, insn);
        if (opc == 2 && ll == 0) return trap(c, DBT_TRAP_HLT, insn);
        if (opc == 5) SYSTEM();                     /* DCPS1/2/3 */
        UNIMPL();
    }
    /* B / BL */
    if ((insn & 0x7C000000u) == 0x14000000u) {
        int64_t off = sext_i(insn & 0x3FFFFFF, 26) << 2;
        if (insn >> 31) c->st.x[30] = pc + 4;
        *next = pc + (uint64_t)off;
        return DBT_TRAP_NONE;
    }
    /* B.cond */
    if ((insn & 0xFF000010u) == 0x54000000u) {
        if (cond_holds(c->st.nzcv, insn & 0xF))
            *next = pc + (uint64_t)(sext_i((insn >> 5) & 0x7FFFF, 19) << 2);
        return DBT_TRAP_NONE;
    }
    /* CBZ/CBNZ */
    if ((insn & 0x7E000000u) == 0x34000000u) {
        unsigned sf = insn >> 31, rt = insn & 31;
        uint64_t v = get_x(c, rt, false) & mask_w(sf ? 64 : 32);
        bool nz = (insn >> 24) & 1;
        if ((v == 0) != nz)
            *next = pc + (uint64_t)(sext_i((insn >> 5) & 0x7FFFF, 19) << 2);
        return DBT_TRAP_NONE;
    }
    /* TBZ/TBNZ */
    if ((insn & 0x7E000000u) == 0x36000000u) {
        unsigned bit = ((insn >> 31) << 5) | ((insn >> 19) & 0x1F);
        unsigned rt = insn & 31;
        bool set = (get_x(c, rt, false) >> bit) & 1;
        bool nz = (insn >> 24) & 1;
        if (set == nz)
            *next = pc + (uint64_t)(sext_i((insn >> 5) & 0x3FFF, 14) << 2);
        return DBT_TRAP_NONE;
    }
    /* BR/BLR/RET (+ BRAA etc -> SYSTEM, ERET/DRPS -> SYSTEM) */
    if ((insn & 0xFFFFFC1Fu) == 0xD61F0000u) { /* BR */
        *next = get_x(c, (insn >> 5) & 31, false);
        return DBT_TRAP_NONE;
    }
    if ((insn & 0xFFFFFC1Fu) == 0xD63F0000u) { /* BLR */
        uint64_t target = get_x(c, (insn >> 5) & 31, false);
        c->st.x[30] = pc + 4;
        *next = target;
        return DBT_TRAP_NONE;
    }
    if ((insn & 0xFFFFFC1Fu) == 0xD65F0000u) { /* RET */
        *next = get_x(c, (insn >> 5) & 31, false);
        return DBT_TRAP_NONE;
    }
    if ((insn & 0xFE000000u) == 0xD6000000u) SYSTEM(); /* ERET/DRPS/PAC branches */
    /* System instructions: 11010101 ... */
    if ((insn & 0xFF800000u) == 0xD5000000u) {
        unsigned rt = insn & 31;
        /* HINT space (incl NOP/YIELD/WFI/WFE/BTI/PAC hints): NOP.
         * HINT: 1101010100 0 011 0010 imm7 11111 */
        if ((insn & 0xFFFFF01Fu) == 0xD503201Fu) return DBT_TRAP_NONE;
        /* Barriers + CLREX: CRm/op2 variants of SYS with Rt=11111.
         * DSB/DMB/ISB/CLREX are NOPs in this single-threaded flat model
         * (CLREX clears the exclusive monitor). */
        if ((insn & 0xFFFFF0FFu) == 0xD503305Fu) { excl_clear_self(c); return DBT_TRAP_NONE; }
        if ((insn & 0xFFFFF0FFu) == 0xD503309Fu) return DBT_TRAP_NONE; /* DSB */
        if ((insn & 0xFFFFF0FFu) == 0xD50330BFu) return DBT_TRAP_NONE; /* DMB */
        if ((insn & 0xFFFFF0FFu) == 0xD50330DFu) return DBT_TRAP_NONE; /* ISB */
        if ((insn & 0xFFFFF0FFu) == 0xD50330FFu) return DBT_TRAP_NONE; /* SB (FEAT_SB) */
        /* DC ZVA: zero the 64B block containing Rt (DCZID BS=4).
         * Whole block bounds-checked before any write. */
        if ((insn & 0xFFFFFFE0u) == 0xD50B7420u) {
            uint64_t addr = get_x(c, rt, false) & ~63ull;
            static const uint8_t zeros[64] = {0};
            return mem_write(c, insn, addr, 64, zeros);
        }
        /* MRS/MSR (register): L bit22. NZCV/FPCR/FPSR modelled; every
         * other system register traps DBT_TRAP_SYSTEM precisely. */
        if (((insn >> 22) & 3) == 0 && ((insn >> 20) & 1)) {
            bool load = (insn >> 21) & 1; /* MRS=1, MSR=0 */
            uint32_t sysreg = insn & 0x000FFFE0u; /* o0/op1/CRn/CRm/op2 */
            uint64_t *field = NULL;
            if (sysreg == (0xD53B4200u & 0x000FFFE0u)) field = &c->st.nzcv;
            else if (sysreg == (0xD53B4400u & 0x000FFFE0u)) field = &c->st.fpcr;
            else if (sysreg == (0xD53B4420u & 0x000FFFE0u)) field = &c->st.fpsr;
            else if (sysreg == (0xD53BD040u & 0x000FFFE0u)) field = &c->tpidr_el0;
            else if (sysreg == (0xD53BD060u & 0x000FFFE0u)) field = &c->tpidrro_el0;
            /* Emulated EL0 constants (Phase 3), read-only:
             * CTR_EL0 (A15 value), DCZID_EL0 (64B blocks),
             * CNTFRQ_EL0 (24 MHz). CNTVCT/RNDR trap: they are
             * nondeterministic and cannot match the DBT oracle. */
            if (load && sysreg == (0xD53B0020u & 0x000FFFE0u)) {
                set_x(c, rt, 0x8444C004ull, false);
                return DBT_TRAP_NONE;
            }
            if (load && sysreg == (0xD53B00E0u & 0x000FFFE0u)) {
                set_x(c, rt, 4, false);
                return DBT_TRAP_NONE;
            }
            if (load && sysreg == (0xD53BE000u & 0x000FFFE0u)) {
                set_x(c, rt, 24000000ull, false);
                return DBT_TRAP_NONE;
            }
            if (field) {
                if (load) {
                    uint64_t v = *field;
                    /* Unmodelled/unadvertised FPCR bits read as zero
                     * (AH/NEP/FIZ, AHP, EBF, trap enables, RES0).
                     * DBT/system-mode paths do not mask yet. */
                    if (field == &c->st.fpcr) v &= FPCR_MODELLED_MASK;
                    set_x(c, rt, v, false);
                } else {
                    uint64_t v = get_x(c, rt, false);
                    if (field == &c->st.nzcv) v &= 0xF0000000ull;
                    if (field == &c->st.fpcr) v &= FPCR_MODELLED_MASK;
                    *field = v;
                }
                return DBT_TRAP_NONE;
            }
            SYSTEM();
        }
        SYSTEM(); /* SYS/SYSL/MSR-imm/DC/IC/TLBI/AT etc */
    }
    UNIMPL();
}

/* ------------------------------------------------------------------ */
/* Loads and stores                                                    */
/* ------------------------------------------------------------------ */

/* Write a loaded integer value to Rt per opc sign-extension rules. */
static void load_dest(interp_ctx *c, unsigned rt, uint64_t v, unsigned size,
                      unsigned opc)
{
    if (opc == 2) v = sext(v, 8u << size);        /* sign-extend to 64 */
    else if (opc == 3) v = sext(v, 8u << size) & 0xFFFFFFFFull;
    set_x(c, rt, v, false);
}

static dbt_trap_kind exec_ldst_single(interp_ctx *c, uint32_t insn)
{
    unsigned size = insn >> 30, v = (insn >> 26) & 1;
    unsigned opc = (insn >> 22) & 3;
    unsigned rn = (insn >> 5) & 31, rt = insn & 31;
    unsigned nbytes;
    bool is_load, is_q = false;
    if (!v) {
        nbytes = 1u << size;
        if (opc == 0) is_load = false;
        else if (opc == 1) is_load = true;
        else if (opc == 2) { if (size == 3) { /* PRFM */ is_load = true; }
                              is_load = true; }
        else { if (size >= 2) UNIMPL(); is_load = true; }
        if (size == 3 && opc == 2) {
            /* PRFM/PRFUM: prefetch, architecturally a NOP here. Still
             * decode addressing so reserved forms trap. */
            if (!((insn >> 24) & 1) && !((insn >> 21) & 1) &&
                ((insn >> 10) & 3) != 0 && ((insn >> 10) & 3) != 2) UNIMPL();
            return DBT_TRAP_NONE;
        }
    } else {
        if (size == 0 && opc >= 2) { nbytes = 16; is_q = true; is_load = opc == 3; }
        else { nbytes = 1u << size; is_load = opc == 1; if (opc >= 2) UNIMPL(); }
    }
    uint64_t base = get_x(c, rn, true);
    uint64_t addr;
    bool wb = false;
    uint64_t wb_addr = 0;
    if ((insn >> 24) & 1) { /* unsigned immediate */
        unsigned scale = is_q ? 4 : size;
        addr = base + (((uint64_t)((insn >> 10) & 0xFFF)) << scale);
    } else if ((insn >> 21) & 1) { /* register offset */
        if (((insn >> 10) & 3) != 2) UNIMPL();
        unsigned rm = (insn >> 16) & 31, option = (insn >> 13) & 7;
        unsigned sh = ((insn >> 12) & 1) ? (is_q ? 4 : size) : 0;
        addr = base + extend_reg(get_x(c, rm, false), option, sh);
    } else { /* imm9: unscaled / post / pre / unprivileged */
        int64_t imm9 = sext_i((insn >> 12) & 0x1FF, 9);
        unsigned mode = (insn >> 10) & 3;
        if (mode == 0 || mode == 2) addr = base + (uint64_t)imm9;
        else if (mode == 1) { addr = base; wb = true; wb_addr = base + (uint64_t)imm9; }
        else { addr = base + (uint64_t)imm9; wb = true; wb_addr = addr; }
    }
    dbt_trap_kind t;
    c->mem_align = nbytes;
    c->mem_unpriv = !((insn >> 24) & 1) && !((insn >> 21) & 1) &&
                    ((insn >> 10) & 3) == 2;
    if (is_load) {
        if (v) {
            uint8_t buf[16] = {0};
            t = mem_read(c, insn, addr, nbytes, buf);
            if (t) return t;
            __uint128_t val = 0;
            memcpy(&val, buf, nbytes);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            val = (__uint128_t)__builtin_bswap64((uint64_t)val) << 64 |
                  __builtin_bswap64((uint64_t)(val >> 64));
            if (nbytes < 16) val >>= (128 - 8 * nbytes);
#endif
            set_v(c, rt, val); /* zero-extends beyond nbytes */
        } else {
            uint64_t val;
            t = mem_read_int(c, insn, addr, nbytes, &val);
            if (t) return t;
            load_dest(c, rt, val, size, opc);
        }
    } else {
        if (v) {
            __uint128_t val = c->st.v[rt];
            uint8_t buf[16];
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            __uint128_t bv = (__uint128_t)__builtin_bswap64((uint64_t)val) << 64 |
                             __builtin_bswap64((uint64_t)(val >> 64));
            if (nbytes < 16) bv >>= (128 - 8 * nbytes);
            memcpy(buf, &bv, 16);
#else
            memcpy(buf, &val, 16);
#endif
            t = mem_write(c, insn, addr, nbytes, buf);
            if (t) return t;
        } else {
            t = mem_write_int(c, insn, addr, nbytes, get_x(c, rt, false));
            if (t) return t;
        }
    }
    if (wb) set_x(c, rn, wb_addr, true); /* writeback only on success */
    return DBT_TRAP_NONE;
}

/* LDAPUR/STLUR (RCPC): size,011001,opc,imm9,00,Rn,Rt.
 * opc0=STLUR, 1=LDAPUR, 2=LDAPURS (sign-extending, size<=2). */
static dbt_trap_kind exec_ldapur(interp_ctx *c, uint32_t insn)
{
    unsigned size = insn >> 30, opc = (insn >> 22) & 3;
    unsigned rn = (insn >> 5) & 31, rt = insn & 31;
    if (opc == 3 || (opc == 2 && size == 3) || ((insn >> 10) & 3))
        UNIMPL();
    int64_t imm9 = (int64_t)(int32_t)(insn << 11) >> 23;
    uint64_t addr = get_x(c, rn, true) + (uint64_t)imm9;
    unsigned nbytes = 1u << size;
    if (opc == 0)
        return mem_write_int(c, insn, addr, nbytes, get_x(c, rt, false));
    uint64_t val;
    dbt_trap_kind t = mem_read_int(c, insn, addr, nbytes, &val);
    if (t) return t;
    if (opc == 2) val = sext(val, 8u << size);
    set_x(c, rt, val, false);
    return DBT_TRAP_NONE;
}

static dbt_trap_kind exec_ldst_pair(interp_ctx *c, uint32_t insn)
{
    unsigned opc = insn >> 30, v = (insn >> 26) & 1;
    unsigned mode = (insn >> 23) & 7, load = (insn >> 22) & 1;
    unsigned rt2 = (insn >> 10) & 31, rn = (insn >> 5) & 31, rt = insn & 31;
    unsigned nbytes; /* per register */
    bool ldpsw = false;
    if (!v) {
        if (opc == 0) nbytes = 4;
        else if (opc == 2) nbytes = 8;
        else if (opc == 1) { if (!load) UNIMPL(); nbytes = 4; ldpsw = true; }
        else UNIMPL();
    } else {
        if (opc == 3) UNIMPL();
        nbytes = 4u << opc; /* 4,8,16 */
    }
    int64_t imm = sext_i((insn >> 15) & 0x7F, 7) << (31 - __builtin_clz(nbytes));
    uint64_t base = get_x(c, rn, true);
    uint64_t addr;
    bool wb = false;
    uint64_t wb_addr = 0;
    switch (mode) {
    case 0: case 2: addr = base + (uint64_t)imm; break;      /* NT / signed */
    case 1: addr = base; wb = true; wb_addr = base + (uint64_t)imm; break;
    case 3: addr = base + (uint64_t)imm; wb = true; wb_addr = addr; break;
    default: UNIMPL();
    }
    /* Whole pair checked before any register/memory write. */
    c->mem_align = nbytes;
    uint8_t buf[32];
    dbt_trap_kind t;
    if (load) {
        t = mem_read(c, insn, addr, 2 * nbytes, buf);
        if (t) return t;
        for (int i = 0; i < 2; i++) {
            unsigned r = i ? rt2 : rt;
            if (v) {
                __uint128_t val = 0;
                memcpy(&val, buf + i * nbytes, nbytes);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                val = (__uint128_t)__builtin_bswap64((uint64_t)val) << 64 |
                      __builtin_bswap64((uint64_t)(val >> 64));
                if (nbytes < 16) val >>= (128 - 8 * nbytes);
#endif
                set_v(c, r, val);
            } else {
                uint64_t val = 0;
                memcpy(&val, buf + i * nbytes, nbytes);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                val = __builtin_bswap64(val) >> (64 - 8 * nbytes);
#endif
                if (ldpsw) val = sext(val, 32);
                set_x(c, r, val, false);
            }
        }
    } else {
        for (int i = 0; i < 2; i++) {
            unsigned r = i ? rt2 : rt;
            if (v) {
                __uint128_t val = c->st.v[r];
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                __uint128_t bv = (__uint128_t)__builtin_bswap64((uint64_t)val) << 64 |
                                 __builtin_bswap64((uint64_t)(val >> 64));
                if (nbytes < 16) bv >>= (128 - 8 * nbytes);
                memcpy(buf + i * nbytes, &bv, nbytes);
#else
                memcpy(buf + i * nbytes, &val, nbytes);
#endif
            } else {
                uint64_t val = get_x(c, r, false);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                val = __builtin_bswap64(val << (64 - 8 * nbytes));
#endif
                memcpy(buf + i * nbytes, &val, nbytes);
            }
        }
        t = mem_write(c, insn, addr, 2 * nbytes, buf);
        if (t) return t;
    }
    if (wb) set_x(c, rn, wb_addr, true);
    return DBT_TRAP_NONE;
}

static dbt_trap_kind exec_ldst_literal(interp_ctx *c, uint32_t insn, uint64_t pc)
{
    unsigned opc = insn >> 30, v = (insn >> 26) & 1, rt = insn & 31;
    uint64_t addr = pc + (uint64_t)(sext_i((insn >> 5) & 0x7FFFF, 19) << 2);
    if (!v && opc == 3) return DBT_TRAP_NONE; /* PRFM literal */
    unsigned nbytes;
    c->mem_align = 0; /* literal: alignment via SCTLR.A on size below */
    if (!v) nbytes = opc == 1 ? 8 : 4; /* LDR W / LDR X / LDRSW */
    else { if (opc == 3) UNIMPL(); nbytes = 4u << opc; }
    if (v) {
        uint8_t buf[16] = {0};
        dbt_trap_kind t = mem_read(c, insn, addr, nbytes, buf);
        if (t) return t;
        __uint128_t val = 0;
        memcpy(&val, buf, nbytes);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        val = (__uint128_t)__builtin_bswap64((uint64_t)val) << 64 |
              __builtin_bswap64((uint64_t)(val >> 64));
        if (nbytes < 16) val >>= (128 - 8 * nbytes);
#endif
        set_v(c, rt, val);
    } else {
        uint64_t val;
        dbt_trap_kind t = mem_read_int(c, insn, addr, nbytes, &val);
        if (t) return t;
        if (opc == 2) val = sext(val, 32); /* LDRSW */
        set_x(c, rt, val, false);
    }
    return DBT_TRAP_NONE;
}

static dbt_trap_kind exec_exclusive_inner(interp_ctx *c, uint32_t insn)
{
    unsigned size = insn >> 30;
    unsigned load = (insn >> 22) & 1, pair = (insn >> 21) & 1;
    unsigned rs = (insn >> 16) & 31, o0 = (insn >> 15) & 1;
    unsigned rt2 = (insn >> 10) & 31, rn = (insn >> 5) & 31, rt = insn & 31;
    uint64_t addr = get_x(c, rn, true);
    dbt_trap_kind t;
    c->mem_align = pair ? (size == 2 ? 8u : 16u) : (1u << size);

    /* CAS (single): bit23=1, pair bit=1, Rt2=11111 */
    if (((insn >> 23) & 1) && pair && rt2 == 31) {
        unsigned nbytes = 1u << size;
        uint64_t old;
        t = mem_read_int(c, insn, addr, nbytes, &old);
        if (t) return t;
        uint64_t expect = get_x(c, rs, false) & mask_w(8 * nbytes);
        if (old == expect) {
            t = mem_write_int(c, insn, addr, nbytes, get_x(c, rt, false));
            if (t) return t;
        }
        set_x(c, rs, old, false);
        return DBT_TRAP_NONE;
    }
    /* CASP: bit31=0, bit23=0, pair bit=1, Rt2=11111 */
    if (!(insn >> 31) && !((insn >> 23) & 1) && pair && rt2 == 31) {
        unsigned nbytes = ((insn >> 30) & 1) ? 8 : 4;
        if ((rs & 1) || (rt & 1)) UNIMPL();
        uint64_t old0, old1;
        uint8_t buf[16];
        t = mem_read(c, insn, addr, 2 * nbytes, buf);
        if (t) return t;
        old0 = old1 = 0;
        memcpy(&old0, buf, nbytes); memcpy(&old1, buf + nbytes, nbytes);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        old0 = __builtin_bswap64(old0) >> (64 - 8 * nbytes);
        old1 = __builtin_bswap64(old1) >> (64 - 8 * nbytes);
#endif
        uint64_t m = mask_w(8 * nbytes);
        if (old0 == (get_x(c, rs, false) & m) &&
            old1 == (get_x(c, rs + 1, false) & m)) {
            uint64_t n0 = get_x(c, rt, false), n1 = get_x(c, rt + 1, false);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            n0 = __builtin_bswap64(n0 << (64 - 8 * nbytes));
            n1 = __builtin_bswap64(n1 << (64 - 8 * nbytes));
#endif
            memcpy(buf, &n0, nbytes); memcpy(buf + nbytes, &n1, nbytes);
            t = mem_write(c, insn, addr, 2 * nbytes, buf);
            if (t) return t;
        }
        set_x(c, rs, old0, false);
        set_x(c, rs + 1, old1, false);
        return DBT_TRAP_NONE;
    }
    /* LDAR/STLR (o0=1) + LDLAR/STLLR (o0=0, RCpc): bit23=1,
     * Rs=11111, Rt2=11111. Plain access in this model. */
    if (((insn >> 23) & 1) && rs == 31 && rt2 == 31) {
        unsigned nbytes = 1u << size;
        if (pair) UNIMPL();
        if (load) {
            uint64_t val;
            t = mem_read_int(c, insn, addr, nbytes, &val);
            if (t) return t;
            set_x(c, rt, val, false);
        } else {
            t = mem_write_int(c, insn, addr, nbytes, get_x(c, rt, false));
            if (t) return t;
        }
        return DBT_TRAP_NONE;
    }
    if ((insn >> 23) & 1) UNIMPL();
    /* LDXR/STXR family (pair = LDXP/STXP) */
    unsigned nbytes = 1u << size;
    if (pair && size < 2) UNIMPL();
    unsigned total = pair ? 2 * nbytes : nbytes;
    if (load) {
        if (rs != 31) UNIMPL();
        uint8_t buf[16];
        t = mem_read(c, insn, addr, total, buf);
        if (t) return t;
        for (unsigned i = 0; i < (pair ? 2u : 1u); i++) {
            uint64_t val = 0;
            memcpy(&val, buf + i * nbytes, nbytes);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            val = __builtin_bswap64(val) >> (64 - 8 * nbytes);
#endif
            set_x(c, i ? rt2 : rt, val, false);
        }
        c->excl_valid = true;
        { bool wok; c->excl_addr = excl_pa(c, addr, false, &wok); }
        c->excl_size = total;
        if (c->system_mode) {
            if (!c->excl_lock_held) excl_lock();
            unsigned cpu = (unsigned)c->st.sys.cpu_id;
            int slot = -1;
            for (int i = 0; i < 16; i++) {
                if (excl_res[i].valid && excl_res[i].cpu == cpu) slot = i;
                if (!excl_res[i].valid && slot < 0) slot = i;
            }
            if (slot >= 0) {
                excl_res[slot].valid = true;
                excl_res[slot].addr = c->excl_addr;
                excl_res[slot].size = total;
                excl_res[slot].cpu = cpu;
                __atomic_store_n(&excl_any, 1, __ATOMIC_RELEASE);
            }
            if (!c->excl_lock_held) excl_unlock();
        }
    } else {
        /* Bounds-check first: a faulting STXR traps, status untouched. */
        uint8_t dummy[16];
        t = mem_read(c, insn, addr, total, dummy);
        if (t) return t;
        bool wok;
        uint64_t pa = excl_pa(c, addr, true, &wok);
        if (!wok) {
            /* Regardless of monitor state: translated LDXR uses the
             * host monitor and does not set excl_valid here. */
            /* Write-permission fault (e.g. COW page): STXR must
             * raise the data abort so the kernel can make the page
             * writable, not silently report monitor failure --
             * otherwise a musl lock on a COW page spins forever
             * (Linux /init, Phase 5). mem_write raises the abort. */
            uint8_t buf[16] = {0};
            t = mem_write(c, insn, addr, total, buf);
            if (t) return t;
        }
        bool ok = c->excl_valid && c->excl_addr == pa &&
                  c->excl_size == total;
        if (ok && c->system_mode) {
            /* Registry is authoritative: a peer store may have
             * cleared the reservation since LDXR. */
            ok = false;
            for (int i = 0; i < 16; i++)
                if (excl_res[i].valid &&
                    excl_res[i].cpu == (unsigned)c->st.sys.cpu_id &&
                    excl_res[i].addr == pa && excl_res[i].size == total)
                    ok = true;
        }
        c->excl_valid = false;
        if (c->system_mode)
            for (int i = 0; i < 16; i++)
                if (excl_res[i].valid &&
                    excl_res[i].cpu == (unsigned)c->st.sys.cpu_id)
                    excl_res[i].valid = false;
        if (ok) {
            uint8_t buf[16];
            for (unsigned i = 0; i < (pair ? 2u : 1u); i++) {
                uint64_t val = get_x(c, i ? rt2 : rt, false);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                val = __builtin_bswap64(val << (64 - 8 * nbytes));
#endif
                memcpy(buf + i * nbytes, &val, nbytes);
            }
            t = mem_write(c, insn, addr, total, buf);
            if (t) return t;
        }
        set_w(c, rs, ok ? 0 : 1, false);
    }
    return DBT_TRAP_NONE;
}

static dbt_trap_kind exec_exclusive(interp_ctx *c, uint32_t insn)
{
    /* Hold the shared lock across STXR/CAS/CASP read-modify-write
     * in system mode so interpreter vCPUs cannot lose updates. */
    unsigned load = (insn >> 22) & 1, pair = (insn >> 21) & 1;
    unsigned rs = (insn >> 16) & 31, rt2 = (insn >> 10) & 31;
    bool cas = ((insn >> 23) & 1) && pair && rt2 == 31;
    bool casp = !(insn >> 31) && !((insn >> 23) & 1) && pair && rt2 == 31;
    bool stxr = !((insn >> 23) & 1) && !load && !casp;
    /* LDXR too: read + reservation registration must be atomic
     * against peer stores/STXR, else a peer update between the
     * read and registration is lost (found by l_smp counter). */
    bool lk = c->system_mode;
    (void)rs; (void)cas; (void)casp; (void)stxr;
    if (lk) { excl_lock(); c->excl_lock_held = true; }
    dbt_trap_kind t = exec_exclusive_inner(c, insn);
    if (lk) { c->excl_lock_held = false; excl_unlock(); }
    return t;
}

static dbt_trap_kind exec_lse_atomic_inner(interp_ctx *c, uint32_t insn)
{
    unsigned size = insn >> 30, nbytes = 1u << size;
    unsigned rs = (insn >> 16) & 31, opcode = (insn >> 12) & 0xF;
    unsigned rn = (insn >> 5) & 31, rt = insn & 31;
    uint64_t addr = get_x(c, rn, true);
    /* opcode = o3:opc. Valid: 0-7 LDADD..LDUMIN (o3=0), 8 SWP,
     * 12 LDAPR (o3=1, opc=4, Rs=11111, load-only, no writeback).
     * Reserved opcodes trap UNIMPL before any memory access, matching
     * the core decoder (translate-time trap regardless of address). */
    if (opcode > 8 && !(opcode == 12 && rs == 31)) UNIMPL();
    c->mem_align = nbytes;
    uint64_t old;
    dbt_trap_kind t = mem_read_int(c, insn, addr, nbytes, &old);
    if (t) return t;
    if (opcode == 12) { /* LDAPR b/h/w/x */
        if (rt != 31) set_x(c, rt, old, false);
        return DBT_TRAP_NONE;
    }
    uint64_t m = mask_w(8 * nbytes);
    uint64_t src = get_x(c, rs, false) & m;
    uint64_t nw;
    switch (opcode) {
    case 0: nw = (old + src) & m; break;                    /* LDADD */
    case 1: nw = old & ~src; break;                         /* LDCLR */
    case 2: nw = old ^ src; break;                          /* LDEOR */
    case 3: nw = old | src; break;                          /* LDSET */
    case 4: nw = sext_i(old, 8 * nbytes) > sext_i(src, 8 * nbytes) ? old : src; break;
    case 5: nw = sext_i(old, 8 * nbytes) < sext_i(src, 8 * nbytes) ? old : src; break;
    case 6: nw = old > src ? old : src; break;              /* LDUMAX */
    case 7: nw = old < src ? old : src; break;              /* LDUMIN */
    case 8: nw = src; break;                                /* SWP */
    default: UNIMPL();
    }
    t = mem_write_int(c, insn, addr, nbytes, nw);
    if (t) return t;
    if (rt != 31) set_x(c, rt, old, false);
    return DBT_TRAP_NONE;
}

static dbt_trap_kind exec_lse_atomic(interp_ctx *c, uint32_t insn)
{
    bool lk = c->system_mode;
    if (lk) { excl_lock(); c->excl_lock_held = true; }
    dbt_trap_kind t = exec_lse_atomic_inner(c, insn);
    if (lk) { c->excl_lock_held = false; excl_unlock(); }
    return t;
}

/* AdvSIMD load/store structure (multi, single-lane LD1/ST1, replicate). */
static dbt_trap_kind exec_ldst_structure(interp_ctx *c, uint32_t insn)
{
    unsigned q = (insn >> 30) & 1;
    unsigned multi = ((insn >> 24) & 0x3F) == 0x0C; /* 001100 vs 001101 */
    unsigned load = (insn >> 22) & 1;
    unsigned rm = (insn >> 16) & 31;
    unsigned rn = (insn >> 5) & 31, rt = insn & 31;
    bool post = (insn >> 23) & 1;
    uint64_t base = get_x(c, rn, true);
    dbt_trap_kind t;

    if (multi) {
        unsigned opcode = (insn >> 12) & 0xF, size = (insn >> 10) & 3;
        unsigned regs, structures;
        switch (opcode) {
        case 0x7: regs = 1; structures = 1; break; /* LD1 1 reg */
        case 0xA: regs = 2; structures = 1; break; /* LD1 2 regs */
        case 0x6: regs = 3; structures = 1; break; /* LD1 3 regs */
        case 0x2: regs = 4; structures = 1; break; /* LD1 4 regs */
        case 0x8: regs = 2; structures = 2; break; /* LD2 */
        case 0x4: regs = 3; structures = 3; break; /* LD3 */
        case 0x0: regs = 4; structures = 4; break; /* LD4 */
        default: UNIMPL();
        }
        unsigned esize = 8u << size;
        unsigned regbytes = q ? 16 : 8;
        /* LD2/LD3/LD4 {v.1d} is reserved (only LD1/ST1 has a 1D form);
         * Rm must be 0 when not post-indexed. Both trap UNIMPL. */
        if (esize == 64 && !q && structures > 1) UNIMPL();
        if (!post && rm != 0) UNIMPL();
        unsigned total = regs * regbytes;
        unsigned lanes = regbytes * 8 / esize;
        uint8_t buf[64];
        if (load) {
            t = mem_read(c, insn, base, total, buf);
            if (t) return t;
            /* Zero destination regs first (upper half for Q=0). */
            for (unsigned r = 0; r < regs; r++) set_v(c, (rt + r) & 31, 0);
            unsigned elems = total * 8 / esize;
            for (unsigned i = 0; i < elems; i++) {
                uint64_t val = 0;
                memcpy(&val, buf + i * (esize / 8), esize / 8);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                val = __builtin_bswap64(val) >> (64 - esize);
#endif
                unsigned reg = (i % structures) +
                               (i / (structures * lanes)) * structures;
                unsigned lane = (i / structures) % lanes;
                set_lane(c, (rt + reg) & 31, esize, lane, val);
            }
        } else {
            unsigned elems = total * 8 / esize;
            for (unsigned i = 0; i < elems; i++) {
                unsigned reg = (i % structures) +
                               (i / (structures * lanes)) * structures;
                unsigned lane = (i / structures) % lanes;
                uint64_t val = get_lane(c, (rt + reg) & 31, esize, lane);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                val = __builtin_bswap64(val << (64 - esize));
#endif
                memcpy(buf + i * (esize / 8), &val, esize / 8);
            }
            t = mem_write(c, insn, base, total, buf);
            if (t) return t;
        }
        if (post) {
            uint64_t inc = rm == 31 ? total : get_x(c, rm, false);
            set_x(c, rn, base + inc, true);
        }
        return DBT_TRAP_NONE;
    }

    /* Single structure. opcode3 bits15-13 encodes element class and
     * the high count bit; R (bit21) is the low count bit:
     *   opcode3 0/1: B lane, 2/3: H lane, 4/5: S/D lane, 6/7: replicate
     *   count = ((opcode3 & 1) << 1 | R) + 1
     * Lane index: B: Q:S:size, H: Q:S:size[1] (size[0]=0),
     * S: Q:S (size=00), D: Q (S=0, size=01). Verified against
     * assembler encodings (ld1 {v0.h}[3]=0x0d405820 etc.). */
    unsigned opcode3 = (insn >> 13) & 7, rbit = (insn >> 21) & 1;
    unsigned sbit = (insn >> 12) & 1, size = (insn >> 10) & 3;
    unsigned count = (((opcode3 & 1) << 1) | rbit) + 1;
    if (!post && rm != 0) UNIMPL();
    if (opcode3 >= 6) { /* LD1R/LD2R/LD3R/LD4R replicate (load only) */
        if (!load || sbit) UNIMPL();
        unsigned esize = 8u << size;
        unsigned nbytes = esize / 8;
        uint8_t buf[32];
        t = mem_read(c, insn, base, count * nbytes, buf);
        if (t) return t;
        unsigned lanes = (q ? 128 : 64) / esize;
        for (unsigned r = 0; r < count; r++) {
            uint64_t val = 0;
            memcpy(&val, buf + r * nbytes, nbytes);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            val = __builtin_bswap64(val) >> (64 - esize);
#endif
            set_v(c, (rt + r) & 31, 0);
            for (unsigned i = 0; i < lanes; i++)
                set_lane(c, (rt + r) & 31, esize, i, val);
        }
        if (post) {
            uint64_t inc = rm == 31 ? count * nbytes : get_x(c, rm, false);
            set_x(c, rn, base + inc, true);
        }
        return DBT_TRAP_NONE;
    }
    unsigned esize, index;
    if (opcode3 < 2) {          /* B lane */
        esize = 8; index = (q << 3) | (sbit << 2) | size;
    } else if (opcode3 < 4) {   /* H lane */
        if (size & 1) UNIMPL();
        esize = 16; index = (q << 2) | (sbit << 1) | (size >> 1);
    } else if (size == 0) {     /* S lane */
        esize = 32; index = (q << 1) | sbit;
    } else if (size == 1 && !sbit) { /* D lane */
        esize = 64; index = q;
    } else UNIMPL();
    unsigned nbytes = esize / 8;
    if (load) {
        uint8_t buf[32];
        t = mem_read(c, insn, base, count * nbytes, buf);
        if (t) return t;
        for (unsigned r = 0; r < count; r++) {
            uint64_t val = 0;
            memcpy(&val, buf + r * nbytes, nbytes);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            val = __builtin_bswap64(val) >> (64 - esize);
#endif
            set_lane(c, (rt + r) & 31, esize, index, val);
        }
    } else {
        uint8_t buf[32];
        for (unsigned r = 0; r < count; r++) {
            uint64_t val = get_lane(c, (rt + r) & 31, esize, index);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            val = __builtin_bswap64(val << (64 - esize));
#endif
            memcpy(buf + r * nbytes, &val, nbytes);
        }
        t = mem_write(c, insn, base, count * nbytes, buf);
        if (t) return t;
    }
    if (post) {
        uint64_t inc = rm == 31 ? count * nbytes : get_x(c, rm, false);
        set_x(c, rn, base + inc, true);
    }
    return DBT_TRAP_NONE;
}

/* ------------------------------------------------------------------ */
/* FP scalar                                                           */
/* ------------------------------------------------------------------ */

static dbt_trap_kind exec_fp_scalar(interp_ctx *c, uint32_t insn)
{
    unsigned sf = insn >> 31;
    unsigned type = (insn >> 22) & 3;
    unsigned rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
    if (type == 2) {
        /* FMOV X<->V.D[1] is the one type==10 form covered:
         * sf=1, rmode=01, opcode 110 (to GP) / 111 (to V.D[1]). */
        unsigned rmode = (insn >> 19) & 3, opcode = (insn >> 16) & 7;
        if (sf && rmode == 1 && (opcode == 6 || opcode == 7) &&
            ((insn >> 10) & 0x3F) == 0 && ((insn >> 21) & 1)) {
            if (opcode == 6) set_x(c, rd, get_vhi(c, rn), false);
            else set_lane(c, rd, 64, 1, get_x(c, rn, false));
            return DBT_TRAP_NONE;
        }
        UNIMPL(); /* bfloat16 scalar etc: not covered */
    }

    /* FMADD family: bits31-24 = 00011111 */
    if ((insn >> 24) == 0x1F) {
        unsigned o1 = (insn >> 21) & 1, o0 = (insn >> 15) & 1;
        unsigned ra = (insn >> 10) & 31;
        int prev = fp_begin(c);
        double r;
        if (type == 0) {
            float a = get_f32(c, rn), b = get_f32(c, rm), d = get_f32(c, ra);
            /* FMADD ab+c, FMSUB -ab+c, FNMADD -ab-c, FNMSUB ab-c
             * (verified against qemu native execution) */
            if (o0 ^ o1) a = -a;
            if (o1) d = -d;
            r = fmaf(a, b, d);
            set_f32(c, rd, (float)r);
        } else {
            double a = get_fp(c, rn, type), b = get_fp(c, rm, type),
                   d = get_fp(c, ra, type);
            if (o0 ^ o1) a = -a;
            if (o1) d = -d;
            r = fma(a, b, d);
            set_fp(c, rd, type, r);
        }
        fp_end(c, prev);
        return DBT_TRAP_NONE;
    }
    if (((insn >> 24) & 0x1F) != 0x1E) UNIMPL();
    /* bits28-24 = 11110 from here; bit29 must be 0, bit30 = 0 for DP1/2,
     * sf distinguishes convert-to/from-GP forms. */

    if (!((insn >> 21) & 1)) {
        /* Fixed-point convert: sf 00 11110 type 0 rmode opcode scale Rn Rd */
        if ((insn >> 29) & 3) UNIMPL();
        unsigned rmode = (insn >> 19) & 3, opcode = (insn >> 16) & 7;
        unsigned scale = 64 - ((insn >> 10) & 0x3F);
        if (opcode >= 2 && opcode <= 3) { /* SCVTF/UCVTF fixed */
            int prev = fp_begin(c);
            double v = int_to_fp_t(get_x(c, rn, false), sf, opcode == 3, scale, type);
            set_fp(c, rd, type, v);
            fp_end(c, prev);
            return DBT_TRAP_NONE;
        }
        if (opcode <= 1) { /* FCVT*S/U fixed: rmode = rounding kind */
            unsigned kind = rmode; /* 0 N,1 P,2 M,3 Z */
            uint64_t r = fp_to_int(c, get_fp(c, rn, type), kind, sf,
                                   opcode == 1, scale);
            set_x(c, rd, r, false);
            return DBT_TRAP_NONE;
        }
        UNIMPL();
    }

    unsigned bits11_10 = (insn >> 10) & 3;
    if (bits11_10 == 2 && !sf && !((insn >> 29) & 3)) {
        /* FP DP2: type 1 Rm opcode(4) 10 Rn Rd */
        unsigned opcode = (insn >> 12) & 0xF;
        if (opcode > 8) UNIMPL();
        int prev = fp_begin(c);
        if (type == 0) {
            float a = get_f32(c, rn), b = get_f32(c, rm), r;
            switch (opcode) {
            case 0: r = a * b; break;
            case 1: r = a / b; break;
            case 2: r = a + b; break;
            case 3: r = a - b; break;
            case 4: r = (float)fp_max_prop(a, b); break;
            case 5: r = (float)fp_min_prop(a, b); break;
            case 6: r = (float)fp_max(a, b); break;
            case 7: r = (float)fp_min(a, b); break;
            case 8: r = -(a * b); break;
            default: fp_end(c, prev); UNIMPL();
            }
            set_f32(c, rd, r);
        } else {
            double a = get_fp(c, rn, type), b = get_fp(c, rm, type), r;
            switch (opcode) {
            case 0: r = a * b; break;
            case 1: r = a / b; break;
            case 2: r = a + b; break;
            case 3: r = a - b; break;
            case 4: r = fp_max_prop(a, b); break;
            case 5: r = fp_min_prop(a, b); break;
            case 6: r = fp_max(a, b); break;
            case 7: r = fp_min(a, b); break;
            case 8: r = -(a * b); break;
            default: fp_end(c, prev); UNIMPL();
            }
            set_fp(c, rd, type, r);
        }
        fp_end(c, prev);
        return DBT_TRAP_NONE;
    }
    if (bits11_10 == 3 && !sf && !((insn >> 29) & 3)) {
        /* FCSEL: type 1 Rm cond 11 Rn Rd */
        unsigned cond = (insn >> 12) & 0xF;
        unsigned src = cond_holds(c->st.nzcv, cond) ? rn : rm;
        /* preserve exact bits (NaN payload, denormals: no flush) */
        unsigned nbytes = type == 1 ? 8 : type == 0 ? 4 : 2;
        set_vlo(c, rd, get_vlo(c, src) & mask_w(8 * nbytes));
        return DBT_TRAP_NONE;
    }
    if (bits11_10 == 1 && !sf && !((insn >> 29) & 3)) {
        /* FCCMP/FCCMPE: type 1 Rm cond 01 Rn op nzcv.
         * cond holds -> compare like FCMP/FCMPE (op=1 signalling:
         * IOC on any NaN; either form IOC on sNaN); cond false ->
         * NZCV = nzcv imm, no compare, no IOC. */
        unsigned cond = (insn >> 12) & 0xF;
        if (!cond_holds(c->st.nzcv, cond)) {
            c->st.nzcv = (uint64_t)(insn & 0xF) << 28;
            return DBT_TRAP_NONE;
        }
        double a = get_fp(c, rn, type), b = get_fp(c, rm, type);
        bool signaling = (insn >> 4) & 1;
        if (isnan(a) || isnan(b)) {
            c->st.nzcv = nzcv_of(false, false, true, true);
            unsigned qbit = type == 1 ? 51 : type == 0 ? 22 : 9;
            bool snan = (isnan(a) && !((get_vlo(c, rn) >> qbit) & 1)) ||
                        (isnan(b) && !((get_vlo(c, rm) >> qbit) & 1));
            if (signaling || snan) c->st.fpsr |= 1ull << 0;
        } else if (a == b) c->st.nzcv = nzcv_of(false, true, true, false);
        else if (a < b) c->st.nzcv = nzcv_of(true, false, false, false);
        else c->st.nzcv = nzcv_of(false, false, true, false);
        return DBT_TRAP_NONE;
    }
    if (((insn >> 12) & 0xF) == 2 && bits11_10 == 0 && !sf && !((insn >> 29) & 3)) {
        /* FCMP/FCMPE: type 1 Rm 0010 00 Rn op2 */
        unsigned op2 = insn & 0x1F;
        if (op2 & ~0x18u) UNIMPL();
        double a = get_fp(c, rn, type);
        double b = (op2 & 8) ? 0.0 : get_fp(c, rm, type);
        bool signaling = op2 & 0x10;
        if (isnan(a) || isnan(b)) {
            c->st.nzcv = nzcv_of(false, false, true, true); /* unordered */
            /* IOC if signaling NaN input or FCMPE */
            unsigned qbit = type == 1 ? 51 : type == 0 ? 22 : 9;
            bool snan = (isnan(a) && !((get_vlo(c, rn) >> qbit) & 1)) ||
                        (isnan(b) && !(op2 & 8) &&
                         !((get_vlo(c, rm) >> qbit) & 1));
            if (signaling || snan) c->st.fpsr |= 1ull << 0;
        } else if (a == b) c->st.nzcv = nzcv_of(false, true, true, false);
        else if (a < b) c->st.nzcv = nzcv_of(true, false, false, false);
        else c->st.nzcv = nzcv_of(false, false, true, false);
        return DBT_TRAP_NONE;
    }
    if (((insn >> 10) & 7) == 4 && !sf && !((insn >> 29) & 3)) {
        /* FMOV immediate: type 1 imm8 100 Rd (bits12-10=100) */
        unsigned imm8 = (insn >> 13) & 0xFF;
        int prev = fp_begin(c);
        set_fp(c, rd, type, fp_imm_expand(imm8));
        fp_end(c, prev);
        return DBT_TRAP_NONE;
    }
    if (((insn >> 10) & 0x1F) == 0x10 && !sf && !((insn >> 29) & 3)) {
        /* FP DP1: type 1 rmode(2) opcode(4) 10000 Rn Rd */
        unsigned rmode = (insn >> 19) & 3, opcode = (insn >> 15) & 0xF;
        int prev = fp_begin(c);
        if (rmode == 0 && opcode <= 2) {
            /* FMOV reg / FABS / FNEG: exact sign-bit ops, denormal
             * and NaN payload preserved, no flush, no IDC/IOC. */
            unsigned nbytes = type == 1 ? 8 : type == 0 ? 4 : 2;
            uint64_t b = get_vlo(c, rn) & mask_w(8 * nbytes);
            uint64_t sign = 1ull << (8 * nbytes - 1);
            if (opcode == 1) b &= ~sign;
            else if (opcode == 2) b ^= sign;
            set_vlo(c, rd, b);
            fp_end(c, prev);
            return DBT_TRAP_NONE;
        }
        if (rmode == 0 && opcode == 6 && type == 1) {
            /* BFCVT Hd, Sn: single input flushes per FZ (+IDC);
             * narrowing itself is RN here regardless of RMode. */
            set_vlo(c, rd, float_to_bf16(get_f32(c, rn)));
            fp_end(c, prev);
            return DBT_TRAP_NONE;
        }
        if (!((rmode == 0 && (opcode == 3 || opcode == 4 || opcode == 5 ||
                              opcode == 7 || (opcode >= 8 && opcode <= 15 &&
                                              opcode != 13))) ||
              (rmode == 1 && opcode <= 3 && type == 1))) {
            fp_end(c, prev);
            UNIMPL();
        }
        double a_raw = get_fp_raw(c, rn, type);
        double a = fp_flush_in(c, a_raw, fp_type_esize(type));
        if (rmode == 0 && opcode == 3) { /* FSQRT */
            if (type == 0) set_f32(c, rd, sqrtf((float)a));
            else set_fp(c, rd, type, sqrt(a));
        } else if (rmode == 1 && opcode <= 3 && type == 1) {
            /* FRINT32Z/X (opc0/1), FRINT64Z/X (opc2/3): round to
             * integral (Z trunc, X nearest-even), overflow/NaN ->
             * INT32_MIN/INT64_MIN as double. Verified qemu. */
            bool is32 = opcode <= 1;
            double r = (opcode & 1) ? frint_mode(a, 0) : trunc(a);
            double lo = is32 ? -2147483648.0 : -9223372036854775808.0;
            double hi = is32 ? 2147483647.0 : 9223372036854775807.0;
            if (isnan(a) || r < lo || r > hi) r = lo;
            if (!isnan(a) && !isinf(a) && r != a)
                c->st.fpsr |= 1ull << 4; /* IXC */
            set_fp(c, rd, type, r);
        } else if (rmode == 0 && (opcode == 4 || opcode == 5 || opcode == 7)) {
            /* FCVT: opcode 4=to S, 5=to D, 7=to H. Half input is
             * exempt from FZ16 flush; S/D input flushes per FZ
             * (including S->D widening). Half output is exempt
             * from FZ16 flush; S output flushes per FZ. */
            unsigned dst_type = opcode == 4 ? 0 : opcode == 5 ? 1 : 3;
            set_fp_conv(c, rd, dst_type, type == 3 ? a_raw : a);
        } else if (rmode == 0 && opcode >= 8 && opcode <= 15 && opcode != 13) {
            /* FRINT: 8 N,9 P,10 M,11 Z,12 A,14 X,15 I */
            static const int rmodes[8] = { 0, 1, 2, 3, 4, -1, -2, -3 };
            int m = rmodes[opcode - 8];
            unsigned kind = m >= 0 ? (unsigned)m
                                   : (unsigned)((c->st.fpcr >> 22) & 3);
            double r = frint_mode(a, kind);
            /* All FRINT variants except FRINTI (m==-3) set FPSR.IXC
             * when inexact; set the cumulative bit directly. */
            if (m != -3 && !isinf(a) && !isnan(a) && r != a)
                c->st.fpsr |= 1ull << 4;
            set_fp(c, rd, type, r);
        } else { fp_end(c, prev); UNIMPL(); }
        fp_end(c, prev);
        return DBT_TRAP_NONE;
    }
    if (((insn >> 10) & 0x3F) == 0 && !((insn >> 29) & 3)) {
        /* Convert GP<->FP: sf 00 11110 type 1 rmode opcode 000000 Rn Rd */
        unsigned rmode = (insn >> 19) & 3, opcode = (insn >> 16) & 7;
        if (opcode == 2 || opcode == 3) { /* SCVTF/UCVTF (rmode must 0) */
            if (rmode != 0) UNIMPL();
            int prev = fp_begin(c);
            double v = int_to_fp_t(get_x(c, rn, false), sf, opcode == 3, 0, type);
            set_fp(c, rd, type, v);
            fp_end(c, prev);
            return DBT_TRAP_NONE;
        }
        if (opcode <= 1) { /* FCVTNS/PS/MS/ZS + U variants */
            uint64_t r = fp_to_int(c, get_fp(c, rn, type), rmode, sf,
                                   opcode == 1, 0);
            set_x(c, rd, r, false);
            return DBT_TRAP_NONE;
        }
        if (opcode == 4 || opcode == 5) { /* FCVTAS/AU (rmode must 0) */
            if (rmode != 0) UNIMPL();
            uint64_t r = fp_to_int(c, get_fp(c, rn, type), 4, sf,
                                   opcode == 5, 0);
            set_x(c, rd, r, false);
            return DBT_TRAP_NONE;
        }
        if (opcode == 6 && rmode == 3 && type == 1 && !sf) {
            /* FJCVTZS Wd, Dn: JS ToInt32 -- NaN/inf -> 0, else
             * truncate toward zero modulo 2^32 (verified qemu). */
            double v = get_fp(c, rn, type);
            uint32_t r = 0;
            /* FPSR: IOC for NaN/inf/out-of-int32-range, IXC for
             * inexact (fraction discarded). Verified qemu. */
            if (isnan(v) || isinf(v) ||
                v >= 2147483648.0 || v < -2147483648.0)
                c->st.fpsr |= 1ull << 0;
            if (!isnan(v) && !isinf(v) && trunc(v) != v)
                c->st.fpsr |= 1ull << 4;
            if (!isnan(v) && !isinf(v)) {
                double tv = trunc(v);
                double m = tv - trunc(tv / 4294967296.0) * 4294967296.0;
                if (m < 0) m += 4294967296.0;
                r = (uint32_t)m;
            }
            set_x(c, rd, r, false);
            return DBT_TRAP_NONE;
        }
        if (opcode == 6 || opcode == 7) { /* FMOV GP<->FP */
            if (type == 2) UNIMPL();
            if (rmode == 0) {
                /* width check: S<->W (sf0), D<->X (sf1), H<->W/X */
                if (type == 0 && sf) UNIMPL();
                if (type == 1 && !sf) UNIMPL();
                unsigned nbytes = type == 1 ? 8 : type == 0 ? 4 : 2;
                if (opcode == 6) /* FP -> GP */
                    set_x(c, rd, get_vlo(c, rn) & mask_w(8 * nbytes), false);
                else /* GP -> FP */
                    set_vlo(c, rd, get_x(c, rn, false) & mask_w(8 * nbytes));
                return DBT_TRAP_NONE;
            }
            UNIMPL();
        }
        UNIMPL();
    }
    UNIMPL();
}

/* ------------------------------------------------------------------ */
/* AdvSIMD                                                             */
/* ------------------------------------------------------------------ */

static int64_t lane_s(const interp_ctx *c, unsigned r, unsigned esize, unsigned i)
{
    return sext_i(get_lane(c, r, esize, i), esize);
}
/* Saturating clamp; sets FPSR.QC (bit 27) when clamping actually
 * occurs, as hardware does for the saturating AdvSIMD ops. */
static int64_t sat_s(interp_ctx *c, int64_t v, unsigned esize)
{
    int64_t hi = (int64_t)((1ull << (esize - 1)) - 1), lo = -hi - 1;
    if (v > hi) { c->st.fpsr |= 1ull << 27; return hi; }
    if (v < lo) { c->st.fpsr |= 1ull << 27; return lo; }
    return v;
}
static uint64_t sat_u(interp_ctx *c, int64_t v, unsigned esize)
{
    if (v < 0) { c->st.fpsr |= 1ull << 27; return 0; }
    uint64_t hi = mask_w(esize);
    if ((uint64_t)v > hi) { c->st.fpsr |= 1ull << 27; return hi; }
    return (uint64_t)v;
}
static uint32_t pmul8(uint32_t a, uint32_t b)
{
    uint32_t r = 0;
    for (int i = 0; i < 8; i++) if ((b >> i) & 1) r ^= a << i;
    return r;
}

/* FP lane read/write as double by esize (16/32/64). Reads take the
 * real ctx (not a snapshot copy) so FPSR.IDC from a flushed denormal
 * input lands in guest state; callers accumulate results in a
 * separate res vector and only write c->st.v[rd] at the end, so
 * source lanes in c are still the pre-instruction values. Writes go
 * into the caller's res accumulator for the same reason. */
static void set_lane_val(__uint128_t *vec, unsigned esize, unsigned i,
                         uint64_t val)
{
    unsigned sh = i * esize;
    __uint128_t m = (__uint128_t)mask_w(esize) << sh;
    *vec = (*vec & ~m) | (((__uint128_t)(val & mask_w(esize))) << sh);
}
static double get_flane(interp_ctx *c, unsigned r, unsigned esize, unsigned i)
{
    return fp_flush_in(c, fp_bits_to_double(get_lane(c, r, esize, i), esize),
                       esize);
}
static double get_flane_raw(interp_ctx *c, unsigned r, unsigned esize,
                            unsigned i)
{
    return fp_bits_to_double(get_lane(c, r, esize, i), esize);
}
static void set_flane(interp_ctx *c, __uint128_t *res, unsigned esize,
                      unsigned i, double v)
{
    set_lane_val(res, esize, i, fp_result_bits(c, esize, v, false));
}
/* FCVT destination lane: half output exempt from FZ16 flush. */
static void set_flane_conv(interp_ctx *c, __uint128_t *res, unsigned esize,
                           unsigned i, double v)
{
    set_lane_val(res, esize, i, fp_result_bits(c, esize, v, true));
}
static void set_flane_raw(__uint128_t *res, unsigned esize, unsigned i,
                          double v)
{
    set_lane_val(res, esize, i, fp_result_bits_raw(esize, v));
}

/* Three-same (vector or scalar single-lane). Returns false if unallocated. */
static bool simd_three_same(interp_ctx *c, uint32_t insn, bool scalar)
{
    unsigned q = (insn >> 30) & 1, u = (insn >> 29) & 1;
    unsigned size = (insn >> 22) & 3;
    unsigned rm = (insn >> 16) & 31, opcode = (insn >> 11) & 0x1F;
    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
    __uint128_t a = c->st.v[rn], b = c->st.v[rm], d = c->st.v[rd];
    __uint128_t res = 0;

    if (!scalar && (size == 0 || size == 2) &&
        ((opcode == 0x1D && !u) || (opcode == 0x19 && u))) {
        /* FMLAL/FMLSL (low H lanes) / FMLAL2/FMLSL2 (upper);
         * size0 = add, size2 = subtract. */
        unsigned lanes = q ? 4 : 2;
        unsigned off = opcode == 0x19 ? lanes : 0;
        int prev = fp_begin(c);
        for (unsigned i = 0; i < lanes; i++) {
            double x = get_flane(c, rn, 16, off + i);
            double y = get_flane(c, rm, 16, off + i);
            double acc = get_flane(c, rd, 32, i);
            set_flane(c, &res, 32, i,
                      (float)fma(size == 2 ? -x : x, y, acc));
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    if (opcode >= 0x18) { /* FP three-same: size<0>=sz, size<1>=variant */
        unsigned esize = (size & 1) ? 64 : 32;
        unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
        if (esize == 64 && !q && !scalar) return false;
        if (opcode == 0x19 && u) return false; /* FMLA/FMLS U=0 only */
        int prev = fp_begin(c);
        bool pairwise = (opcode == 0x1A && u && !(size & 2)) || /* FADDP */
                        (opcode == 0x1E && u);                   /* FMAXP/FMINP */
        for (unsigned i = 0; i < lanes; i++) {
            /* read from saved copies via temp ctx view */
            interp_ctx tmp = *c; tmp.st.v[rn] = a; tmp.st.v[rm] = b; tmp.st.v[rd] = d;
            double x, y;
            if (pairwise) {
                unsigned total = lanes * 2;
                unsigned i0 = 2 * i, i1 = 2 * i + 1;
                x = get_flane(c, i0 < lanes ? rn : rm, esize, i0 % lanes);
                y = get_flane(c, i1 < lanes ? rn : rm, esize, i1 % lanes);
                (void)total;
            } else {
                x = get_flane(c, rn, esize, i);
                y = get_flane(c, rm, esize, i);
            }
            double acc = opcode == 0x19 ? get_flane(c, rd, esize, i) : 0;
            double r;
            switch (opcode) {
            case 0x18: r = (size & 2) ? fp_min(x, y) : fp_max(x, y); break; /* FMAXNM/FMINNM */
            case 0x19: /* FMLA/FMLS */
                r = (size & 2) ? fma(-x, y, acc) : fma(x, y, acc);
                if (esize == 32) r = (float)r;
                break;
            case 0x1A:
                if (!u) r = (size & 2) ? x - y : x + y;      /* FADD/FSUB */
                else if (!(size & 2)) r = x + y;             /* FADDP */
                else r = fabs(x - y);                        /* FABD */
                break;
            case 0x1B: /* FMUL (U=1) / FMULX (U=0) */
                if (u) r = x * y;
                else r = (x == 0 && isinf(y)) || (y == 0 && isinf(x))
                         ? copysign(2.0, signbit(x) ^ signbit(y) ? -1.0 : 1.0) : x * y;
                break;
            case 0x1C: /* FCMEQ / FCMGE / FCMGT */
                if (!u) r = (x == y) ? -1.0 : 0.0;
                else if (!(size & 2)) r = (x >= y) ? -1.0 : 0.0;
                else r = (x > y) ? -1.0 : 0.0;
                /* write all-ones/zero bit pattern directly */
                {
                    interp_ctx o = *c; o.st.v[rd] = res;
                    set_lane(&o, rd, esize, i, r != 0.0 ? mask_w(esize) : 0);
                    res = o.st.v[rd];
                }
                continue;
            case 0x1D: /* FACGE/FACGT (U=1) */
                if (!u) { fp_end(c, prev); return false; }
                {
                    interp_ctx o = *c; o.st.v[rd] = res;
                    bool t = (size & 2) ? fabs(x) > fabs(y)
                                        : fabs(x) >= fabs(y);
                    set_lane(&o, rd, esize, i, t ? mask_w(esize) : 0);
                    res = o.st.v[rd];
                }
                continue;
            case 0x1E: /* FMAX/FMIN/FMAXP/FMINP (NaN propagates) */
                r = (size & 2) ? fp_min_prop(x, y) : fp_max_prop(x, y);
                break;
            case 0x1F: /* FDIV (U=1) / FRECPS (U=0,size<1>=0) / FRSQRTS (U=0,size<1>=1) */
                r = u ? x / y : (size & 2) ? (3.0 - x * y) / 2.0 : 2.0 - x * y;
                break;
            default: fp_end(c, prev); return false;
            }
            if (esize == 32 && opcode != 0x19) {
                /* recompute in float for exact single rounding where the
                 * double result could double-round: add/sub/mul/div of
                 * floats in double then rounded to float is exact for
                 * +,-,*,/ (double has >2x precision) except subnormal
                 * edge cases; acceptable and documented. */
                r = (float)r;
            }
            set_flane(c, &res, esize, i, r);
        }
        fp_end(c, prev);
        c->st.v[rd] = scalar && esize == 32 ? (res & 0xFFFFFFFFull) : res;
        if (scalar && esize == 64) c->st.v[rd] = res & ~( (__uint128_t)0) >> 64;
        return true;
    }

    /* Integer three-same */
    if (opcode == 0x03) { /* logical: size selects op, esize=8 lanes */
        if (u && size != 0) return false;
        __uint128_t r;
        switch (size) {
        case 0: r = u ? a ^ b : a & b; break;   /* EOR/AND */
        case 1: r = a & ~b; break;              /* BIC */
        case 2: r = a | b; break;               /* ORR */
        default: r = a | ~b; break;             /* ORN */
        }
        c->st.v[rd] = q || scalar ? r : (r & (((__uint128_t)1 << 64) - 1));
        if (scalar) c->st.v[rd] = r & (((__uint128_t)1 << 64) - 1);
        return true;
    }
    unsigned esize = 8u << size;
    unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
    if (scalar && size == 0 && opcode != 0x0B && opcode != 0x0C && opcode != 0x0D) {
        /* scalar byte forms exist only for saturating ops; others use
         * size>=1 encodings. Be permissive: execute as 8-bit lane. */
    }
    bool pairwise = opcode == 0x14 || opcode == 0x15 || opcode == 0x17;
    interp_ctx tmp = *c; tmp.st.v[rn] = a; tmp.st.v[rm] = b; tmp.st.v[rd] = d;
    for (unsigned i = 0; i < lanes; i++) {
        uint64_t x, y;
        if (pairwise) {
            unsigned i0 = 2 * i, i1 = 2 * i + 1;
            x = get_lane(&tmp, i0 < lanes ? rn : rm, esize, i0 % lanes);
            y = get_lane(&tmp, i1 < lanes ? rn : rm, esize, i1 % lanes);
        } else {
            x = get_lane(&tmp, rn, esize, i);
            y = get_lane(&tmp, rm, esize, i);
        }
        int64_t sx = sext_i(x, esize), sy = sext_i(y, esize);
        uint64_t acc = get_lane(&tmp, rd, esize, i);
        uint64_t r;
        switch (opcode) {
        case 0x00: r = (uint64_t)((( __int128)(u ? ( (__int128)x + y) : ((__int128)sx + sy))) >> 1); break; /* HADD */
        case 0x01: /* SQADD/UQADD */
            if (u) {
                if (x > mask_w(esize) - y) { c->st.fpsr |= 1ull << 27; r = mask_w(esize); }
                else r = x + y;
            } else r = (uint64_t)sat_s(c, (int64_t)((__int128)sx + sy > INT64_MAX ? INT64_MAX : (__int128)sx + sy < INT64_MIN ? INT64_MIN : sx + sy), esize);
            break;
        case 0x02: r = (uint64_t)(((__int128)(u ? ((__int128)x + y) : ((__int128)sx + sy)) + 1) >> 1); break; /* RHADD */
        case 0x04: r = (uint64_t)((__int128)(u ? ((__int128)x - y) : ((__int128)sx - sy)) >> 1); break; /* HSUB */
        case 0x05: /* SQSUB/UQSUB */
            if (u) {
                if (x >= y) r = x - y;
                else { c->st.fpsr |= 1ull << 27; r = 0; }
            } else r = (uint64_t)sat_s(c, sx - sy, esize);
            break;
        case 0x06: r = (u ? x > y : sx > sy) ? mask_w(esize) : 0; break;    /* CMGT/CMHI */
        case 0x07: r = (u ? x >= y : sx >= sy) ? mask_w(esize) : 0; break;  /* CMGE/CMHS */
        case 0x08: case 0x09: case 0x0A: case 0x0B: { /* shifts by reg */
            int sh = (int)(int8_t)(y & 0xFF);
            bool sat = opcode == 0x09 || opcode == 0x0B;
            bool rounding = opcode == 0x0A || opcode == 0x0B;
            if (sh >= 0) {
                if (sh >= (int)esize) {
                    r = sat ? (u ? mask_w(esize) : (sx < 0 ? (1ull << (esize - 1)) : mask_w(esize - 1)))
                            : 0;
                    if (sat && !u && sx >= 0) r = mask_w(esize - 1);
                    if (x == 0) r = 0;
                    else if (sat) c->st.fpsr |= 1ull << 27; /* QC */
                } else {
                    __int128 v = u ? (__int128)x << sh : (__int128)sx << sh;
                    if (sat) r = u ? sat_u(c, v > ( (__int128)1 << 62) ? INT64_MAX : (int64_t)v, esize)
                                   : (uint64_t)sat_s(c, v > INT64_MAX ? INT64_MAX : v < INT64_MIN ? INT64_MIN : (int64_t)v, esize);
                    else r = (uint64_t)v & mask_w(esize);
                }
            } else {
                unsigned rsh = -sh;
                uint64_t v;
                if (rsh >= esize) v = (!u && sx < 0) ? mask_w(esize) : 0;
                else if (u) v = rounding ? (x + (1ull << (rsh - 1))) >> rsh : x >> rsh;
                else v = (uint64_t)(rounding ? (sx + (1ll << (rsh - 1))) >> rsh : sx >> rsh);
                r = v & mask_w(esize);
                if (sat && !u) r = (uint64_t)sat_s(c, sext_i(r, esize), esize);
            }
            break;
        }
        case 0x0C: r = u ? (x > y ? x : y) : (uint64_t)(sx > sy ? sx : sy); break; /* SMAX/UMAX */
        case 0x0D: r = u ? (x < y ? x : y) : (uint64_t)(sx < sy ? sx : sy); break; /* SMIN/UMIN */
        case 0x0E: r = u ? (x > y ? x - y : y - x)
                         : (uint64_t)(sx > sy ? sx - sy : sy - sx); break;  /* ABD */
        case 0x0F: { uint64_t diff = u ? (x > y ? x - y : y - x)
                                       : (uint64_t)(sx > sy ? sx - sy : sy - sx);
                     r = acc + diff; break; }                               /* ABA */
        case 0x10: r = u ? x - y : x + y; break;                             /* ADD/SUB */
        case 0x11: r = u ? (x == y ? mask_w(esize) : 0)
                         : ((x & y) ? mask_w(esize) : 0); break;            /* CMEQ/CMTST */
        case 0x12: r = u ? acc - x * y : acc + x * y; break;                /* MLA/MLS */
        case 0x13: r = u ? (esize == 8 ? pmul8((uint32_t)x, (uint32_t)y) : 0)
                         : x * y; break;                                     /* MUL/PMUL */
        case 0x14: r = u ? (x > y ? x : y) : (uint64_t)(sx > sy ? sx : sy); break; /* MAXP */
        case 0x15: r = u ? (x < y ? x : y) : (uint64_t)(sx < sy ? sx : sy); break; /* MINP */
        case 0x16: { /* SQDMULH (U=0) / SQRDMULH (U=1):
                      * saturate((2*x*y + (rounding ? 1<<(esize-1) : 0))
                      *          >> esize) */
            if (esize == 64) return false;
            __int128 v = (__int128)sx * sy * 2;
            if (u) v += (__int128)1 << (esize - 1);
            v >>= esize;
            r = (uint64_t)sat_s(c, v > INT64_MAX ? INT64_MAX : v < INT64_MIN ? INT64_MIN : (int64_t)v, esize);
            break;
        }
        case 0x17: r = x + y; break;                                         /* ADDP */
        default: return false;
        }
        interp_ctx o = *c; o.st.v[rd] = res;
        set_lane(&o, rd, esize, i, r & mask_w(esize));
        res = o.st.v[rd];
    }
    c->st.v[rd] = res;
    return true;
}

/* BF16 lane helpers. BFDOT/BFMMLA flush denormal BF16 inputs and
 * the single accumulator to zero unconditionally, with no
 * FPSR.IDC (verified against qemu/native, FZ set or clear);
 * BFMLALB/T instead has plain FMLA flush semantics (see
 * bf16_to_float_fmla below). BFCVT/BFCVTN conversion
 * does not: it preserves a denormal BF16 result when FZ is clear
 * and flushes the single input with IDC when FZ is set. */
static float bf16_to_float(uint16_t h)
{
    if ((h & 0x7F80u) == 0 && (h & 0x7Fu) != 0)
        h &= 0x8000u; /* denormal BF16 input -> signed zero */
    uint32_t bits = (uint32_t)h << 16;
    float f; memcpy(&f, &bits, 4); return f;
}
static double get_flane_bfacc(interp_ctx *c, unsigned r, unsigned i)
{
    double v = get_flane_raw(c, r, 32, i);
    if (v != 0.0 && !isnan(v) && fabs(v) < 0x1p-126)
        return copysign(0.0, v);
    return v;
}
static void set_flane_bf(interp_ctx *c, __uint128_t *res, unsigned i,
                         double v)
{
    float f = (float)v;
    if (!isnan(f) && ((f != 0.0f && fabsf(f) < 0x1p-126f) ||
                      (f == 0.0f && v != 0.0))) {
        feclearexcept(FE_UNDERFLOW | FE_INEXACT);
        c->st.fpsr |= FPSR_UFC;
        set_lane_val(res, 32, i, signbit(f) ? 0x80000000u : 0);
        return;
    }
    set_flane(c, res, 32, i, v);
}
static uint16_t float_to_bf16(float f)
{
    uint32_t bits; memcpy(&bits, &f, 4);
    if (isnan(f)) return (uint16_t)((bits >> 16) | 0x40);
    uint32_t lsb = (bits >> 16) & 1;
    bits += 0x7FFF + lsb; /* round to nearest even */
    return (uint16_t)(bits >> 16);
}

/* BFMLALB/T widening: unlike BFDOT/BFMMLA above (unconditional
 * denormal flush), BFMLAL has plain FMLA semantics -- denormal
 * BF16 input, accumulator and result are preserved with FZ=0 and
 * flushed (IDC/UFC) only under FZ=1. Verified qemu -cpu max
 * 2026-12-23: bf16 denorm 0x0001 * 2 + 0 = 0x00020000, fpsr=0;
 * FZ=1 gives 0 with IDC. Do not route BFMLAL through
 * bf16_to_float/get_flane_bfacc/set_flane_bf. */
static float bf16_to_float_fmla(interp_ctx *c, uint16_t h)
{
    uint32_t bits = (uint32_t)h << 16;
    float f; memcpy(&f, &bits, 4);
    return (float)fp_flush_in(c, f, 32);
}

/* Three-same-extra (bit21=0, bit10=1): FP16 arith, dot-product,
 * FCMLA/FCADD, SQRDMLAH/SH, BF16 dot/mmla, I8MM mmla, FMLAL.
 * Layouts/saturation verified against qemu -cpu max (2026-12-22). */
static bool simd_extra(interp_ctx *c, uint32_t insn, bool scalar)
{
    unsigned q = (insn >> 30) & 1, u = (insn >> 29) & 1;
    unsigned size = (insn >> 22) & 3;
    unsigned rm = (insn >> 16) & 31, opcode = (insn >> 11) & 0x1F;
    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
    interp_ctx tmp = *c;
    __uint128_t res = 0;

    if ((size & 1) && opcode <= 7) { /* FP16 three-same */
        unsigned lanes = scalar ? 1 : (q ? 8 : 4);
        bool pairwise = !scalar && u && (opcode == 0 || opcode == 6 ||
                              (opcode == 2 && size == 1));
        int prev = fp_begin(c);
        for (unsigned i = 0; i < lanes; i++) {
            double x, y;
            if (pairwise) {
                unsigned i0 = 2 * i, i1 = 2 * i + 1;
                x = get_flane(c, i0 < lanes ? rn : rm, 16, i0 % lanes);
                y = get_flane(c, i1 < lanes ? rn : rm, 16, i1 % lanes);
            } else {
                x = get_flane(c, rn, 16, i);
                y = get_flane(c, rm, 16, i);
            }
            double acc = opcode == 1 ? get_flane(c, rd, 16, i) : 0;
            double r;
            bool cmp = false;
            switch (opcode) {
            case 0: r = (size & 2) ? fp_min(x, y) : fp_max(x, y); break;
            case 1: r = (size & 2) ? fma(-x, y, acc) : fma(x, y, acc); break;
            case 2:
                if (!u) r = (size & 2) ? x - y : x + y;
                else if (size == 1) r = x + y;      /* FADDP */
                else r = fabs(x - y);               /* FABD */
                break;
            case 3: /* FMULX (U=0) / FMUL (U=1) */
                r = u ? x * y
                      : (x == 0 && isinf(y)) || (y == 0 && isinf(x))
                        ? copysign(2.0, signbit(x) ^ signbit(y) ? -1.0 : 1.0)
                        : x * y;
                break;
            case 4: cmp = true;
                r = !u ? (x == y) : (size & 2) ? (x > y) : (x >= y);
                break;
            case 5: if (!u) { fp_end(c, prev); return false; }
                cmp = true;
                r = (size & 2) ? fabs(x) > fabs(y) : fabs(x) >= fabs(y);
                break;
            case 6: r = (size & 2) ? fp_min_prop(x, y) : fp_max_prop(x, y); break;
            case 7:
                if (u) { if (size == 3) { fp_end(c, prev); return false; }
                         r = x / y; }
                else r = (size & 2) ? (3.0 - x * y) / 2.0 : 2.0 - x * y;
                break;
            default: fp_end(c, prev); return false;
            }
            if (cmp) set_lane_val(&res, 16, i, r != 0.0 ? 0xFFFF : 0);
            else set_flane(c, &res, 16, i, r);
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    if (opcode == 16 || opcode == 17) { /* SQRDMLAH/SH */
        if (!u || (size != 1 && size != 2)) return false;
        unsigned esize = size == 1 ? 16 : 32;
        unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
        for (unsigned i = 0; i < lanes; i++) {
            int64_t x = lane_s(&tmp, rn, esize, i);
            int64_t y = lane_s(&tmp, rm, esize, i);
            int64_t acc = lane_s(&tmp, rd, esize, i);
            __int128 prod = (__int128)2 * x * y + ((__int128)1 << (esize - 1));
            prod >>= esize;
            __int128 v = opcode == 16 ? (__int128)acc + prod
                                      : (__int128)acc - prod;
            int64_t vv = v > INT64_MAX ? INT64_MAX
                       : v < INT64_MIN ? INT64_MIN : (int64_t)v;
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, esize, i,
                     (uint64_t)sat_s(c, vv, esize) & mask_w(esize));
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    if (scalar) return false;
    if (opcode == 18 || opcode == 19) { /* SDOT/UDOT/USDOT */
        if (size != 2 || (opcode == 19 && u)) return false;
        unsigned lanes = q ? 4 : 2;
        for (unsigned i = 0; i < lanes; i++) {
            int64_t acc = (int32_t)get_lane(&tmp, rd, 32, i);
            for (unsigned k = 0; k < 4; k++) {
                uint64_t xb = get_lane(&tmp, rn, 8, 4 * i + k);
                uint64_t yb = get_lane(&tmp, rm, 8, 4 * i + k);
                int64_t x = opcode == 18 && !u ? (int8_t)xb : (int64_t)xb;
                int64_t y = (opcode == 18 && !u) || opcode == 19
                            ? (int8_t)yb : (int64_t)yb;
                acc += x * y;
            }
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, 32, i, (uint64_t)(uint32_t)acc);
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    if (opcode == 20 || opcode == 21) { /* SMMLA/UMMLA/USMMLA */
        if (size != 2 || !q || (opcode == 21 && u)) return false;
        for (unsigned i = 0; i < 2; i++)
            for (unsigned j = 0; j < 2; j++) {
                int64_t acc = (int32_t)get_lane(&tmp, rd, 32, 2 * i + j);
                for (unsigned k = 0; k < 8; k++) {
                    uint64_t xb = get_lane(&tmp, rn, 8, 8 * i + k);
                    uint64_t yb = get_lane(&tmp, rm, 8, 8 * j + k);
                    int64_t x = opcode == 20 && !u ? (int8_t)xb : (int64_t)xb;
                    int64_t y = opcode == 20 && u ? (int64_t)yb : (int8_t)yb;
                    acc += x * y;
                }
                interp_ctx o = *c; o.st.v[rd] = res;
                set_lane(&o, rd, 32, 2 * i + j, (uint64_t)(uint32_t)acc);
                res = o.st.v[rd];
            }
        c->st.v[rd] = res;
        return true;
    }
    if (opcode >= 24 && opcode <= 27 && u && (size == 1 || size == 2)) {
        /* FCMLA */
        unsigned esize = size == 1 ? 16 : 32;
        unsigned pairs = (q ? 128 : 64) / (2 * esize);
        unsigned rot = opcode - 24;
        int prev = fp_begin(c);
        for (unsigned i = 0; i < pairs; i++) {
            double a = get_flane(c, rn, esize, 2 * i);
            double b = get_flane(c, rn, esize, 2 * i + 1);
            double cc = get_flane(c, rm, esize, 2 * i);
            double dd = get_flane(c, rm, esize, 2 * i + 1);
            double accr = get_flane(c, rd, esize, 2 * i);
            double acci = get_flane(c, rd, esize, 2 * i + 1);
            /* FCMLA is a partial complex product: rot selects
             * which Vn lane (re for 0/180, im for 90/270) multiplies
             * the Vm pair. Verified against qemu (2026-12-22). */
            double re, im;
            switch (rot) {
            case 0:  re = fma(a, cc, accr);  im = fma(a, dd, acci); break;
            case 1:  re = fma(-b, dd, accr); im = fma(b, cc, acci); break;
            case 2:  re = fma(-a, cc, accr); im = fma(-a, dd, acci); break;
            default: re = fma(b, dd, accr);  im = fma(-b, cc, acci); break;
            }
            set_flane(c, &res, esize, 2 * i, re);
            set_flane(c, &res, esize, 2 * i + 1, im);
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    if ((opcode == 28 || opcode == 30) && u && (size == 1 || size == 2)) {
        /* FCADD rot 90 (28) / 270 (30) */
        unsigned esize = size == 1 ? 16 : 32;
        unsigned pairs = (q ? 128 : 64) / (2 * esize);
        int prev = fp_begin(c);
        for (unsigned i = 0; i < pairs; i++) {
            double a = get_flane(c, rn, esize, 2 * i);
            double b = get_flane(c, rn, esize, 2 * i + 1);
            double cc = get_flane(c, rm, esize, 2 * i);
            double dd = get_flane(c, rm, esize, 2 * i + 1);
            double re = opcode == 28 ? a - dd : a + dd;
            double im = opcode == 28 ? b + cc : b - cc;
            set_flane(c, &res, esize, 2 * i, re);
            set_flane(c, &res, esize, 2 * i + 1, im);
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    if (opcode == 31 && u && size == 1) { /* BFDOT */
        unsigned lanes = q ? 4 : 2;
        int prev = fp_begin(c);
        for (unsigned i = 0; i < lanes; i++) {
            double a = get_flane_bfacc(c, rd, i);
            double x0 = bf16_to_float((uint16_t)get_lane(&tmp, rn, 16, 2 * i));
            double x1 = bf16_to_float((uint16_t)get_lane(&tmp, rn, 16, 2 * i + 1));
            double y0 = bf16_to_float((uint16_t)get_lane(&tmp, rm, 16, 2 * i));
            double y1 = bf16_to_float((uint16_t)get_lane(&tmp, rm, 16, 2 * i + 1));
            double r = fma(x0, y0, fma(x1, y1, a));
            set_flane_bf(c, &res, i, r);
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    if (opcode == 31 && u && size == 3) { /* BFMLALB (Q=0) / BFMLALT (Q=1) */
        /* Dest 4S always; lane i accumulates the even (B) or odd
         * (T) BF16 element pair Vn[2i+Q] * Vm[2i+Q]. Single
         * rounding via fmaf (BF16 widening is exact). Verified
         * against qemu -cpu max (2026-12-23). */
        int prev = fp_begin(c);
        for (unsigned i = 0; i < 4; i++) {
            float acc = (float)get_flane(c, rd, 32, i);
            float x = bf16_to_float_fmla(c,
                (uint16_t)get_lane(&tmp, rn, 16, 2 * i + q));
            float y = bf16_to_float_fmla(c,
                (uint16_t)get_lane(&tmp, rm, 16, 2 * i + q));
            set_flane(c, &res, 32, i, fmaf(x, y, acc));
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    if (opcode == 29 && u && size == 1 && q) { /* BFMMLA */
        int prev = fp_begin(c);
        for (unsigned i = 0; i < 2; i++)
            for (unsigned j = 0; j < 2; j++) {
                double acc = get_flane_bfacc(c, rd, 2 * i + j);
                for (unsigned k = 0; k < 4; k++) {
                    double x = bf16_to_float(
                        (uint16_t)get_lane(&tmp, rn, 16, 4 * i + k));
                    double y = bf16_to_float(
                        (uint16_t)get_lane(&tmp, rm, 16, 4 * j + k));
                    acc = fma(x, y, acc);
                }
                set_flane_bf(c, &res, 2 * i + j, acc);
            }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    return false;
}

/* FP16 two-register misc (bits21:17=11100, size odd). */
static bool simd_two_misc_fp16(interp_ctx *c, uint32_t insn, bool scalar)
{
    unsigned q = (insn >> 30) & 1, u = (insn >> 29) & 1;
    unsigned size = (insn >> 22) & 3;
    unsigned opcode = (insn >> 12) & 0x1F;
    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
    if (!(size & 1)) return false;
    unsigned lanes = scalar ? 1 : (q ? 8 : 4);
    interp_ctx tmp = *c;
    __uint128_t res = 0;
    int prev = fp_begin(c);
    for (unsigned i = 0; i < lanes; i++) {
        double v = get_flane(c, rn, 16, i);
        double r = 0;
        bool cmp = false, is_int = false, bitop = false;
        uint64_t ri = 0;
        switch (opcode) {
        case 12: cmp = true; r = u ? (v >= 0.0) : (v > 0.0); break;
        case 13: cmp = true; r = u ? (v <= 0.0) : (v == 0.0); break;
        case 14: if (u) { fp_end(c, prev); return false; }
                 cmp = true; r = (v < 0.0); break;
        case 15: bitop = true; break; /* FABS/FNEG: sign-bit op, no flush */
        case 24: case 25: {
            unsigned key = (u << 2) | ((size >> 1) << 1) | (opcode & 1);
            switch (key) {
            case 0: r = frint_mode(v, 0); break;
            case 2: r = frint_mode(v, 1); break;
            case 1: r = frint_mode(v, 2); break;
            case 3: r = frint_mode(v, 3); break;
            case 4: r = frint_mode(v, 4); break;
            case 5: case 7: r = frint_mode(v, (c->st.fpcr >> 22) & 3); break;
            default: fp_end(c, prev); return false;
            }
            if (key != 7 && !isinf(v) && !isnan(v) && r != v)
                c->st.fpsr |= 1ull << 4;
            break;
        }
        case 26: case 27: case 28: {
            unsigned kind;
            if (opcode == 28) {
                if (size != 1) { fp_end(c, prev); return false; }
                kind = 4; /* ties away */
            } else {
                kind = opcode == 26 ? ((size & 2) ? 1 : 0)
                                    : ((size & 2) ? 3 : 2);
            }
            ri = fp_to_int(c, v, kind, false, u, 0);
            /* 16-bit saturation (fp_to_int saturates at 32) */
            if (u) { if (ri > 0xFFFF) ri = 0xFFFF; }
            else if ((int32_t)ri > 32767) ri = 32767;
            else if ((int32_t)ri < -32768) ri = 0x8000;
            is_int = true;
            break;
        }
        case 29:
            if (size == 1) { /* SCVTF/UCVTF H */
                uint64_t x = get_lane(&tmp, rn, 16, i);
                r = int_to_fp_t(x, false, u, 0, 3);
            } else { /* FRECPE/FRSQRTE estimate (exact, documented) */
                r = u ? 1.0 / sqrt(v) : 1.0 / v;
            }
            break;
        case 31:
            if (!u || size != 3) { fp_end(c, prev); return false; }
            r = sqrt(v);
            break;
        default: fp_end(c, prev); return false;
        }
        if (cmp) set_lane_val(&res, 16, i, r != 0.0 ? 0xFFFF : 0);
        else if (is_int) set_lane_val(&res, 16, i, ri & 0xFFFF);
        else if (bitop) {
            uint64_t b = get_lane(c, rn, 16, i);
            set_lane_val(&res, 16, i, u ? b ^ 0x8000u : b & 0x7FFFu);
        } else set_flane(c, &res, 16, i, r);
    }
    fp_end(c, prev);
    c->st.v[rd] = res;
    return true;
}

/* Two-register misc (vector or scalar). */

static bool simd_two_misc(interp_ctx *c, uint32_t insn, bool scalar)
{
    unsigned q = (insn >> 30) & 1, u = (insn >> 29) & 1;
    unsigned size = (insn >> 22) & 3;
    unsigned opcode = (insn >> 12) & 0x1F;
    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
    __uint128_t a = c->st.v[rn], d = c->st.v[rd];
    __uint128_t res = 0;
    interp_ctx tmp = *c; tmp.st.v[rn] = a; tmp.st.v[rd] = d;

    /* Narrowing / widening-pair / convert-long forms first (Q = upper). */
    if (opcode == 0x12 || opcode == 0x13 || opcode == 0x14 ||
        opcode == 0x16 || opcode == 0x17) {
        /* XTN/SQXTUN (0x12), SHLL (0x13,U=1), SQXTN/UQXTN (0x14),
         * FCVTN (0x16), FCVTL (0x17) — but 0x17 with size bit23 set is
         * FCVTZS/ZU and 0x16/0x17 FP forms have size==01. */
        bool fp_conv = (opcode >= 0x16 && size == 1);
        if (opcode >= 0x16 && size != 1) {
            /* Phase 3: FCVTN S->H (0x16 size0), FCVTL H->S
             * (0x17 size0), BFCVTN S->BF16 (0x16 size2). U=0. */
            if (u || scalar) return false;
            int prev = fp_begin(c);
            if (opcode == 0x17 && size == 0) { /* FCVTL H->S: half
                * input exempt from FZ16 flush (conversion) */
                for (unsigned i = 0; i < 4; i++) {
                    double v = get_flane_raw(c, rn, 16, i + (q ? 4 : 0));
                    set_flane(c, &res, 32, i, v);
                }
            } else if (opcode == 0x16 && (size == 0 || size == 2)) {
                res = q ? d : 0;
                for (unsigned i = 0; i < 4; i++) {
                    double v = get_flane(c, rn, 32, i);
                    if (size == 0) /* FCVTN S->H: FZ16 output exempt */
                        set_flane_conv(c, &res, 16, i + (q ? 4 : 0), v);
                    else
                        set_lane_val(&res, 16, i + (q ? 4 : 0),
                                     float_to_bf16((float)v));
                }
            } else { fp_end(c, prev); return false; }
            fp_end(c, prev);
            c->st.v[rd] = res;
            return true;
        }
        if (fp_conv) {
            int prev = fp_begin(c);
            if (opcode == 0x16) { /* FCVTN (U=0) / FCVTXN (U=1): D -> S */
                res = q ? d : 0;
                for (unsigned i = 0; i < 2; i++) {
                    double v = get_flane(c, rn, 64, i);
                    if (!u) {
                        set_flane(c, &res, 32, i + (q ? 2 : 0), v);
                    } else {
                        /* Round-to-odd: exact float if representable,
                         * else the truncated float with LSB set. */
                        float f = (float)v;
                        uint32_t bits;
                        if (isnan(v)) {
                            bits = 0x7FC00000u;
                        } else if (isinf(v)) {
                            bits = (signbit(v) ? 0xFF800000u : 0x7F800000u);
                        } else if ((double)f == v) {
                            memcpy(&bits, &f, 4);
                        } else if (isinf(f)) {
                            bits = (signbit(v) ? 0xFF7FFFFFu : 0x7F7FFFFFu);
                        } else {
                            memcpy(&bits, &f, 4);
                            if (fabs((double)f) > fabs(v)) bits -= 1;
                            bits |= 1u;
                        }
                        if ((c->st.fpcr & FPCR_DN) && isnan(v))
                            bits = 0x7FC00000u;
                        if ((c->st.fpcr & FPCR_FZ) && v != 0.0 &&
                            (bits & 0x7F800000u) == 0) {
                            /* flushed denormal/zero output: UFC only */
                            bits &= 0x80000000u;
                            c->st.fpsr |= FPSR_UFC;
                            feclearexcept(FE_UNDERFLOW | FE_INEXACT);
                        } else if (!isinf(v) && !isnan(v) &&
                                   (double)f != v) {
                            c->st.fpsr |= FPSR_IXC;
                        }
                        set_lane_val(&res, 32, i + (q ? 2 : 0), bits);
                    }
                }
            } else { /* FCVTL: S lanes -> D lanes */
                if (u) { fp_end(c, prev); return false; }
                for (unsigned i = 0; i < 2; i++) {
                    double v = get_flane(c, rn, 32, i + (q ? 2 : 0));
                    set_flane(c, &res, 64, i, v);
                }
            }
            fp_end(c, prev);
            c->st.v[rd] = res;
            return true;
        }
        if (scalar) return false;
        unsigned esize = 8u << size;      /* narrow dest esize */
        unsigned desize = esize * 2;      /* source esize */
        if (desize > 64) return false;
        unsigned lanes = 64 / esize;
        res = q ? d : 0;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t x = get_lane(&tmp, rn, desize, i);
            int64_t sx = sext_i(x, desize);
            uint64_t r;
            if (opcode == 0x13) { /* SHLL: widen + shift left by esize */
                if (!u) return false;
                r = x << esize;
                interp_ctx o = *c; o.st.v[rd] = res;
                /* source lanes are the narrow half selected by Q */
                uint64_t narrow = get_lane(&tmp, rn, esize, i + (q ? lanes : 0));
                set_lane(&o, rd, desize, i, narrow << esize);
                res = o.st.v[rd];
                continue;
            } else if (opcode == 0x12 && !u) r = x;                    /* XTN */
            else if (opcode == 0x12 && u) r = sat_u(c, sx, esize);        /* SQXTUN */
            else if (opcode == 0x14 && !u) r = (uint64_t)sat_s(c, sx, esize); /* SQXTN */
            else if (opcode == 0x14 && u) { /* UQXTN */
                if (x > mask_w(esize)) { c->st.fpsr |= 1ull << 27; r = mask_w(esize); }
                else r = x;
            }
            else return false;
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, esize, i + (q ? lanes : 0), r & mask_w(esize));
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    if (opcode == 0x1A || opcode == 0x1B ||
        (opcode == 0x1C && !(size & 2))) {
        /* FCVT FP->int vector+scalar: opcode 26 = N (size[1]=0) /
         * P (1), opcode 27 = M (0) / Z (1), opcode 28 = A
         * (ties-away, size[1]=0 only; size[1]=1 is URECPE space);
         * size[0] = precision, U = unsigned.
         * Encodings: fcvtns v.4s 0x4e21a801, fcvtps v.2d 0x4ee1a801,
         * fcvtms v.4s 0x4e21b801, fcvtzs v.2d 0x4ee1b801,
         * fcvtzs d0,d1 0x5ee1b820, fcvtas s0,s1 0x5e21c820. */
        unsigned esize = (size & 1) ? 64 : 32;
        unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
        unsigned kind = opcode == 0x1C ? 4
                      : opcode == 0x1A ? ((size & 2) ? 1 : 0)
                                       : ((size & 2) ? 3 : 2);
        for (unsigned i = 0; i < lanes; i++) {
            double v = get_flane(c, rn, esize, i);
            uint64_t r = fp_to_int(c, v, kind, esize == 64, u, 0);
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, esize, i, r);
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    if (opcode == 0x1D && !(size & 2)) { /* SCVTF/UCVTF vector */
        unsigned esize = (size & 1) ? 64 : 32;
        unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
        int prev = fp_begin(c);
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t x = get_lane(&tmp, rn, esize, i);
            double v = int_to_fp_t(x, esize == 64, u, 0, esize == 64 ? 1 : 0);
            set_flane(c, &res, esize, i, v);
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    if (opcode >= 0x18 && opcode <= 0x19) { /* FRINT vector */
        unsigned esize = (size & 1) ? 64 : 32;
        unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
        unsigned key = (u << 2) | ((size >> 1) << 1) | (opcode & 1);
        if (key == 6) return false;
        int prev = fp_begin(c);
        for (unsigned i = 0; i < lanes; i++) {
            double v = get_flane(c, rn, esize, i);
            double r;
            switch (key) {
            case 0: r = frint_mode(v, 0); break;                        /* N */
            case 2: r = frint_mode(v, 1); break;                        /* P */
            case 1: r = frint_mode(v, 2); break;                        /* M */
            case 3: r = frint_mode(v, 3); break;                        /* Z */
            case 4: r = frint_mode(v, 4); break;                        /* A */
            case 5: r = frint_mode(v, (c->st.fpcr >> 22) & 3); break;   /* X */
            case 7: r = frint_mode(v, (c->st.fpcr >> 22) & 3); break;   /* I */
            default: fp_end(c, prev); return false;
            }
            if (key != 7 && !isinf(v) && !isnan(v) && r != v)
                c->st.fpsr |= 1ull << 4; /* IXC: all but FRINTI */
            set_flane(c, &res, esize, i, r);
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    if ((opcode == 0x0F || opcode == 0x1F) && (size & 2)) {
        /* FABS/FNEG (0x0F), FSQRT (0x1F,U=1); estimates handled below. */
        unsigned esize = (size & 1) ? 64 : 32;
        unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
        int prev = fp_begin(c);
        for (unsigned i = 0; i < lanes; i++) {
            if (opcode == 0x0F) { /* FABS/FNEG: sign-bit op, no flush */
                uint64_t b = get_lane(c, rn, esize, i);
                uint64_t sign = 1ull << (esize - 1);
                set_lane_val(&res, esize, i, u ? b ^ sign : b & ~sign);
            } else {
                if (!u) { fp_end(c, prev); return false; }
                set_flane(c, &res, esize, i,
                          sqrt(get_flane(c, rn, esize, i)));
            }
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    if ((opcode == 0x1C || opcode == 0x1D) && (size & 2)) {
        /* URECPE/URSQRTE (0x1C), FRECPE/FRSQRTE (0x1D): estimates.
         * Implemented as the exact reciprocal/rsqrt rounded — NOT the
         * ARM estimate table. Documented oracle divergence: guest code
         * using estimates + Newton steps still converges to correct
         * results, but bit-exact estimate values differ from hardware.
         * DBT (same-ISA) will produce hardware estimates; differential
         * tests must not compare estimate lanes bit-exactly. */
        unsigned esize = (size & 1) ? 64 : 32;
        unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
        int prev = fp_begin(c);
        for (unsigned i = 0; i < lanes; i++) {
            double r;
            if (opcode == 0x1D) {
                double v = get_flane(c, rn, esize, i);
                r = u ? 1.0 / sqrt(v) : 1.0 / v;
                set_flane(c, &res, esize, i, r);
            } else {
                uint64_t x = get_lane(&tmp, rn, 32, i);
                double v = x;
                r = u ? 1.0 / sqrt(v) : 1.0 / v;
                uint64_t bits;
                float f = (float)r; uint32_t fb; memcpy(&fb, &f, 4);
                bits = fb;
                interp_ctx o = *c; o.st.v[rd] = res;
                set_lane(&o, rd, 32, i, bits);
                res = o.st.v[rd];
            }
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    if (opcode >= 0x0C && opcode <= 0x0E && (size & 2)) {
        /* FP compare with zero */
        if (opcode == 0x0E && u) return false;
        unsigned esize = (size & 1) ? 64 : 32;
        unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
        for (unsigned i = 0; i < lanes; i++) {
            double v = get_flane(c, rn, esize, i);
            bool cond;
            if (opcode == 0x0C) cond = u ? v >= 0 : v > 0;
            else if (opcode == 0x0D) cond = u ? v <= 0 : v == 0;
            else cond = v < 0;
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, esize, i, cond ? mask_w(esize) : 0);
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }

    /* Integer two-reg misc */
    unsigned esize = 8u << size;
    if (opcode == 0x02 || opcode == 0x06) { /* SADDLP/UADDLP, SADALP/UADALP */
        if (scalar || esize == 64) return false;
        unsigned desize = esize * 2;
        unsigned lanes = (q ? 128 : 64) / desize;
        res = opcode == 0x06 ? d : 0;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t x = get_lane(&tmp, rn, esize, 2 * i);
            uint64_t y = get_lane(&tmp, rn, esize, 2 * i + 1);
            uint64_t sum = u ? x + y
                             : (uint64_t)(sext_i(x, esize) + sext_i(y, esize));
            interp_ctx o = *c; o.st.v[rd] = res;
            uint64_t cur = opcode == 0x06 ? get_lane(&o, rd, desize, i) : 0;
            set_lane(&o, rd, desize, i, (cur + sum) & mask_w(desize));
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    if (opcode == 0x05 && u && size == 1) { /* RBIT: byte lanes */
        unsigned lanes = (q ? 128 : 64) / 8;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t x = get_lane(&tmp, rn, 8, i), r = 0;
            for (unsigned b = 0; b < 8; b++)
                if ((x >> b) & 1) r |= 1ull << (7 - b);
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, 8, i, r);
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
    for (unsigned i = 0; i < lanes; i++) {
        uint64_t x = get_lane(&tmp, rn, esize, i);
        int64_t sx = sext_i(x, esize);
        uint64_t acc = get_lane(&tmp, rd, esize, i);
        uint64_t r;
        switch (opcode) {
        case 0x00: { /* REV64 (U=0) / REV32 (U=1): reverse elements in group */
            unsigned group = u ? 32 : 64;
            if (esize >= group) return false;
            unsigned per = group / esize;
            unsigned idx_in_group = i % per;
            unsigned src_lane = (i - idx_in_group) + (per - 1 - idx_in_group);
            r = get_lane(&tmp, rn, esize, src_lane);
            break;
        }
        case 0x01: { /* REV16 */
            if (esize >= 16) return false;
            unsigned per = 16 / esize;
            unsigned idx_in_group = i % per;
            unsigned src_lane = (i - idx_in_group) + (per - 1 - idx_in_group);
            r = get_lane(&tmp, rn, esize, src_lane);
            break;
        }
        case 0x03: /* SUQADD (U=0) / USQADD (U=1) */
            if (!u) r = (uint64_t)sat_s(c, sext_i(acc, esize) + (int64_t)x, esize);
            else r = sat_u(c, (int64_t)acc + sx, esize);
            break;
        case 0x04: /* CLS (U=0) / CLZ (U=1) */
            if (u) r = x ? __builtin_clzll(x) - (64 - esize) : esize;
            else {
                if (x == 0 || x == mask_w(esize)) r = esize - 1;
                else {
                    uint64_t v = sx < 0 ? ~x : x;
                    r = __builtin_clzll(v & mask_w(esize)) - (64 - esize) - 1;
                }
            }
            break;
        case 0x05:
            if (!u && size == 0) r = __builtin_popcount((unsigned)x);      /* CNT */
            else if (u && size == 0) r = ~x;                               /* NOT */
            else if (u && size == 1) {                                     /* RBIT */
                r = 0;
                for (unsigned b = 0; b < 8; b++) if ((x >> b) & 1) r |= 1ull << (7 - b);
            } else return false;
            break;
        case 0x07: /* SQABS/SQNEG */
            r = u ? (uint64_t)sat_s(c, -sx, esize)
                  : (uint64_t)sat_s(c, sx < 0 ? -sx : sx, esize);
            break;
        case 0x08: r = (u ? sx >= 0 : sx > 0) ? mask_w(esize) : 0; break;
        case 0x09: r = (u ? sx <= 0 : sx == 0) ? mask_w(esize) : 0; break;
        case 0x0A: if (u) return false; r = sx < 0 ? mask_w(esize) : 0; break;
        case 0x0B: r = u ? (uint64_t)(-sx) : (uint64_t)(sx < 0 ? -sx : sx); break; /* ABS/NEG */
        default: return false;
        }
        interp_ctx o = *c; o.st.v[rd] = res;
        set_lane(&o, rd, esize, i, r & mask_w(esize));
        res = o.st.v[rd];
    }
    c->st.v[rd] = res;
    return true;
}

/* Across-lanes (vector) / pairwise scalar ADD P. */
static bool simd_across(interp_ctx *c, uint32_t insn, bool scalar)
{
    unsigned q = (insn >> 30) & 1, u = (insn >> 29) & 1;
    unsigned size = (insn >> 22) & 3;
    unsigned opcode = (insn >> 12) & 0x1F;
    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
    interp_ctx tmp = *c;
    if (scalar) { /* pairwise over 2 lanes: ADDP d, FADDP/FMAXP/FMINP s/d.
                   * size[0] = precision (0=S, 1=D), size[1] = min for
                   * opcode 0x0F. Encodings verified by assembler probe:
                   * faddp s 0x7e30d802, faddp d 0x7e70d802,
                   * fmaxp s 0x7e30f802, fminp d 0x7ef0f802. */
        if (opcode == 0x1B && !u && size == 3) { /* ADDP d */
            uint64_t r = get_lane(&tmp, rn, 64, 0) + get_lane(&tmp, rn, 64, 1);
            set_vlo(c, rd, r);
            return true;
        }
        if ((opcode == 0x0D && u && size <= 1) ||
            (opcode == 0x0F && u)) { /* FADDP S/D; FMAXP/FMINP */
            unsigned esize = (size & 1) ? 64 : 32;
            int prev = fp_begin(c);
            double a = get_flane(c, rn, esize, 0);
            double b = get_flane(c, rn, esize, 1);
            double r = opcode == 0x0D ? a + b
                     : (size & 2) ? fp_min_prop(a, b) : fp_max_prop(a, b);
            if (esize == 64) set_f64(c, rd, r);
            else set_f32(c, rd, (float)r);
            fp_end(c, prev);
            return true;
        }
        if (!u && (opcode == 0x0D || opcode == 0x0F || opcode == 0x0C) &&
            (size == 0 || size == 2)) { /* FP16 scalar pair */
            if (opcode == 0x0D && size != 0) return false;
            int prev = fp_begin(c);
            double a = get_flane(c, rn, 16, 0);
            double b = get_flane(c, rn, 16, 1);
            double r = opcode == 0x0D ? a + b
                     : opcode == 0x0F
                       ? ((size & 2) ? fp_min_prop(a, b) : fp_max_prop(a, b))
                       : ((size & 2) ? fp_min(a, b) : fp_max(a, b));
            set_fp(c, rd, 3, r);
            fp_end(c, prev);
            return true;
        }
        return false;
    }
    if (opcode == 0x0F || opcode == 0x0C || opcode == 0x0D) {
        /* FMAXV/FMINV (0x0F, size bit23), FMAXNMV/FMINNMV (0x0C).
         * U=1: 4S lanes; U=0: 8H lanes (Phase 3). Q=1 only. */
        if (opcode == 0x0D) return false;
        if (!q) return false;
        if (size != 0 && size != 2) return false;
        unsigned esize = u ? 32 : 16;
        unsigned lanes = 128 / esize;
        int prev = fp_begin(c);
        double r = get_flane(c, rn, esize, 0);
        for (unsigned i = 1; i < lanes; i++) {
            double v = get_flane(c, rn, esize, i);
            r = opcode == 0x0F
                ? ((size & 2) ? fp_min_prop(r, v) : fp_max_prop(r, v))
                : ((size & 2) ? fp_min(r, v) : fp_max(r, v));
        }
        if (u) set_f32(c, rd, (float)r);
        else set_fp(c, rd, 3, r);
        fp_end(c, prev);
        return true;
    }
    unsigned esize = 8u << size;
    if (size == 2 && !q) return false; /* no 2S across arrangement */
    unsigned lanes = (q ? 128 : 64) / esize;
    uint64_t r;
    switch (opcode) {
    case 0x03: { /* SADDLV/UADDLV: widening sum into 2x element */
        if (esize == 64) return false;
        int64_t sr = 0;
        uint64_t ur = 0;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t v = get_lane(&tmp, rn, esize, i);
            sr += sext_i(v, esize);
            ur += v;
        }
        set_vlo(c, rd, (u ? ur : (uint64_t)sr) & mask_w(esize * 2));
        return true;
    }
    case 0x1B: /* ADDV */
        if (u || esize == 64) return false;
        r = 0;
        for (unsigned i = 0; i < lanes; i++) r += get_lane(&tmp, rn, esize, i);
        break;
    case 0x0A: case 0x1A: { /* SMAXV/UMAXV (0x0A), SMINV/UMINV (0x1A) */
        if (esize == 64) return false;
        r = get_lane(&tmp, rn, esize, 0);
        for (unsigned i = 1; i < lanes; i++) {
            uint64_t v = get_lane(&tmp, rn, esize, i);
            bool better = opcode == 0x0A
                ? (u ? v > r : sext_i(v, esize) > sext_i(r, esize))
                : (u ? v < r : sext_i(v, esize) < sext_i(r, esize));
            if (better) r = v;
        }
        break;
    }
    default: return false;
    }
    set_vlo(c, rd, r & mask_w(esize));
    return true;
}

/* Shift by immediate (vector or scalar). */
static bool simd_shift_imm(interp_ctx *c, uint32_t insn, bool scalar)
{
    unsigned q = (insn >> 30) & 1, u = (insn >> 29) & 1;
    unsigned immh = (insn >> 19) & 0xF, immb = (insn >> 16) & 7;
    unsigned opcode = (insn >> 11) & 0x1F;
    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
    if (immh == 0) return false;
    unsigned esize = 8u << (31 - __builtin_clz(immh)); /* highest set bit */
    unsigned imm = (immh << 3) | immb;
    interp_ctx tmp = *c;
    __uint128_t res = 0;

    /* Narrowing shifts: opcode 0x10-0x13 (SHRN/RSHRN/SQSHRN/UQSHRN...) */
    if (opcode >= 0x10 && opcode <= 0x13) {
        if (scalar) return false;
        unsigned desize = esize;         /* source esize */
        unsigned nesize = esize / 2;     /* dest esize */
        if (nesize < 8) return false;
        /* immh:immb = desize - shift (e.g. sqshrn #3 from 16-bit:
         * imm=13). esize here is the source element size. */
        unsigned sh = desize - imm;
        if (sh == 0 || sh > nesize) return false;
        unsigned lanes = 64 / nesize;
        res = q ? c->st.v[rd] : 0;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t x = get_lane(&tmp, rn, desize, i);
            int64_t sx = sext_i(x, desize);
            uint64_t r;
            bool rounding = opcode & 1;
            uint64_t shifted;
            if (opcode == 0x12 || opcode == 0x13) { /* SQSHRN/UQSHRN (U) */
                if (!u) {
                    int64_t v = rounding ? (sx + (1ll << (sh - 1))) >> sh : sx >> sh;
                    r = (uint64_t)sat_s(c, v, nesize);
                } else {
                    uint64_t v = rounding ? (x + (1ull << (sh - 1))) >> sh : x >> sh;
                    if (v > mask_w(nesize)) { c->st.fpsr |= 1ull << 27; r = mask_w(nesize); }
                    else r = v;
                }
            } else if (!u) { /* SHRN/RSHRN */
                shifted = rounding ? (x + (1ull << (sh - 1))) >> sh : x >> sh;
                r = shifted;
            } else { /* SQSHRUN/SQRSHRUN: signed -> unsigned saturate */
                int64_t v = rounding ? (sx + (1ll << (sh - 1))) >> sh : sx >> sh;
                r = sat_u(c, v, nesize);
            }
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, nesize, i + (q ? lanes : 0), r & mask_w(nesize));
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    /* Long shifts: SSHLL/USHLL (opcode 0x14, sxtl/uxtl aliases) and
     * SHLL (opcode 0x07, U=1, shift == source esize). Source lanes
     * esize, dest lanes 2*esize; Q selects the upper source half.
     * Found via Linux userland SIGILL: sxtl v0.2d,v0.2s. */
    if (opcode == 0x14 || opcode == 0x07) {
        if (scalar || esize >= 64) return false;
        if (opcode == 0x07 && !u) return false;
        unsigned sh = opcode == 0x07 ? esize : imm - esize;
        if (sh > esize) return false;
        unsigned desize = esize * 2;
        unsigned lanes = 64 / desize;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t x = get_lane(&tmp, rn, esize, i + (q ? lanes : 0));
            uint64_t r = u ? (x << sh)
                           : (uint64_t)(sext_i(x, esize) << sh);
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, desize, i, r & mask_w(desize));
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    /* FP fixed-point convert: opcode 0x1C (SCVTF/UCVTF), 0x1F (FCVTZS/ZU)
     * with esize 16/32/64 from immh. */
    if (opcode == 0x1C || opcode == 0x1F) {
        if (esize < 16) return false;
        unsigned fbits = 2 * esize - imm;
        if (fbits == 0 || fbits > esize) return false;
        unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
        int prev = fp_begin(c);
        for (unsigned i = 0; i < lanes; i++) {
            if (opcode == 0x1C) {
                uint64_t x = get_lane(&tmp, rn, esize, i);
                double v = int_to_fp_t(x, esize == 64, u, fbits,
                                       esize == 64 ? 1 : esize == 16 ? 3 : 0);
                set_flane(c, &res, esize, i, v);
            } else {
                double v = get_flane(c, rn, esize, i);
                uint64_t r = fp_to_int(c, v, 3, esize == 64, u, fbits);
                if (esize == 16) { /* 16-bit saturation */
                    if (u) { if (r > 0xFFFF) r = 0xFFFF; }
                    else if ((int32_t)r > 32767) r = 32767;
                    else if ((int32_t)r < -32768) r = 0x8000;
                }
                set_lane_val(&res, esize, i, r);
            }
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    /* Regular shifts: imm = esize + shift (left) or 2*esize - shift (right) */
    unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
    for (unsigned i = 0; i < lanes; i++) {
        uint64_t x = get_lane(&tmp, rn, esize, i);
        int64_t sx = sext_i(x, esize);
        uint64_t acc = get_lane(&tmp, rd, esize, i);
        uint64_t r;
        switch (opcode) {
        case 0x00: { /* SSHR/USHR */
            unsigned sh = 2 * esize - imm;
            if (sh == 0 || sh > esize) return false;
            r = u ? (sh == esize ? 0 : x >> sh)
                  : (uint64_t)(sx >> (sh == 64 ? 63 : sh));
            if (!u && sh == esize) r = sx < 0 ? mask_w(esize) : 0;
            break;
        }
        case 0x04: { /* SRSHR/URSHR */
            unsigned sh = 2 * esize - imm;
            if (sh == 0 || sh > esize) return false;
            if (u) r = sh == esize ? (x >> (esize - 1)) & 1 : (x + (1ull << (sh - 1))) >> sh;
            else r = (uint64_t)((sx + (1ll << (sh - 1))) >> sh);
            break;
        }
        case 0x02: { /* SSRA/USRA */
            unsigned sh = 2 * esize - imm;
            if (sh == 0 || sh > esize) return false;
            uint64_t v = u ? (sh == esize ? 0 : x >> sh)
                           : (uint64_t)(sx >> (sh == 64 ? 63 : sh));
            if (!u && sh == esize) v = sx < 0 ? mask_w(esize) : 0;
            r = acc + v;
            break;
        }
        case 0x06: { /* SRSRA/URSRA */
            unsigned sh = 2 * esize - imm;
            if (sh == 0 || sh > esize) return false;
            uint64_t v = u ? (x + (1ull << (sh - 1))) >> sh
                           : (uint64_t)((sx + (1ll << (sh - 1))) >> sh);
            r = acc + v;
            break;
        }
        case 0x08: { /* SRI (U=1) */
            if (!u) return false;
            unsigned sh = 2 * esize - imm;
            if (sh == 0 || sh > esize) return false;
            uint64_t m = sh == esize ? mask_w(esize) : mask_w(esize - sh);
            r = (acc & ~m) | ((x >> sh) & m);
            break;
        }
        case 0x0A: { /* SHL (U=0) / SLI (U=1) */
            unsigned sh = imm - esize;
            if (sh >= esize) return false;
            if (!u) r = x << sh;
            else {
                uint64_t m = mask_w(esize) << sh;
                r = (acc & ~m) | ((x << sh) & m);
            }
            break;
        }
        case 0x0E: { /* SQSHL/UQSHL imm */
            unsigned sh = imm - esize;
            if (sh >= esize) return false;
            if (u) {
                __uint128_t v = (__uint128_t)x << sh;
                if (v > mask_w(esize)) { c->st.fpsr |= 1ull << 27; r = mask_w(esize); }
                else r = (uint64_t)v;
            } else {
                __int128 v = (__int128)sx << sh;
                r = (uint64_t)sat_s(c, v > INT64_MAX ? INT64_MAX : v < INT64_MIN ? INT64_MIN : (int64_t)v, esize);
            }
            break;
        }
        case 0x0C: { /* SQSHLU (U=1): signed -> unsigned saturate */
            if (!u) return false;
            unsigned sh = imm - esize;
            if (sh >= esize) return false;
            __int128 v = (__int128)sx << sh;
            if (v < 0) { c->st.fpsr |= 1ull << 27; r = 0; }
            else if (v > mask_w(esize)) { c->st.fpsr |= 1ull << 27; r = mask_w(esize); }
            else r = (uint64_t)v;
            break;
        }
        default: return false;
        }
        interp_ctx o = *c; o.st.v[rd] = res;
        set_lane(&o, rd, esize, i, r & mask_w(esize));
        res = o.st.v[rd];
    }
    c->st.v[rd] = res;
    return true;
}

/* Modified immediate. */
static bool simd_mod_imm(interp_ctx *c, uint32_t insn)
{
    unsigned q = (insn >> 30) & 1, op = (insn >> 29) & 1;
    unsigned abc = (insn >> 16) & 7, cmode = (insn >> 12) & 0xF;
    unsigned defgh = (insn >> 5) & 0x1F, rd = insn & 31;
    if ((insn >> 11) & 1) return false;
    uint64_t imm8 = (abc << 5) | defgh;
    __uint128_t res = 0;
    interp_ctx o = *c; o.st.v[rd] = 0;
    if (cmode == 0xE) {
        if (!op) { /* MOVI 8-bit */
            unsigned lanes = q ? 16 : 8;
            for (unsigned i = 0; i < lanes; i++) set_lane(&o, rd, 8, i, imm8);
        } else { /* MOVI 64-bit: each imm bit -> 0xFF byte */
            uint64_t v = 0;
            for (unsigned i = 0; i < 8; i++)
                if ((imm8 >> i) & 1) v |= 0xFFull << (8 * i);
            set_lane(&o, rd, 64, 0, v);
            if (q) set_lane(&o, rd, 64, 1, v);
        }
        c->st.v[rd] = o.st.v[rd];
        return true;
    }
    if (cmode == 0xF) { /* FMOV vector imm: op=0 S lanes, op=1 D lanes.
                         * op=1,Q=0 (1D) is reserved. */
        if (op && !q) return false;
        double v = fp_imm_expand((unsigned)imm8);
        if (!op) {
            unsigned lanes = q ? 4 : 2;
            for (unsigned i = 0; i < lanes; i++) set_flane_raw(&res, 32, i, v);
        } else {
            unsigned lanes = q ? 2 : 1;
            for (unsigned i = 0; i < lanes; i++) set_flane_raw(&res, 64, i, v);
        }
        c->st.v[rd] = res;
        return true;
    }
    unsigned esize, shift;
    bool msl = false;
    switch (cmode >> 1) {
    case 0: esize = 32; shift = 0; break;
    case 1: esize = 32; shift = 8; break;
    case 2: esize = 32; shift = 16; break;
    case 3: esize = 32; shift = 24; break;
    case 4: esize = 16; shift = 0; break;
    case 5: esize = 16; shift = 8; break;
    case 6: esize = 32; shift = 8; msl = true; break;  /* cmode 1100/1101 */
    default: return false;
    }
    if (cmode == 0xD) { shift = 16; }
    /* MVNI MSL valid (build 10) */
    uint64_t val = imm8 << shift;
    if (msl) val |= mask_w(shift);
    bool logical = (cmode & 1) && cmode < 0xC;
    unsigned lanes = (q ? 128 : 64) / esize;
    __uint128_t cur = c->st.v[rd];
    /* ORR/BIC imm Q=0 zeroes the upper half, like every modified-imm
     * form; only the low lanes are read-modify-written. */
    o.st.v[rd] = logical ? (q ? cur : cur & (__uint128_t)0xFFFFFFFFFFFFFFFFull) : 0;
    for (unsigned i = 0; i < lanes; i++) {
        uint64_t lane = get_lane(&o, rd, esize, i);
        uint64_t r;
        if (!logical) r = op ? ~val : val;          /* MOVI/MVNI */
        else r = op ? lane & ~val : lane | val;     /* BIC/ORR imm */
        set_lane(&o, rd, esize, i, r & mask_w(esize));
    }
    res = o.st.v[rd];
    c->st.v[rd] = res;
    return true;
}

/* Saturating clamp of a wide intermediate; sets FPSR.QC when
 * clamping occurs. Needed for SQDMLAL/SL/MULL: the accumulator is
 * sign-extended from desize and 2*xs*ys + acc can exceed int64
 * at desize=64 (xs=ys=INT32_MIN). */
static uint64_t sat_s_wide(interp_ctx *c, __int128 v, unsigned esize)
{
    __int128 hi = (__int128)(((uint64_t)1 << (esize - 1)) - 1);
    __int128 lo = -hi - 1;
    if (v > hi) { c->st.fpsr |= 1ull << 27; return (uint64_t)hi; }
    if (v < lo) { c->st.fpsr |= 1ull << 27; return (uint64_t)lo; }
    return (uint64_t)v;
}

/* Three-different (widening/narrowing long ops). */
static bool simd_three_diff(interp_ctx *c, uint32_t insn, bool scalar)
{
    unsigned q = (insn >> 30) & 1, u = (insn >> 29) & 1;
    unsigned size = (insn >> 22) & 3;
    unsigned rm = (insn >> 16) & 31, opcode = (insn >> 12) & 0xF;
    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
    unsigned esize = 8u << size;       /* narrow esize */
    unsigned desize = esize * 2;
    if (scalar && !(q && !u && (size == 1 || size == 2) &&
                    (opcode == 0x9 || opcode == 0xB || opcode == 0xD)))
        return false; /* only scalar SQDMLAL/SQDMLSL/SQDMULL exist */
    if (desize > 64 && opcode != 0xE) return false; /* PMULL 64->128 ok */
    unsigned lanes = scalar ? 1 : 64 / esize;
    interp_ctx tmp = *c;
    __uint128_t res = 0;
    if (opcode == 0x4 || opcode == 0x6) {
        /* ADDHN/RADDHN (4), SUBHN/RSUBHN (6): wide lanes in, high
         * half of the sum/difference out into narrow lanes; Q selects
         * the upper narrow half of the destination (lower preserved).
         * U=1 is the rounding form (+1<<(esize-1) before the shift). */
        if (scalar) return false;
        res = q ? c->st.v[rd] : 0;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t x = get_lane(&tmp, rn, desize, i);
            uint64_t y = get_lane(&tmp, rm, desize, i);
            uint64_t v = opcode == 0x4 ? x + y : x - y;
            if (u) v += 1ull << (esize - 1);
            uint64_t r = (v >> esize) & mask_w(esize);
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, esize, i + (q ? lanes : 0), r);
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    for (unsigned i = 0; i < lanes; i++) {
        unsigned src_lane = scalar ? 0 : i + (q ? lanes : 0);
        uint64_t xw, yw;
        int64_t xs, ys;
        if (opcode == 0x1 || opcode == 0x3) { /* SADDW/SSUBW: Rn wide, Rm narrow */
            xw = get_lane(&tmp, rn, desize, i);
            xs = sext_i(xw, desize);
            yw = get_lane(&tmp, rm, esize, src_lane);
            ys = sext_i(yw, esize);
        } else {
            xw = get_lane(&tmp, rn, esize, src_lane);
            xs = sext_i(xw, esize);
            yw = get_lane(&tmp, rm, esize, src_lane);
            ys = sext_i(yw, esize);
        }
        uint64_t acc = get_lane(&tmp, rd, desize, i);
        uint64_t r;
        switch (opcode) {
        case 0x0: r = u ? xw + yw : (uint64_t)(xs + ys); break;       /* ADDL */
        case 0x1: r = u ? xw + yw : (uint64_t)(xs + ys); break;       /* ADDW */
        case 0x2: r = u ? xw - yw : (uint64_t)(xs - ys); break;       /* SUBL */
        case 0x3: r = u ? xw - yw : (uint64_t)(xs - ys); break;       /* SUBW */
        case 0x4: return false; /* ADDHN handled above */
        case 0x5: { uint64_t diff = u ? (xw > yw ? xw - yw : yw - xw)
                                      : (uint64_t)(xs > ys ? xs - ys : ys - xs);
                    r = acc + diff; break; }                           /* ABAL */
        case 0x6: return false; /* SUBHN handled above */
        case 0x7: { uint64_t diff = u ? (xw > yw ? xw - yw : yw - xw)
                                      : (uint64_t)(xs > ys ? xs - ys : ys - xs);
                    r = diff; break; }                                 /* ABDL */
        case 0x8: r = acc + (u ? xw * yw : (uint64_t)(xs * ys)); break; /* MLAL */
        case 0x9: /* SQDMLAL (U=0) */
            if (u) return false;
            r = sat_s_wide(c, (__int128)sext_i(acc, desize) +
                           (__int128)2 * xs * ys, desize);
            break;
        case 0xA: r = acc - (u ? xw * yw : (uint64_t)(xs * ys)); break; /* MLSL */
        case 0xB: /* SQDMLSL */
            if (u) return false;
            r = sat_s_wide(c, (__int128)sext_i(acc, desize) -
                           (__int128)2 * xs * ys, desize);
            break;
        case 0xC: r = u ? xw * yw : (uint64_t)(xs * ys); break;       /* MULL */
        case 0xD: /* SQDMULL */
            if (u) return false;
            r = sat_s_wide(c, (__int128)2 * xs * ys, desize);
            break;
        case 0xE: /* PMULL: polynomial, esize 8 -> 16 or 64 -> 128 */
            if (u) return false;
            if (esize == 8) {
                uint32_t pr = 0;
                for (int b = 0; b < 8; b++) if ((yw >> b) & 1) pr ^= (uint32_t)xw << b;
                r = pr;
            } else if (esize == 64) {
                __uint128_t pr = 0;
                for (int b = 0; b < 64; b++)
                    if ((yw >> b) & 1) pr ^= (__uint128_t)xw << b;
                c->st.v[rd] = pr;
                return true;
            } else return false;
            break;
        default: return false;
        }
        interp_ctx o = *c; o.st.v[rd] = res;
        set_lane(&o, rd, desize, i, r & mask_w(desize));
        res = o.st.v[rd];
    }
    c->st.v[rd] = res;
    return true;
}

/* ZIP/UZP/TRN + EXT. */
static bool simd_permute(interp_ctx *c, uint32_t insn)
{
    unsigned q = (insn >> 30) & 1, u = (insn >> 29) & 1;
    unsigned size = (insn >> 22) & 3;
    unsigned rm = (insn >> 16) & 31;
    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
    interp_ctx tmp = *c;
    if (!((insn >> 21) & 1) && u && size == 0 && !((insn >> 10) & 1)) {
        /* EXT: imm4 byte index */
        unsigned imm4 = (insn >> 11) & 0xF;
        if (!q && imm4 >= 8) return false;
        __uint128_t res = 0;
        unsigned bytes = q ? 16 : 8;
        for (unsigned i = 0; i < bytes; i++) {
            unsigned src = imm4 + i;
            uint64_t byte = src < bytes ? get_lane(&tmp, rn, 8, src)
                                        : get_lane(&tmp, rm, 8, src - bytes);
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, 8, i, byte);
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    if (u) return false;
    if (!((insn >> 21) & 1) && size == 0 && !((insn >> 15) & 1) &&
        ((insn >> 10) & 3) == 0) {
        /* TBL/TBX: 0 Q 0 01110 00 0 Rm len op 00 Rn Rd.
         * Table = (len+1) consecutive regs from Rn (wrap mod 32),
         * 16 bytes each regardless of Q; index lanes = Q?16:8.
         * Out-of-range index: TBL -> 0, TBX -> dest byte kept.
         * Q=0 dest upper half zeroed. */
        unsigned len = (insn >> 13) & 3, tbx = (insn >> 12) & 1;
        unsigned lanes = q ? 16 : 8;
        __uint128_t res = 0;
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t idx = get_lane(&tmp, rm, 8, i);
            uint64_t byte;
            if (idx < (len + 1) * 16u)
                byte = get_lane(&tmp, (rn + (idx >> 4)) & 31, 8,
                                idx & 15);
            else
                byte = tbx ? get_lane(&tmp, rd, 8, i) : 0;
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, 8, i, byte);
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    unsigned opcode = (insn >> 12) & 7;
    unsigned esize = 8u << size;
    unsigned lanes = (q ? 128 : 64) / esize;
    __uint128_t res = 0;
    for (unsigned i = 0; i < lanes; i++) {
        uint64_t r;
        switch (opcode) {
        case 1: /* UZP1 */
            r = get_lane(&tmp, (i < lanes / 2) ? rn : rm, esize,
                         2 * (i % (lanes / 2)));
            break;
        case 5: /* UZP2 */
            r = get_lane(&tmp, (i < lanes / 2) ? rn : rm, esize,
                         2 * (i % (lanes / 2)) + 1);
            break;
        case 2: /* TRN1 */
            r = get_lane(&tmp, (i & 1) ? rm : rn, esize, i & ~1u);
            break;
        case 6: /* TRN2 */
            r = get_lane(&tmp, (i & 1) ? rm : rn, esize, (i & ~1u) + 1);
            break;
        case 3: /* ZIP1 */
            r = get_lane(&tmp, (i & 1) ? rm : rn, esize, i / 2);
            break;
        case 7: /* ZIP2 */
            r = get_lane(&tmp, (i & 1) ? rm : rn, esize, lanes / 2 + i / 2);
            break;
        default: return false;
        }
        interp_ctx o = *c; o.st.v[rd] = res;
        set_lane(&o, rd, esize, i, r);
        res = o.st.v[rd];
    }
    c->st.v[rd] = res;
    return true;
}

/* DUP/INS/UMOV/SMOV (copy group, bits11-10 = 11 or dup-elem 01). */
static bool simd_copy(interp_ctx *c, uint32_t insn)
{
    unsigned q = (insn >> 30) & 1, u = (insn >> 29) & 1;
    unsigned imm5 = (insn >> 16) & 0x1F;
    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
    /* esize from lowest set bit of imm5; index = imm5 >> (log2 esize+1) */
    if (imm5 == 0) return false;
    unsigned tz = __builtin_ctz(imm5);
    unsigned esize = 8u << tz;
    if (esize > 64) return false;
    unsigned index = imm5 >> (tz + 1);
    unsigned op = (insn >> 11) & 0x1F;
    if (u) return false; /* INS (element) is routed separately */
    if (op == 0x01 || op == 0x00) { /* DUP (general / element) */
        uint64_t val = op == 0x01 ? get_x(c, rn, false) & mask_w(esize)
                                  : get_lane(c, rn, esize, index);
        unsigned lanes = (q ? 128 : 64) / esize;
        __uint128_t res = 0;
        for (unsigned i = 0; i < lanes; i++) {
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, esize, i, val);
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    if (op == 0x03) { /* INS (general) */
        set_lane(c, rd, esize, index, get_x(c, rn, false));
        return true;
    }
    if (op == 0x05) { /* SMOV */
        uint64_t val = sext(get_lane(c, rn, esize, index), esize);
        if (!q) val &= 0xFFFFFFFFull;
        set_x(c, rd, val, false);
        return true;
    }
    if (op == 0x07) { /* UMOV */
        if (!q && esize == 64) return false;
        set_x(c, rd, get_lane(c, rn, esize, index), false);
        return true;
    }
    return false;
}

/* INS (element): 0 Q 1 01110 imm5 0 imm4 1 Rn Rd
 * imm5 encodes dest index+esize (as DUP), imm4 = src_index << tz
 * where tz = log2(esize/8). Verified against assembler dumps. */
static bool simd_ins_elem(interp_ctx *c, uint32_t insn)
{
    unsigned imm5 = (insn >> 16) & 0x1F;
    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
    if (imm5 == 0 || ((insn >> 15) & 1) || !((insn >> 10) & 1)) return false;
    unsigned tz = __builtin_ctz(imm5);
    unsigned esize = 8u << tz;
    if (esize > 64) return false;
    unsigned dst_index = imm5 >> (tz + 1);
    unsigned imm4 = (insn >> 11) & 0xF;
    if (imm4 & ((1u << tz) - 1)) return false; /* reserved low bits */
    unsigned src_index = imm4 >> tz;
    uint64_t val = get_lane(c, rn, esize, src_index);
    set_lane(c, rd, esize, dst_index, val);
    return true;
}

/* By-element (vector or scalar): bits28-24 = 01111/11111, bit10 = 0. */
static bool simd_by_elem(interp_ctx *c, uint32_t insn, bool scalar)
{
    unsigned q = (insn >> 30) & 1, u = (insn >> 29) & 1;
    unsigned size = (insn >> 22) & 3;
    unsigned opcode = (insn >> 12) & 0xF;
    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
    unsigned l = (insn >> 21) & 1, h = (insn >> 11) & 1, m = (insn >> 20) & 1;
    unsigned rm, esize, index;
    interp_ctx tmp0 = *c;
    __uint128_t res0 = 0;

    /* Phase 3 families first (distinct tuples). */
    if (!scalar && u && (size == 1 || size == 2) &&
        (opcode == 1 || opcode == 3 || opcode == 5 || opcode == 7)) {
        /* FCMLA by element: Rm 5-bit, pair index L/H (H) or H (S) */
        unsigned es = size == 1 ? 16 : 32;
        unsigned rm5 = ((insn >> 16) & 0xF) | (m << 4);
        unsigned pidx = size == 1 ? (l | (h << 1)) : h;
        if (size == 2 && (l || !q)) return false;
        unsigned rot = (opcode - 1) / 2;
        unsigned pairs = (q ? 128 : 64) / (2 * es);
        double cc = get_flane(c, rm5, es, 2 * pidx);
        double dd = get_flane(c, rm5, es, 2 * pidx + 1);
        int prev = fp_begin(c);
        for (unsigned i = 0; i < pairs; i++) {
            double a = get_flane(c, rn, es, 2 * i);
            double b = get_flane(c, rn, es, 2 * i + 1);
            double accr = get_flane(c, rd, es, 2 * i);
            double acci = get_flane(c, rd, es, 2 * i + 1);
            /* FCMLA is a partial complex product: rot selects
             * which Vn lane (re for 0/180, im for 90/270) multiplies
             * the Vm pair. Verified against qemu (2026-12-22). */
            double re, im;
            switch (rot) {
            case 0:  re = fma(a, cc, accr);  im = fma(a, dd, acci); break;
            case 1:  re = fma(-b, dd, accr); im = fma(b, cc, acci); break;
            case 2:  re = fma(-a, cc, accr); im = fma(-a, dd, acci); break;
            default: re = fma(b, dd, accr);  im = fma(-b, cc, acci); break;
            }
            set_flane(c, &res0, es, 2 * i, re);
            set_flane(c, &res0, es, 2 * i + 1, im);
        }
        fp_end(c, prev);
        c->st.v[rd] = res0;
        return true;
    }
    if (!scalar && size == 2 && q &&
        ((opcode == 0 && !u) || (opcode == 4 && !u) ||
         (opcode == 8 && u) || (opcode == 12 && u))) {
        /* FMLAL/FMLSL/FMLAL2/FMLSL2 by element: Rm 4-bit,
         * index M/L/H, source H lanes low (opc0/4) or upper (8/12) */
        unsigned rm4 = (insn >> 16) & 0xF;
        unsigned idx = m | (l << 1) | (h << 2);
        unsigned off = (opcode == 8 || opcode == 12) ? 4 : 0;
        bool sub = opcode == 4 || opcode == 12;
        double y = get_flane(c, rm4, 16, idx);
        int prev = fp_begin(c);
        for (unsigned i = 0; i < 4; i++) {
            double x = get_flane(c, rn, 16, off + i);
            double acc = get_flane(c, rd, 32, i);
            set_flane(c, &res0, 32, i, (float)fma(sub ? -x : x, y, acc));
        }
        fp_end(c, prev);
        c->st.v[rd] = res0;
        return true;
    }
    if (!scalar && size == 3 && opcode == 15 && !u) {
        /* BFMLALB/T by element: Rm 4-bit, BF16 index M/L/H;
         * dest 4S, lane i accumulates Vn[2i+Q] * Vm[idx]. */
        unsigned rm4 = (insn >> 16) & 0xF;
        unsigned idx = m | (l << 1) | (h << 2);
        int prev = fp_begin(c);
        float y = bf16_to_float_fmla(c,
            (uint16_t)get_lane(&tmp0, rm4, 16, idx));
        for (unsigned i = 0; i < 4; i++) {
            float x = bf16_to_float_fmla(c,
                (uint16_t)get_lane(&tmp0, rn, 16, 2 * i + q));
            float acc = (float)get_flane(c, rd, 32, i);
            set_flane(c, &res0, 32, i, fmaf(x, y, acc));
        }
        fp_end(c, prev);
        c->st.v[rd] = res0;
        return true;
    }
    if (!scalar && ((opcode == 14 && size == 2) ||
                    (opcode == 15 && size <= 2 && !u))) {
        /* SDOT/UDOT (opc14 size2), USDOT (opc15 size2 U0),
         * SUDOT (opc15 size0 U0), BFDOT (opc15 size1 U0).
         * Rm 5-bit, index L/H. */
        unsigned rm5 = ((insn >> 16) & 0xF) | (m << 4);
        unsigned idx = l | (h << 1);
        unsigned lanes = q ? 4 : 2;
        if (opcode == 15 && size == 1) { /* BFDOT by element */
            double y0 = bf16_to_float((uint16_t)get_lane(&tmp0, rm5, 16, 2 * idx));
            double y1 = bf16_to_float((uint16_t)get_lane(&tmp0, rm5, 16, 2 * idx + 1));
            int prev = fp_begin(c);
            for (unsigned i = 0; i < lanes; i++) {
                double x0 = bf16_to_float((uint16_t)get_lane(&tmp0, rn, 16, 2 * i));
                double x1 = bf16_to_float((uint16_t)get_lane(&tmp0, rn, 16, 2 * i + 1));
                double acc = get_flane_bfacc(c, rd, i);
                set_flane_bf(c, &res0, i, fma(x0, y0, fma(x1, y1, acc)));
            }
            fp_end(c, prev);
            c->st.v[rd] = res0;
            return true;
        }
        for (unsigned i = 0; i < lanes; i++) {
            int64_t acc = (int32_t)get_lane(&tmp0, rd, 32, i);
            for (unsigned k = 0; k < 4; k++) {
                uint64_t xb = get_lane(&tmp0, rn, 8, 4 * i + k);
                uint64_t yb = get_lane(&tmp0, rm5, 8, 4 * idx + k);
                int64_t x, y;
                if (opcode == 14 && !u) { x = (int8_t)xb; y = (int8_t)yb; }
                else if (opcode == 14 && u) { x = xb; y = yb; }
                else if (size == 2) { x = xb; y = (int8_t)yb; } /* USDOT */
                else { x = (int8_t)xb; y = yb; }                /* SUDOT */
                acc += x * y;
            }
            interp_ctx o = *c; o.st.v[rd] = res0;
            set_lane(&o, rd, 32, i, (uint64_t)(uint32_t)acc);
            res0 = o.st.v[rd];
        }
        c->st.v[rd] = res0;
        return true;
    }
    if (u && (size == 1 || size == 2) &&
        (opcode == 13 || opcode == 15)) {
        /* SQRDMLAH (opc13) / SQRDMLSH (opc15), vector + scalar.
         * size1: Rm 4-bit idx M/L/H; size2: Rm 5-bit idx L/H. */
        unsigned es = size == 1 ? 16 : 32;
        unsigned rmv = size == 1 ? ((insn >> 16) & 0xF)
                                 : (((insn >> 16) & 0xF) | (m << 4));
        unsigned idx = size == 1 ? (m | (l << 1) | (h << 2)) : (l | (h << 1));
        unsigned lanes = scalar ? 1 : (q ? 128 : 64) / es;
        int64_t y = lane_s(&tmp0, rmv, es, idx);
        for (unsigned i = 0; i < lanes; i++) {
            int64_t x = lane_s(&tmp0, rn, es, i);
            int64_t acc = lane_s(&tmp0, rd, es, i);
            __int128 prod = (__int128)2 * x * y + ((__int128)1 << (es - 1));
            prod >>= es;
            __int128 v = opcode == 13 ? (__int128)acc + prod
                                      : (__int128)acc - prod;
            int64_t vv = v > INT64_MAX ? INT64_MAX
                       : v < INT64_MIN ? INT64_MIN : (int64_t)v;
            interp_ctx o = *c; o.st.v[rd] = res0;
            set_lane(&o, rd, es, i,
                     (uint64_t)sat_s(c, vv, es) & mask_w(es));
            res0 = o.st.v[rd];
        }
        c->st.v[rd] = res0;
        return true;
    }
    if (size == 0) {          /* FP16 element: Rm 4-bit, index M/L/H */
        esize = 16;
        rm = (insn >> 16) & 0xF;
        index = m | (l << 1) | (h << 2);
    } else if (size == 1) {   /* H element: Rm is 4-bit, index = M/L/H */
        esize = 16;
        rm = (insn >> 16) & 0xF;
        index = m | (l << 1) | (h << 2);
    } else if (size == 2) {   /* S element */
        esize = 32;
        rm = ((insn >> 16) & 0xF) | (m << 4);
        index = l | (h << 1);
    } else if (size == 3) {   /* D element (FP only) */
        esize = 64;
        rm = ((insn >> 16) & 0xF) | (m << 4);
        index = h;
        if (l) return false;
    } else return false;
    interp_ctx tmp = *c;
    __uint128_t res = 0;

    bool widening = opcode == 0x2 || opcode == 0x6 || opcode == 0xA ||
                    opcode == 0x3 || opcode == 0x7 || opcode == 0xB;
    if (widening) {
        if (scalar && !((esize == 16 || esize == 32) && !u &&
                        (opcode == 0x3 || opcode == 0x7 || opcode == 0xB)))
            return false; /* scalar widening: SQDMLAL/SL/SQDMULL
                           * H->S (esize16) and S->D (esize32) */
        unsigned desize = esize * 2;
        if (desize > 64) return false;
        unsigned lanes = scalar ? 1 : 64 / esize;
        uint64_t y = get_lane(&tmp, rm, esize, index);
        int64_t ys = sext_i(y, esize);
        for (unsigned i = 0; i < lanes; i++) {
            uint64_t x = get_lane(&tmp, rn, esize,
                                  i + (!scalar && q ? lanes : 0));
            int64_t xs = sext_i(x, esize);
            uint64_t acc = get_lane(&tmp, rd, desize, i);
            uint64_t r;
            switch (opcode) {
            case 0x2: r = acc + (u ? x * y : (uint64_t)(xs * ys)); break; /* MLAL */
            case 0x6: r = acc - (u ? x * y : (uint64_t)(xs * ys)); break; /* MLSL */
            case 0xA: r = u ? x * y : (uint64_t)(xs * ys); break;         /* MULL */
            case 0x3: if (u) return false;
                      r = sat_s_wide(c, (__int128)sext_i(acc, desize) +
                                     (__int128)2 * xs * ys, desize); break;
            case 0x7: if (u) return false;
                      r = sat_s_wide(c, (__int128)sext_i(acc, desize) -
                                     (__int128)2 * xs * ys, desize); break;
            case 0xB: if (u) return false;
                      r = sat_s_wide(c, (__int128)2 * xs * ys, desize); break; /* SQDMULL */
            default: return false;
            }
            interp_ctx o = *c; o.st.v[rd] = res;
            set_lane(&o, rd, desize, i, r & mask_w(desize));
            res = o.st.v[rd];
        }
        c->st.v[rd] = res;
        return true;
    }
    unsigned lanes = scalar ? 1 : (q ? 128 : 64) / esize;
    if (opcode == 0x1 || opcode == 0x5 || opcode == 0x9) { /* FP by-elem */
        if (esize == 16 && size == 1) return false; /* int H, not FP */
        if (opcode != 0x9 && u) return false;
        int prev = fp_begin(c);
        double y = get_flane(c, rm, esize, index);
        for (unsigned i = 0; i < lanes; i++) {
            double x = get_flane(c, rn, esize, i);
            double acc = opcode == 0x9 ? 0 : get_flane(c, rd, esize, i);
            double r;
            if (opcode == 0x1) { r = fma(x, y, acc); }
            else if (opcode == 0x5) { r = fma(-x, y, acc); }
            else r = u ? ((x == 0 && isinf(y)) || (y == 0 && isinf(x))
                          ? copysign(2.0, signbit(x) ^ signbit(y) ? -1.0 : 1.0)
                          : x * y)
                       : x * y; /* FMULX (U=1) / FMUL (U=0) */
            set_flane(c, &res, esize, i, r);
        }
        fp_end(c, prev);
        c->st.v[rd] = res;
        return true;
    }
    uint64_t y = get_lane(&tmp, rm, esize, index);
    int64_t ys = sext_i(y, esize);
    for (unsigned i = 0; i < lanes; i++) {
        uint64_t x = get_lane(&tmp, rn, esize, i);
        int64_t xs = sext_i(x, esize);
        uint64_t acc = get_lane(&tmp, rd, esize, i);
        uint64_t r;
        switch (opcode) {
        case 0x0: if (!u) return false; r = acc + x * y; break;  /* MLA */
        case 0x4: if (!u) return false; r = acc - x * y; break;  /* MLS */
        case 0x8: if (u) return false; r = x * y; break;         /* MUL */
        case 0xC: case 0xD: { /* SQDMULH (0xC) / SQRDMULH (0xD) by element */
            if (u) return false;
            __int128 v = (__int128)xs * ys * 2;
            if (opcode == 0xD) v += (__int128)1 << (esize - 1);
            v >>= esize;
            r = (uint64_t)sat_s(c, v > INT64_MAX ? INT64_MAX : v < INT64_MIN ? INT64_MIN : (int64_t)v, esize);
            break;
        }
        default: return false;
        }
        interp_ctx o = *c; o.st.v[rd] = res;
        set_lane(&o, rd, esize, i, r & mask_w(esize));
        res = o.st.v[rd];
    }
    c->st.v[rd] = res;
    return true;
}

/* Crypto: AES, SHA1, SHA256, SHA512, SHA3 (EOR3/BCAX/XAR/RAX1).
 * Semantics derived from the architecture pseudocode and verified
 * against qemu -cpu max oracle vectors (2026-12-22). SM3/SM4 are
 * not implemented (not on A15) and trap. Returns false if the
 * encoding is not a crypto form handled here. */
static uint8_t aes_sbox(uint8_t x, bool inv)
{
    /* GF(2^8) inverse via log/exp tables, then affine transform. */
    static uint8_t exp_t[512], log_t[256];
    static bool init;
    if (!init) {
        unsigned v = 1;
        for (int i = 0; i < 255; i++) {
            exp_t[i] = exp_t[i + 255] = (uint8_t)v;
            log_t[v] = (uint8_t)i;
            v ^= (v << 1) ^ ((v & 0x80) ? 0x11b : 0);
            v &= 0xff;
        }
        init = true;
    }
    if (!inv) {
        uint8_t s = x ? exp_t[255 - log_t[x]] : 0;
        uint8_t r = s;
        for (int i = 1; i < 5; i++)
            r ^= (uint8_t)((s << i) | (s >> (8 - i)));
        return r ^ 0x63;
    }
    uint8_t s = x ^ 0x63;
    uint8_t r = 0;
    /* inverse affine: bit i = s[i+2]^s[i+5]^s[i+7] */
    for (int i = 0; i < 8; i++) {
        int b = ((s >> ((i + 2) & 7)) & 1) ^ ((s >> ((i + 5) & 7)) & 1) ^
                ((s >> ((i + 7) & 7)) & 1);
        r |= (uint8_t)(b << i);
    }
    return r ? exp_t[255 - log_t[r]] : 0;
}
static uint8_t aes_xtime(uint8_t x)
{
    return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0));
}
static uint8_t aes_gmul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    while (b) {
        if (b & 1) r ^= a;
        a = aes_xtime(a);
        b >>= 1;
    }
    return r;
}
static uint32_t rol32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
static uint32_t ror32(uint32_t x, int n) { return rol32(x, 32 - n); }
static uint64_t ror64(uint64_t x, int n)
{
    return (x >> n) | (x << (64 - n));
}

static bool exec_crypto(interp_ctx *c, uint32_t insn)
{
    unsigned rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
    __uint128_t vd = c->st.v[rd], vn = c->st.v[rn], vm = c->st.v[rm];
    uint32_t d32[4], n32[4], m32[4];
    uint64_t d64[2], n64[2], m64[2];
    for (int i = 0; i < 4; i++) {
        d32[i] = (uint32_t)(vd >> (32 * i));
        n32[i] = (uint32_t)(vn >> (32 * i));
        m32[i] = (uint32_t)(vm >> (32 * i));
    }
    for (int i = 0; i < 2; i++) {
        d64[i] = (uint64_t)(vd >> (64 * i));
        n64[i] = (uint64_t)(vn >> (64 * i));
        m64[i] = (uint64_t)(vm >> (64 * i));
    }
    __uint128_t res = 0;
    bool have = true;

    if ((insn >> 16) == 0x4E28 && ((insn >> 10) & 3) == 2) {
        unsigned opc = (insn >> 12) & 0xF;
        uint8_t in[16], out[16];
        for (int i = 0; i < 16; i++)
            in[i] = (uint8_t)(vn >> (8 * i));
        if (opc == 4 || opc == 5) { /* AESE/AESD: state = Vd ^ Vn */
            for (int i = 0; i < 16; i++)
                in[i] ^= (uint8_t)(vd >> (8 * i));
            if (opc == 4) { /* SubBytes + ShiftRows */
                for (int col = 0; col < 4; col++)
                    for (int row = 0; row < 4; row++)
                        out[row + 4 * col] = aes_sbox(
                            in[row + 4 * ((col + row) & 3)], false);
            } else { /* InvShiftRows + InvSubBytes */
                for (int col = 0; col < 4; col++)
                    for (int row = 0; row < 4; row++)
                        out[row + 4 * col] = aes_sbox(
                            in[row + 4 * ((col - row) & 3)], true);
            }
        } else if (opc == 6) { /* AESMC */
            for (int col = 0; col < 4; col++) {
                uint8_t *s = in + 4 * col, *o = out + 4 * col;
                o[0] = aes_gmul(s[0], 2) ^ aes_gmul(s[1], 3) ^ s[2] ^ s[3];
                o[1] = s[0] ^ aes_gmul(s[1], 2) ^ aes_gmul(s[2], 3) ^ s[3];
                o[2] = s[0] ^ s[1] ^ aes_gmul(s[2], 2) ^ aes_gmul(s[3], 3);
                o[3] = aes_gmul(s[0], 3) ^ s[1] ^ s[2] ^ aes_gmul(s[3], 2);
            }
        } else if (opc == 7) { /* AESIMC */
            for (int col = 0; col < 4; col++) {
                uint8_t *s = in + 4 * col, *o = out + 4 * col;
                o[0] = aes_gmul(s[0], 14) ^ aes_gmul(s[1], 11) ^
                       aes_gmul(s[2], 13) ^ aes_gmul(s[3], 9);
                o[1] = aes_gmul(s[0], 9) ^ aes_gmul(s[1], 14) ^
                       aes_gmul(s[2], 11) ^ aes_gmul(s[3], 13);
                o[2] = aes_gmul(s[0], 13) ^ aes_gmul(s[1], 9) ^
                       aes_gmul(s[2], 14) ^ aes_gmul(s[3], 11);
                o[3] = aes_gmul(s[0], 11) ^ aes_gmul(s[1], 13) ^
                       aes_gmul(s[2], 9) ^ aes_gmul(s[3], 14);
            }
        } else have = false;
        if (have)
            for (int i = 0; i < 16; i++)
                res |= (__uint128_t)out[i] << (8 * i);
    } else if ((insn >> 16) == 0x5E28 && ((insn >> 10) & 3) == 2) {
        unsigned opc = (insn >> 12) & 0xF;
        uint32_t r[4];
        if (opc == 0) { /* SHA1H: scalar rol30, upper zeroed */
            res = rol32(n32[0], 30);
        } else if (opc == 1) { /* SHA1SU1 */
            r[0] = rol32(d32[0] ^ n32[1], 1);
            r[1] = rol32(d32[1] ^ n32[2], 1);
            r[2] = rol32(d32[2] ^ n32[3], 1);
            r[3] = rol32(d32[3] ^ r[0], 1);
            for (int i = 0; i < 4; i++) res |= (__uint128_t)r[i] << (32 * i);
        } else if (opc == 2) { /* SHA256SU0 */
            for (int i = 0; i < 4; i++) {
                uint32_t x = i < 3 ? d32[i + 1] : n32[0];
                uint32_t s = ror32(x, 7) ^ ror32(x, 18) ^ (x >> 3);
                r[i] = d32[i] + s;
                res |= (__uint128_t)r[i] << (32 * i);
            }
        } else have = false;
    } else if ((insn & 0xFFE00000u) == 0x5E000000u &&
               ((insn >> 10) & 3) == 0) {
        unsigned opc = (insn >> 12) & 0xF;
        uint32_t r[4];
        if (opc <= 2) { /* SHA1C/P/M: 4 rounds, K supplied in W */
            uint32_t a = d32[0], b = d32[1], cc = d32[2], dd = d32[3];
            uint32_t e = n32[0];
            for (int i = 0; i < 4; i++) {
                uint32_t f = opc == 0 ? (b & cc) ^ (~b & dd)
                           : opc == 1 ? b ^ cc ^ dd
                                      : (b & cc) ^ (b & dd) ^ (cc & dd);
                uint32_t t = rol32(a, 5) + f + e + m32[i];
                e = dd; dd = cc; cc = rol32(b, 30); b = a; a = t;
            }
            r[0] = a; r[1] = b; r[2] = cc; r[3] = dd;
        } else if (opc == 3) { /* SHA1SU0 */
            uint32_t sh[4] = { d32[2], d32[3], n32[0], n32[1] };
            for (int i = 0; i < 4; i++) r[i] = d32[i] ^ sh[i] ^ m32[i];
        } else if (opc == 4 || opc == 5) { /* SHA256H/H2 */
            /* H: ABCD=Vd, EFGH=Vn, out ABCD. H2: ABCD=Vn,
             * EFGH=Vd, out EFGH. WK=Vm. */
            uint32_t s[8];
            const uint32_t *abcd = opc == 4 ? d32 : n32;
            const uint32_t *efgh = opc == 4 ? n32 : d32;
            memcpy(s, abcd, 16); memcpy(s + 4, efgh, 16);
            for (int i = 0; i < 4; i++) {
                uint32_t S1 = ror32(s[4], 6) ^ ror32(s[4], 11) ^
                              ror32(s[4], 25);
                uint32_t ch = (s[4] & s[5]) ^ (~s[4] & s[6]);
                uint32_t t1 = s[7] + S1 + ch + m32[i];
                uint32_t S0 = ror32(s[0], 2) ^ ror32(s[0], 13) ^
                              ror32(s[0], 22);
                uint32_t maj = (s[0] & s[1]) ^ (s[0] & s[2]) ^
                               (s[1] & s[2]);
                uint32_t t2 = S0 + maj;
                s[7] = s[6]; s[6] = s[5]; s[5] = s[4];
                s[4] = s[3] + t1;
                s[3] = s[2]; s[2] = s[1]; s[1] = s[0];
                s[0] = t1 + t2;
            }
            memcpy(r, opc == 4 ? s : s + 4, 16);
        } else if (opc == 6) { /* SHA256SU1 */
            #define SIG1_256(x) (ror32(x, 17) ^ ror32(x, 19) ^ ((x) >> 10))
            r[0] = d32[0] + n32[1] + SIG1_256(m32[2]);
            r[1] = d32[1] + n32[2] + SIG1_256(m32[3]);
            r[2] = d32[2] + n32[3] + SIG1_256(r[0]);
            r[3] = d32[3] + m32[0] + SIG1_256(r[1]);
            #undef SIG1_256
        } else have = false;
        if (have)
            for (int i = 0; i < 4; i++) res |= (__uint128_t)r[i] << (32 * i);
    } else if ((insn & 0xFFE00000u) == 0xCE600000u) {
        unsigned opc = (insn >> 10) & 0x3F;
        uint64_t r[2];
        #define S1_512(x) (ror64(x, 14) ^ ror64(x, 18) ^ ror64(x, 41))
        #define S0_512(x) (ror64(x, 28) ^ ror64(x, 34) ^ ror64(x, 39))
        if (opc == 32) { /* SHA512H: w=Vd, x=Vn, y=Vm */
            r[1] = ((m64[1] & n64[0]) ^ (~m64[1] & n64[1])) +
                   S1_512(m64[1]) + d64[1];
            uint64_t tmp = r[1] + m64[0];
            r[0] = ((tmp & m64[1]) ^ (~tmp & n64[0])) +
                   S1_512(tmp) + d64[0];
        } else if (opc == 33) { /* SHA512H2 */
            r[1] = ((n64[0] & m64[1]) ^ (n64[0] & m64[0]) ^
                    (m64[1] & m64[0])) + S0_512(m64[0]) + d64[1];
            r[0] = ((r[1] & m64[0]) ^ (r[1] & m64[1]) ^
                    (m64[0] & m64[1])) + S0_512(r[1]) + d64[0];
        } else if (opc == 34) { /* SHA512SU1 */
            for (int i = 0; i < 2; i++) {
                uint64_t x = n64[i];
                uint64_t s = ror64(x, 19) ^ ror64(x, 61) ^ (x >> 6);
                r[i] = d64[i] + m64[i] + s;
            }
        } else if (opc == 35) { /* RAX1 */
            for (int i = 0; i < 2; i++)
                r[i] = n64[i] ^ ((m64[i] << 1) | (m64[i] >> 63));
        } else have = false;
        #undef S1_512
        #undef S0_512
        if (have)
            for (int i = 0; i < 2; i++) res |= (__uint128_t)r[i] << (64 * i);
    } else if ((insn & 0xFFFFFC00u) == 0xCEC08000u) { /* SHA512SU0 */
        for (int i = 0; i < 2; i++) {
            uint64_t x = i == 0 ? d64[1] : n64[0];
            uint64_t s = ror64(x, 1) ^ ror64(x, 8) ^ (x >> 7);
            res |= (__uint128_t)(d64[i] + s) << (64 * i);
        }
    } else if ((insn & 0xFFE08000u) == 0xCE000000u) { /* EOR3 */
        unsigned ra = (insn >> 10) & 31;
        res = vn ^ vm ^ c->st.v[ra];
    } else if ((insn & 0xFFE08000u) == 0xCE200000u) { /* BCAX */
        unsigned ra = (insn >> 10) & 31;
        res = vn ^ (vm & ~c->st.v[ra]);
    } else if ((insn & 0xFFE00000u) == 0xCE800000u) { /* XAR */
        unsigned imm6 = (insn >> 10) & 0x3F;
        for (int i = 0; i < 2; i++) {
            uint64_t x = n64[i] ^ m64[i];
            res |= (__uint128_t)(imm6 ? ror64(x, imm6) : x) << (64 * i);
        }
    } else {
        return false;
    }
    if (!have) return false;
    c->st.v[rd] = res;
    return true;
}

/* AdvSIMD dispatch. scalar = bits31-30 == 01 form. */
static dbt_trap_kind exec_simd(interp_ctx *c, uint32_t insn, bool scalar)
{
    unsigned g5 = (insn >> 24) & 0x1F; /* 01110 or 01111 (vector) */
    bool ok = false;
    if (!scalar && g5 == 0x0F) {
        /* shift-imm / modified-imm / by-element */
        if (((insn >> 19) & 0x1F) == 0 && ((insn >> 10) & 1))
            ok = simd_mod_imm(c, insn);
        else if (!((insn >> 10) & 1))
            ok = simd_by_elem(c, insn, false);
        else
            ok = simd_shift_imm(c, insn, false);
    } else if (scalar && g5 == 0x1F) {
        if (!((insn >> 10) & 1)) ok = simd_by_elem(c, insn, true);
        else ok = simd_shift_imm(c, insn, true);
    } else if (g5 == 0x0E || (scalar && g5 == 0x1E)) {
        unsigned bits11_10 = (insn >> 10) & 3;
        if (((insn >> 21) & 1) && ((insn >> 10) & 1))
            ok = simd_three_same(c, insn, scalar);
        else if (((insn >> 21) & 1) && bits11_10 == 0)
            ok = simd_three_diff(c, insn, scalar);
        else if (bits11_10 == 2 && ((insn >> 21) & 1)) {
            if (((insn >> 17) & 0xF) == 0) ok = simd_two_misc(c, insn, scalar);
            else if (((insn >> 17) & 0xF) == 8) ok = simd_across(c, insn, scalar);
            else if (((insn >> 17) & 0x1F) == 0x1C)
                ok = simd_two_misc_fp16(c, insn, scalar);
        } else if (!((insn >> 21) & 1) && ((insn >> 10) & 1) &&
                   (((insn >> 21) & 7) != 0 || ((insn >> 15) & 1))) {
            /* Three-same-extra; copy space has bits23:21=000,bit15=0 */
            ok = simd_extra(c, insn, scalar);
        } else if (!scalar && !((insn >> 21) & 1) && !((insn >> 10) & 1))
            ok = simd_permute(c, insn); /* ZIP/UZP/TRN + EXT */
        else if (scalar && !((insn >> 21) & 1) && ((insn >> 10) & 1) &&
                 ((insn >> 11) & 0x1F) == 0 && !((insn >> 29) & 1)) {
            /* DUP (element to scalar): mov s0, v1.s[2] */
            unsigned imm5 = (insn >> 16) & 0x1F;
            if (imm5) {
                unsigned tz = __builtin_ctz(imm5);
                unsigned esize = 8u << tz;
                if (esize <= 64) {
                    unsigned index = imm5 >> (tz + 1);
                    unsigned rn = (insn >> 5) & 31, rd = insn & 31;
                    set_vlo(c, rd, get_lane(c, rn, esize, index));
                    ok = true;
                }
            }
        }
        else if (!scalar && ((insn >> 10) & 1) && !((insn >> 21) & 1)) {
            if ((insn >> 29) & 1) ok = simd_ins_elem(c, insn);
            else ok = simd_copy(c, insn);
        }
    }
    if (!ok) UNIMPL();
    return DBT_TRAP_NONE;
}

/* ------------------------------------------------------------------ */
/* Top-level dispatch                                                  */
/* ------------------------------------------------------------------ */

void interp_init(interp_ctx *c, uint8_t *mem, uint64_t base, uint64_t size)
{
    memset(c, 0, sizeof(*c));
    c->mem = mem;
    c->base = base;
    c->size = size;
}

void interp_sys_init(interp_ctx *c, const dbt_sys_callbacks *cb,
                     uint64_t pc, uint64_t x0_dtb)
{
    memset(c, 0, sizeof(*c));
    c->system_mode = true;
    c->sys_cb = cb;
    if (cb) { c->base = cb->ram_base; c->size = cb->ram_size; }
    dbt_sys_reset_state(&c->st, pc, x0_dtb);
    if (cb) c->st.sys.cpu_id = cb->cpu_id;
}
void interp_sys_init_cpu(interp_ctx *c, const dbt_sys_callbacks *cb,
                         uint64_t pc, uint64_t x0, unsigned cpu_id)
{
    interp_sys_init(c, cb, pc, x0);
    c->st.sys.cpu_id = cpu_id;
}

dbt_trap_kind interp_step(interp_ctx *c)
{
    uint64_t pc = c->st.pc;
    c->st.trap_kind = DBT_TRAP_NONE;
    c->mem_align = 0;
    c->mem_unpriv = false;
    uint32_t insn;
    if (c->system_mode) {
        if (!dbt_sys_fetch(&c->st, c->sys_cb, &insn)) {
            /* Instruction abort taken; guest continues at vector. */
            excl_clear_self(c);
            c->insns_executed++;
            return DBT_TRAP_NONE;
        }
        if (dbt_sys_fp_trapped(&c->st) && dbt_sys_is_fp_insn(insn)) {
            dbt_sys_fp_trap(&c->st, pc);
            excl_clear_self(c);
            c->insns_executed++;
            return DBT_TRAP_NONE;
        }
        /* SP alignment (SCTLR.SA/SA0): load/store-class with Rn=SP.
         * Literal loads excluded (Rn field is immediate). */
        unsigned op0 = (insn >> 25) & 0xF;
        bool ldst = op0 == 4 || op0 == 6 || op0 == 12 || op0 == 14;
        bool literal = ((insn >> 27) & 7) == 3 && !((insn >> 25) & 1);
        bool prfm = (insn >> 30) == 3 && ((insn >> 26) & 1) == 0 &&
                    ((insn >> 22) & 3) == 2 && ldst && !literal;
        if (ldst && !literal && !prfm && ((insn >> 5) & 31) == 31 &&
            (c->st.sp & 15)) {
            bool sa = c->st.sys.el == 1
                          ? (c->st.sys.sctlr_el1 & (1ull << 3)) != 0
                          : (c->st.sys.sctlr_el1 & (1ull << 4)) != 0;
            if (sa) {
                dbt_sys_exception_entry(&c->st, DBT_SYS_EXC_SYNC, 0x26,
                                        0, 0, pc);
                excl_clear_self(c);
                c->insns_executed++;
                return DBT_TRAP_NONE;
            }
        }
    } else {
        if (pc & 3) return mem_fault(c, 0, pc); /* PC alignment fault */
        uint8_t buf[4];
        dbt_trap_kind t = mem_read(c, 0, pc, 4, buf);
        if (t) { c->st.trap_insn = 0; return t; }
        memcpy(&insn, buf, 4);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        insn = __builtin_bswap32(insn);
#endif
    }
    uint64_t next = pc + 4;
    dbt_trap_kind t;
    unsigned g3 = (insn >> 26) & 7;       /* bits28-26 */
    unsigned g5 = (insn >> 24) & 0x1F;    /* bits28-24 */

    if ((insn >> 16) == 0) t = trap(c, DBT_TRAP_UNIMPLEMENTED, insn); /* UDF */
    else if (exec_crypto(c, insn)) t = DBT_TRAP_NONE;
    else if (g3 == 5) t = exec_branch_sys(c, insn, pc, &next);
    else if (g3 == 4) t = exec_dp_imm(c, insn, pc, &next);
    else if ((insn >> 24) == 0x1F ||
             (g5 == 0x1E && ((insn >> 29) & 3) == 0))
        t = exec_fp_scalar(c, insn);
    else if ((insn >> 30) == 1 && (g5 == 0x1E || g5 == 0x1F))
        t = exec_simd(c, insn, true);
    else if (!(insn >> 31) && (g5 == 0x0E || g5 == 0x0F))
        t = exec_simd(c, insn, false);
    else if (g5 == 0x0A || g5 == 0x0B || g5 == 0x1B ||
             ((insn >> 21) & 0xFF) == 0xD0 || ((insn >> 21) & 0xFF) == 0xD2 ||
             ((insn >> 21) & 0xFF) == 0xD4 || ((insn >> 21) & 0xFF) == 0xD6)
        t = exec_dp_reg(c, insn, &next);
    else if ((insn & 0x3B000000u) == 0x18000000u)
        t = exec_ldst_literal(c, insn, pc);
    else if (!(insn >> 31) &&
             (((insn >> 24) & 0x3F) == 0x0C || ((insn >> 24) & 0x3F) == 0x0D))
        t = exec_ldst_structure(c, insn);
    else if (((insn >> 24) & 0x3F) == 0x08)
        t = exec_exclusive(c, insn);
    else if (((insn >> 24) & 0x3F) == 0x19)
        t = exec_ldapur(c, insn);
    else if (((insn >> 24) & 0x3F) == 0x38 && ((insn >> 21) & 1) &&
             ((insn >> 10) & 3) == 0)
        t = exec_lse_atomic(c, insn);
    else if (((insn >> 27) & 7) == 5)
        t = exec_ldst_pair(c, insn);
    else if (((insn >> 27) & 7) == 7 && !((insn >> 25) & 1))
        t = exec_ldst_single(c, insn);
    else
        t = trap(c, DBT_TRAP_UNIMPLEMENTED, insn);

    if (c->system_mode) {
        if (t == DBT_TRAP_MEM_FAULT || t == DBT_TRAP_UNIMPLEMENTED ||
            t == DBT_TRAP_SYSTEM) {
            /* MEM_FAULT: abort already raised by the seam (pc=vector).
             * UNIMPLEMENTED/SYSTEM: raise the architectural undef /
             * sysreg trap now; the guest handler decides. */
            if (t != DBT_TRAP_MEM_FAULT)
                dbt_sys_handle_insn(&c->st, c->sys_cb, NULL, insn, pc);
            excl_clear_self(c);
            c->insns_executed++;
            return DBT_TRAP_NONE;
        }
        if (t == DBT_TRAP_NONE) {
            c->st.pc = next;
            c->insns_executed++;
            return DBT_TRAP_NONE;
        }
        /* Embedder trap (WFI/HLT/SMC/OFF/RESET): handler set pc. */
        c->st.trap_kind = t;
        c->insns_executed++;
        return t;
    }
    if (t == DBT_TRAP_NONE) {
        c->st.pc = next;
        c->insns_executed++;
    } else {
        c->st.pc = pc; /* precise: trapping instruction */
    }
    return t;
}

dbt_trap_kind interp_run(interp_ctx *c, uint64_t budget_insns)
{
    uint64_t done = 0;
    if (c->system_mode && c->sys_cb && c->sys_cb->tick)
        c->sys_cb->tick(c->sys_cb->opaque);
    for (;;) {
        if (budget_insns && done >= budget_insns) {
            c->st.trap_kind = DBT_TRAP_BUDGET;
            c->st.trap_insn = 0;
            return DBT_TRAP_BUDGET;
        }
        if (c->system_mode && (done & 511) == 0) {
            if (c->sys_cb && c->sys_cb->tick)
                c->sys_cb->tick(c->sys_cb->opaque);
            if (dbt_sys_poll_irq(&c->st, c->sys_cb))
                excl_clear_self(c);
        }
        dbt_trap_kind t = interp_step(c);
        if (t != DBT_TRAP_NONE) return t;
        done++;
    }
}

/* ------------------------------------------------------------------ */
/* dbt.h adapter (needs dbt_get_config from the core; weak symbol)     */
/* ------------------------------------------------------------------ */

__attribute__((weak)) extern const dbt_config *dbt_get_config(dbt_ctx *ctx);
/* Weak so the interpreter also links standalone (no core): the adapter
 * then traps UNIMPLEMENTED and the standalone API is the surface. */
__attribute__((weak)) extern dbt_state *dbt_get_state(dbt_ctx *ctx);

/* Exclusive-monitor state must survive between single steps through the
 * adapter, but dbt_state has no field for it. Keep a small side table
 * keyed by ctx pointer. Not thread-safe for concurrent first use of
 * distinct contexts; per-context use from one thread is fine. */
#define ADAPTER_SLOTS 64
static struct {
    dbt_ctx *ctx;
    bool excl_valid;
    uint64_t excl_addr;
    unsigned excl_size;
    uint64_t insns;
} adapter_table[ADAPTER_SLOTS];

static dbt_trap_kind adapter_step(dbt_ctx *ctx)
{
    if (!dbt_get_config || !dbt_get_state) {
        /* Core absent or does not expose its config: cannot know the
         * guest memory window. Trap precisely rather than guess.
         * See dbt_interp.h. */
        if (dbt_get_state) {
            dbt_state *st = dbt_get_state(ctx);
            st->trap_kind = DBT_TRAP_UNIMPLEMENTED;
            st->trap_insn = 0;
        }
        return DBT_TRAP_UNIMPLEMENTED;
    }
    const dbt_config *cfg = dbt_get_config(ctx);
    interp_ctx c;
    if (cfg->system_mode) {
        interp_sys_init(&c, cfg->sys_callbacks, 0, 0);
    } else {
        interp_init(&c, cfg->guest_mem, cfg->guest_base, cfg->guest_size);
        c.wrap_mask = cfg->wrap_mask_memory;
    }
    c.st = *dbt_get_state(ctx);
    unsigned slot = ADAPTER_SLOTS;
    for (unsigned i = 0; i < ADAPTER_SLOTS; i++) {
        if (adapter_table[i].ctx == ctx) { slot = i; break; }
        if (!adapter_table[i].ctx && slot == ADAPTER_SLOTS) slot = i;
    }
    if (slot < ADAPTER_SLOTS) {
        c.excl_valid = adapter_table[slot].excl_valid;
        c.excl_addr = adapter_table[slot].excl_addr;
        c.excl_size = adapter_table[slot].excl_size;
        c.insns_executed = adapter_table[slot].insns;
    }
    dbt_trap_kind t = interp_step(&c);
    *dbt_get_state(ctx) = c.st;
    if (slot < ADAPTER_SLOTS) {
        adapter_table[slot].ctx = ctx;
        adapter_table[slot].excl_valid = c.excl_valid;
        adapter_table[slot].excl_addr = c.excl_addr;
        adapter_table[slot].excl_size = c.excl_size;
        adapter_table[slot].insns = c.insns_executed;
    }
    return t;
}

dbt_trap_kind dbt_interp_step(dbt_ctx *ctx)
{
    return adapter_step(ctx);
}

dbt_trap_kind dbt_interp_run(dbt_ctx *ctx, uint64_t budget_insns)
{
    uint64_t done = 0;
    for (;;) {
        if (budget_insns && done >= budget_insns) {
            if (dbt_get_state) {
                dbt_state *st = dbt_get_state(ctx);
                st->trap_kind = DBT_TRAP_BUDGET;
                st->trap_insn = 0;
            }
            return DBT_TRAP_BUDGET;
        }
        dbt_trap_kind t = adapter_step(ctx);
        if (t != DBT_TRAP_NONE) return t;
        done++;
    }
}

/* System-mode single step on an external dbt_state, for the DBT
 * dispatcher's slow path (device / page-crossing / faulting accesses
 * are interpreter-stepped precisely; see dbt_runtime.c). The DBT core
 * references this weakly so libdbt links without the interpreter;
 * system mode then traps UNIMPLEMENTED on such accesses instead of
 * misexecuting. */
dbt_trap_kind dbt_sys_interp_step(dbt_state *st,
                                  const dbt_sys_callbacks *cb,
                                  bool *excl_valid, uint64_t *excl_addr,
                                  unsigned *excl_size)
{
    interp_ctx c;
    interp_sys_init(&c, cb, 0, 0);
    c.st = *st;
    c.excl_valid = *excl_valid;
    c.excl_addr = *excl_addr;
    c.excl_size = *excl_size;
    dbt_trap_kind t = interp_step(&c);
    *st = c.st;
    *excl_valid = c.excl_valid;
    *excl_addr = c.excl_addr;
    *excl_size = c.excl_size;
    return t;
}
