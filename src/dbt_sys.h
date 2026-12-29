/* LazyDBT Phase 4 system mode: shared EL1 semantics.
 *
 * One implementation, two consumers (SYS_DESIGN.md section 7 item 5,
 * INTERP_SYS.md section 1): the DBT runtime slow path and the reference
 * interpreter oracle both call into dbt_sys.c for the stage-1 walker,
 * exception entry/ERET, sysreg/TLBI/AT/DC dispatch and PSCI, so the two
 * cannot drift. The DBT adds only the software TLB + block cache on top;
 * the interpreter walks on every access (a TLB that always misses).
 *
 * Scope, honestly: EL0+EL1, 4K granule, stage-1 only. Phase 5 adds
 * multicore embedder hooks (PSCI CPU_ON/OFF, TLBI/SMC broadcast,
 * WFE/SEV event register, per-vCPU MPIDR); the core stays one
 * dbt_ctx per vCPU on its own host thread (see DESIGN.md Phase 5).
 * EL2/EL3 are trapped surfaces (HVC = PSCI, SMC = embedder trap).
 * ID registers advertise exactly this (see dbt_sys.c table): no
 * SVE/SME/MTE/PAC/BTI/PAN/UAO, GICv2 MMIO (no ICC sysregs), ASID16,
 * 40-bit PA, HA/HD, LSE atomics, CRC32, AES/SHA1/SHA256/SHA512/SHA3,
 * dot-product, FCMA, BF16, I8MM, RCPC2, JSCVT, FRINTTS.
 */
#ifndef LAZYDBT_SYS_H
#define LAZYDBT_SYS_H

#include "dbt.h"

/* Invalidation hooks: TLBI / sysreg writes must flush the DBT's TLB
 * and block cache; the interpreter has neither and passes NULL hooks
 * (TLBI is then a correct no-op). kind: */
enum {
    DBT_SYS_INV_ALL = 0,     /* TLB + all blocks */
    DBT_SYS_INV_VA_ASID,     /* va + asid (also global entries for va) */
    DBT_SYS_INV_ASID,        /* all entries/blocks for asid */
    DBT_SYS_INV_VA_ALL,      /* va, every ASID */
    DBT_SYS_INV_TLB_ALL,     /* TLB only (MAIR/TCR-class writes also
                                flush blocks via INV_ALL by caller) */
    DBT_SYS_INV_SMC_PA,      /* Phase 5: va = PA stored to, asid = len;
                                peer SMC invalidation by PA page */
    DBT_SYS_INV_ALL_LOCAL,   /* flush-all, this vCPU only (SCTLR/TCR/
                                CPACR/CNTKCTL writes: peer state is
                                its own, no broadcast) */
    DBT_SYS_INV_VMALLE1,     /* iter7: TLBI VMALLE1/ALLE1/range:
                                TLB all + non-global blocks only.
                                TTBR1 global blocks survive: their
                                VA->code identity is ASID-free and
                                code changes still arrive via SMC-
                                by-PA / IC IVAU page invalidation.
                                Flush-all here retranslated the
                                whole kernel working set 41x in
                                boot13. IC IALLU stays INV_ALL. */
};
typedef struct dbt_sys_hooks {
    void *opaque;
    void (*invalidate)(void *opaque, int kind, uint64_t va, uint64_t asid);
    /* DSB executed (appended, LazyVM v0.3 lane B): the DBT
     * runtime flushes its DSB-deferred cross-vCPU broadcast
     * queue here, so peer invalidation is applied before the
     * guest resumes past the DSB -- the architected completion
     * point for TLB/IC maintenance. May be NULL (interpreter
     * oracle: no TLB/block cache and no broadcast queue, so
     * there is nothing to flush). Called with st->pc already
     * advanced past the DSB. */
    void (*barrier)(void *opaque, uint32_t insn);
} dbt_sys_hooks;

/* DSB (any option/shareability) encoding predicate, shared by
 * the emitter's inline pending check and dbt_sys.c's barrier
 * dispatch so they cannot drift. Flushing deferred broadcasts
 * on every DSB variant (incl. NSH/ISHST, which do not by
 * themselves complete inner-shareable maintenance) is earlier
 * than required and therefore architecturally safe; DMB/ISB/
 * CLREX deliberately do not flush. */
static inline bool dbt_sys_is_dsb(uint32_t insn)
{
    return (insn & 0xFFFFF0FFu) == 0xD503309Fu;
}

/* ID register values advertised in system mode (shared by the
 * dbt_sys.c dispatcher and the emitter's inline MRS constants so
 * they cannot drift). */
#define DBT_ID_MIDR  0x410FD080ull
#define DBT_ID_PFR0  ((1ull << 56) | (1ull << 60) | 0x11ull)
#define DBT_ID_PFR1  0ull
/* MMFR0 granules (verified vs ARM ARM DDI0601 ID_AA64MMFR0_EL1
 * and qemu-system -cpu max/a72/a53/n1 ID dumps, 2026-12-23):
 * TGran4[31:28]=0 supported, TGran64[27:24]=0xF not supported,
 * TGran16[23:20]=0 NOT supported -- TGran16 uses the inverted
 * encoding (0=absent, 1=supported, 2=supported+LPA2), unlike
 * TGran4/64; do not "fix" it to 0xF, that is reserved. The
 * stage-2 fields TGran16_2/64_2/4_2 [43:32] are 0, the architected
 * value when EL2 is not implemented. ASIDBits[7:4]=2 (16-bit),
 * PARange[3:0]=2 (40-bit). Walker is 4K-only: honest. */
#define DBT_ID_MMFR0 ((0xFull << 24) | (2ull << 4) | 2ull)
#define DBT_ID_MMFR1 2ull
/* MMFR2: LSM[11:8]=1 -- SCTLR_EL1.LSMAOE/nTLSMD (bits 28/29)
 * supported (RES1 at reset, writable-stored in dbt_sys.c). LSM is
 * not FEAT_LSE2: unaligned single-copy atomicity is AT[35:32],
 * here 0 = not advertised, so guests must not rely on unaligned
 * LSE atomics. Both paths are in fact permissive (DBT re-emits to
 * a host with LSE2; the interpreter byte-chunks under its atomic
 * lock when SCTLR.A=0), i.e. more permissive than advertised,
 * never less; a guest expecting an alignment fault on unaligned
 * atomics with A=0 will not get one. Host dependency as with
 * LSE/CRC32 generally (COVERAGE.md runtime notes). */
#define DBT_ID_MMFR2 (1ull << 8)
/* ISAR0 fields: AES2 SHA1 SHA2 CRC32 Atomic2(LSE) TME0 (not
 * implemented, must stay 0) RDM SHA3 SM3=0 SM4=0 DP FHM.
 * Note [47:44]=DP and [51:48]=FHM, both implemented; SM4 is
 * [43:40] and already 0. */
#define DBT_ID_ISAR0 ((2ull << 4) | (1ull << 8) | (1ull << 12) | \
                      (1ull << 16) | (2ull << 20) | \
                      (1ull << 28) | (1ull << 32) | (1ull << 44) | \
                      (1ull << 48))
#define DBT_ID_ISAR1 (1ull | (1ull << 12) | (1ull << 16) | \
                      (2ull << 20) | (1ull << 32) | (1ull << 44) | \
                      (1ull << 52))
#define DBT_ID_CTR   0xB444C004ull
#define DBT_ID_DCZID 4ull

/* Reset architectural state to EL1h boot state (see dbt_sys_reset). */
void dbt_sys_reset_state(dbt_state *st, uint64_t pc, uint64_t x0_dtb);
/* As above with vCPU identity (MPIDR Aff0); event register cleared. */
void dbt_sys_reset_state_cpu(dbt_state *st, uint64_t pc, uint64_t x0,
                             unsigned cpu_id);

/* Current ASID (TCR_EL1.A1 selects TTBR0/TTBR1 as the source). */
uint64_t dbt_sys_current_asid(const dbt_state *st);
/* Block/TLB class key for a VA under current state: EL in bit 0,
 * ASID above it; TTBR1-regime VAs are global (ASID = 0x10000) so
 * kernel text survives context switches in the block cache. The TLB
 * deliberately keys on (EL, current ASID) even for TTBR1 pages (see
 * dbt_runtime.c) — this helper is for block keying. */
uint64_t dbt_sys_block_class(const dbt_state *st, uint64_t va);
uint64_t dbt_sys_tlb_class(const dbt_state *st);

/* Sync active SP into its bank field (call before bank switches and
 * SP_ELx accesses). */
void dbt_sys_sync_sp(dbt_state *st);

/* Exception kinds for dbt_sys_exception_entry. */
enum { DBT_SYS_EXC_SYNC = 0, DBT_SYS_EXC_IRQ = 1,
       DBT_SYS_EXC_FIQ = 2, DBT_SYS_EXC_SERROR = 3 };
/* Single exception-entry path (SYS_DESIGN.md section 1): ELR/SPSR/ESR/
 * FAR, DAIF masked, EL1h, SP bank swap, PC = VBAR + offset.
 * return_pc is ELR_EL1 (faulting insn, next insn, or interrupted pc
 * per the EC table in dbt_sys.c callers). */
void dbt_sys_exception_entry(dbt_state *st, int kind, uint32_t ec,
                             uint32_t iss, uint64_t far,
                             uint64_t return_pc);
/* ERET: restore PSTATE/SP bank from SPSR_EL1, PC = ELR_EL1.
 * Returns false (state unchanged) if SPSR encodes EL2/EL3. */
bool dbt_sys_eret(dbt_state *st);

/* Stage-1 walker. access: */
enum { DBT_SYS_ACC_READ = 0, DBT_SYS_ACC_WRITE = 1, DBT_SYS_ACC_EXEC = 2 };
/* Walk result flags (also the software-TLB entry flag bits). */
#define DBT_SYS_PF_WRITABLE 0x1u
#define DBT_SYS_PF_USER     0x2u  /* EL0-accessible (AP[1]) */
#define DBT_SYS_PF_DEVICE   0x4u  /* MAIR Device (or MMU-off non-RAM) */
#define DBT_SYS_PF_EXEC     0x8u  /* executable at the walked EL */
#define DBT_SYS_PF_GLOBAL   0x10u /* nG = 0 */
typedef struct dbt_sys_walk_result {
    bool ok;
    uint64_t pa;          /* physical address (valid when ok) */
    uint32_t flags;       /* DBT_SYS_PF_* (valid when ok) */
    uint32_t dfsc;        /* fault status code (valid when !ok) */
    bool s1ptw;           /* fault on a page-table walk access */
} dbt_sys_walk_result;
/* Translate va for access at el. Handles MMU-off (PA = VA), TBI,
 * EPD, AP/XN/AF, HA/HD descriptor updates (written back through the
 * bus), MAIR device-ness. Pure over guest memory via bus callbacks;
 * fills no TLB (the DBT caller does). */
dbt_sys_walk_result dbt_sys_walk(dbt_state *st,
                                 const dbt_sys_callbacks *cb,
                                 uint64_t va, int access, unsigned el);

/* Raise a data/instruction abort for a failed access at insn_pc.
 * Sets state.pc to the vector. */
void dbt_sys_data_abort(dbt_state *st, uint64_t va, bool write,
                        uint32_t dfsc, bool s1ptw, uint64_t insn_pc);
void dbt_sys_insn_abort(dbt_state *st, uint64_t va, uint32_t ifsc,
                        bool s1ptw, uint64_t insn_pc);

/* Guest memory access through translation (interpreter seam + DC ZVA
 * + fetch). n bytes at va; device pages are accessed as single
 * naturally-sized bus accesses (never byte-looped: PL011 DR has side
 * effects), RAM may be chunked at page boundaries. align is the
 * required natural alignment in bytes (0 = none beyond device rules);
 * SCTLR_EL1.A is honoured when align > 1. On fault the abort is
 * raised (state.pc = vector) and false returned; no partial write is
 * performed for a faulting first chunk, later chunks of a multi-page
 * access may have completed (architecturally permitted for the
 * structure/pair forms that can cross pages; single accesses never
 * cross in a way that matters — they are checked whole first when
 * they fit in one page, which is the norm).
 * is_store_pa reporting: st->sys.last_store_* updated on writes. */
bool dbt_sys_mem_access(dbt_state *st, const dbt_sys_callbacks *cb,
                        uint64_t va, unsigned n, bool write,
                        uint8_t *buf, unsigned align, uint64_t insn_pc,
                        bool unprivileged);
/* Fetch one instruction at st->pc (exec translation + PC alignment).
 * On fault the abort is raised and false returned. */
bool dbt_sys_fetch(dbt_state *st, const dbt_sys_callbacks *cb,
                   uint32_t *insn_out);

/* Handle one system/exception instruction (SVC/HVC/SMC/BRK/HLT, ERET,
 * MRS/MSR/SYS incl. TLBI/AT/DC/IC, HINT incl. WFI/WFE, barriers,
 * MSR-immediate PSTATE, undefined encodings routed here by callers).
 * Sets st->pc to the next pc or the exception vector. Returns
 * DBT_TRAP_NONE when execution continues in the guest (including
 * exceptions taken), or an embedder trap kind (WFI/HLT/SMC/SYS_OFF/
 * SYS_RESET) with st->pc precise. */
dbt_trap_kind dbt_sys_handle_insn(dbt_state *st,
                                  const dbt_sys_callbacks *cb,
                                  const dbt_sys_hooks *hooks,
                                  uint32_t insn, uint64_t pc);

/* Poll IRQ/FIQ lines and take the exception if pending and unmasked.
 * Returns true if an exception was taken (st->pc = vector). The
 * interrupted pc is st->pc. Call at block boundaries, after ERET and
 * after DAIF unmasking (the DBT dispatcher does all three by checking
 * before every dispatch). */
bool dbt_sys_poll_irq(dbt_state *st, const dbt_sys_callbacks *cb);

/* FP/SIMD trap state (CPACR_EL1.FPEN at current EL) and the encoding
 * classifier both consumers use for EC 0x07. */
bool dbt_sys_fp_trapped(const dbt_state *st);
bool dbt_sys_is_fp_insn(uint32_t insn);
void dbt_sys_fp_trap(dbt_state *st, uint64_t pc);

#endif
