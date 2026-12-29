/* (h) DAIF masking: timer fires while IRQ masked (no entry), then
 * unmask takes it. Also MRS/MSR DAIF round-trip. Expected:
 * masked ok / irq after unmask / PASS */
#include "common.h"
static volatile int irqs;
void exc_handler(uint64_t vec, frame_t *f){ (void)f;
    if (vec != 5) { puts_("unexpected vec\nFAIL\n"); kexit(); }
    uint32_t iar = rd32(GICC+0x00c);
    if ((iar & 0x3ff) == 27) { __asm__ volatile("msr CNTV_CTL_EL0, xzr"); irqs++; }
    wr32(GICC+0x010, iar);
}
void kmain(void){
    uart_init();
    wr32(GICD+0x000, 1);
    uint32_t w = rd32(GICD+0x418); wr32(GICD+0x418, (w & 0x00ffffff) | 0x80000000u);
    wr32(GICD+0x100, 1u<<27);
    wr32(GICC+0x004, 0xf0);
    wr32(GICC+0x000, 1);
    uint64_t daif; __asm__ volatile("mrs %0,DAIF":"=r"(daif));
    if ((daif & 0x80) == 0) { puts_("FAIL daif not masked at entry\n"); return; }
    uint64_t frq = mrs_cntfrq();
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(frq/100)); /* 10ms */
    __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(1ULL));
    uint64_t t0 = mrs_cntvct();
    while (mrs_cntvct() - t0 < frq/20) { }   /* 50ms masked */
    if (irqs != 0) { puts_("FAIL irq taken while masked\n"); return; }
    puts_("masked ok\n");
    __asm__ volatile("msr daifclr, #2");
    t0 = mrs_cntvct();
    while (!irqs && mrs_cntvct() - t0 < frq) { __asm__ volatile("wfi"); }
    if (!irqs) { puts_("FAIL no irq after unmask\n"); return; }
    puts_("irq after unmask\nPASS\n");
}
