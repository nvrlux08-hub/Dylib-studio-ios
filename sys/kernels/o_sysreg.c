/* (o) Inline sysregs (final push): SP_EL0/SP_EL1/SPSel bank swap,
 * MSR DAIF masked + unmask-takes-IRQ, ELR/SPSR/ESR/FAR/VBAR/TTBR/
 * CONTEXTIDR/TPIDRRO round-trips, NZCV preserved across MRS SP_EL0.
 * Expected: sp banks ok / slot regs ok / irq after msr daif / PASS */
#include "common.h"
static volatile int irqs;
void exc_handler(uint64_t vec, frame_t *f){ (void)f;
    if (vec != 5) { puts_("unexpected vec\nFAIL\n"); kexit(); }
    uint32_t iar = rd32(GICC+0x00c);
    if ((iar & 0x3ff) == 27) { __asm__ volatile("msr CNTV_CTL_EL0, xzr"); irqs++; }
    wr32(GICC+0x010, iar);
}
#define MRS(reg) ({ uint64_t v; __asm__ volatile("mrs %0," reg : "=r"(v)); v; })
#define MSR(reg, v) __asm__ volatile("msr " reg ", %0" :: "r"((uint64_t)(v)))
static int fail(const char *what){ puts_("FAIL "); puts_(what); puts_("\n"); return 1; }
void kmain(void){
    uart_init();
    /* --- SP banks + SPSel swap (one asm block: no stack use) --- */
    uint64_t sp0, sp1, spsel, back, chk;
    __asm__ volatile(
        "mrs %[spsel], SPSel\n"
        "mov %[sp1], sp\n"              /* active bank SP_EL1 */
        "mov %[chk], sp\n"
        "cmp %[sp1], %[chk]\n"
        "b.eq 1f\n"
        "mov %[chk], #1\n"
        "b 8f\n"
        "1:"
        "ldr %[sp0], =0x40200000\n"
        "msr SP_EL0, %[sp0]\n"
        "mrs %[chk], SP_EL0\n"
        "cmp %[chk], %[sp0]\n"
        "b.eq 1f\n"
        "mov %[chk], #2\n"
        "b 8f\n"
        "1:"
        "msr SPSel, #0\n"               /* sp := SP_EL0 */
        "mov %[chk], sp\n"
        "cmp %[chk], %[sp0]\n"
        "b.eq 1f\n"
        "mov %[chk], #3\n"
        "b 8f\n"
        "1:"
        "mov %[chk], sp\n"              /* still SP_EL0 bank */
        "cmp %[chk], %[sp0]\n"
        "b.eq 1f\n"
        "mov %[chk], #4\n"
        "b 8f\n"
        "1:"
        "ldr %[chk], =0x40210000\n"
        "mov sp, %[chk]\n"              /* active bank (EL1t) */
        "mov %[back], sp\n"
        "cmp %[back], %[chk]\n"
        "b.eq 1f\n"
        "mov %[chk], #5\n"
        "b 8f\n"
        "1:"
        "msr SPSel, #1\n"               /* sp := SP_EL1 restored */
        "mov %[back], sp\n"
        "cmp %[back], %[sp1]\n"
        "b.eq 1f\n"
        "mov %[chk], #6\n"
        "b 8f\n"
        "1:"
        "mrs %[chk], SP_EL0\n"
        "ldr %[back], =0x40210000\n"
        "cmp %[chk], %[back]\n"
        "b.eq 1f\n"
        "mov %[chk], #7\n"
        "b 8f\n"
        "1:"
        "mov %[chk], #0\n"
        "b 8f\n"
        "8:\n"
        : [sp0]"=&r"(sp0), [sp1]"=&r"(sp1), [spsel]"=&r"(spsel),
          [back]"=&r"(back), [chk]"=&r"(chk)
        :: "cc");
    if (chk) { puts_("sp check "); putdec(chk); puts_("\n"); fail("sp banks"); return; }
    if (spsel != 1) { fail("spsel entry"); return; }
    puts_("sp banks ok\n");
    /* NZCV preserved across inline MRS SP_EL0 */
    uint64_t nz;
    __asm__ volatile("cmp xzr, xzr\n mrs %0, SP_EL0\n cset %0, eq"
                     : "=r"(nz) :: "cc");
    if (nz != 1) { fail("nzcv across mrs sp_el0"); return; }
    /* --- slot regs round-trip --- */
    uint64_t vbar = MRS("VBAR_EL1");
    MSR("VBAR_EL1", vbar | 0x7ff);
    if ((MRS("VBAR_EL1") & ~0x7ffULL) != vbar) { fail("vbar mask"); return; } /* qemu keeps low bits; hw RES0 */
    MSR("VBAR_EL1", vbar);
    uint64_t spsr = MRS("SPSR_EL1");
    MSR("SPSR_EL1", ~0ULL);
    if ((MRS("SPSR_EL1") & 0xf00003c5ULL) != 0xf00003c5ULL) {
        fail("spsr mask"); return;
    }
    MSR("SPSR_EL1", spsr);
    MSR("ELR_EL1", 0x40001234ULL);
    if (MRS("ELR_EL1") != 0x40001234ULL) { fail("elr"); return; }
    MSR("ESR_EL1", 0x96000045ULL);
    if (MRS("ESR_EL1") != 0x96000045ULL) { fail("esr"); return; }
    MSR("FAR_EL1", 0xdead0000ULL);
    if (MRS("FAR_EL1") != 0xdead0000ULL) { fail("far"); return; }
    MSR("TTBR0_EL1", 0x40200001ULL);
    if (MRS("TTBR0_EL1") != 0x40200001ULL) { fail("ttbr0"); return; }
    MSR("TTBR0_EL1", 0);
    MSR("CONTEXTIDR_EL1", 0x1234);
    if (MRS("CONTEXTIDR_EL1") != 0x1234) { fail("contextidr"); return; }
    MSR("TPIDRRO_EL0", 0xcafe);
    if (MRS("TPIDRRO_EL0") != 0xcafe) { fail("tpidrro"); return; }
    MSR("TPIDR_EL1", 0xbeef);
    if (MRS("TPIDR_EL1") != 0xbeef) { fail("tpidr_el1"); return; }
    if ((MRS("MPIDR_EL1") & 0xff) != 0) { fail("mpidr"); return; }
    if (MRS("SCTLR_EL1") & 1) { fail("sctlr mmu off"); return; }
    puts_("slot regs ok\n");
    /* --- MSR DAIF: masked write stays masked, unmask takes IRQ --- */
    wr32(GICD+0x000, 1);
    uint32_t w = rd32(GICD+0x418);
    wr32(GICD+0x418, (w & 0x00ffffff) | 0x80000000u);
    wr32(GICD+0x100, 1u<<27);
    wr32(GICC+0x004, 0xf0);
    wr32(GICC+0x000, 1);
    uint64_t frq = mrs_cntfrq();
    MSR("CNTV_TVAL_EL0", frq/100);
    MSR("CNTV_CTL_EL0", 1);
    MSR("DAIF", 0x3c0);                 /* DAIF=1111 masked */
    uint64_t t0 = mrs_cntvct();
    while (mrs_cntvct() - t0 < frq/20) { }
    if (irqs != 0) { fail("irq while msr-daif masked"); return; }
    if ((MRS("DAIF") & 0x3c0) != 0x3c0) { fail("daif readback"); return; }
    MSR("DAIF", 0);                     /* unmask: IRQ must arrive */
    t0 = mrs_cntvct();
    while (!irqs && mrs_cntvct() - t0 < frq) { __asm__ volatile("wfi"); }
    if (!irqs) { fail("no irq after msr daif unmask"); return; }
    puts_("irq after msr daif\nPASS\n");
}
