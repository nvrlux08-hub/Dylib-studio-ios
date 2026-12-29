/* (d) Generic timer (CNTV, PPI 27) + GICv2: 5 ticks at 10 ms. Expected:
 * tick 1 .. tick 5
 * PASS */
#include "common.h"
static volatile int ticks;
static void gic_init_ppi27(void){
    wr32(GICD+0x000, 1);                    /* GICD_CTLR enable */
    /* priority PPI27 = 0x80 (byte lane 3 of IPRIORITYR word at 0x418) */
    uint32_t w = rd32(GICD+0x418); wr32(GICD+0x418, (w & 0x00ffffff) | 0x80000000u);
    wr32(GICD+0x100, 1u<<27);               /* ISENABLER0 PPI27 */
    wr32(GICC+0x004, 0xf0);                 /* PMR */
    wr32(GICC+0x000, 1);                    /* GICC_CTLR enable */
}
void exc_handler(uint64_t vec, frame_t *f){
    (void)f;
    if (vec != 5) { puts_("unexpected vec\nFAIL\n"); kexit(); } /* currEL SPx IRQ */
    uint32_t iar = rd32(GICC+0x00c);
    if ((iar & 0x3ff) == 27) {
        ticks++;
        uint64_t frq = mrs_cntfrq();
        __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(frq/100));
        __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(1ULL));
    }
    wr32(GICC+0x010, iar);                  /* EOIR */
}
void kmain(void){
    uart_init(); gic_init_ppi27();
    uint64_t frq = mrs_cntfrq();
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(frq/100));
    __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(1ULL));
    __asm__ volatile("msr daifclr, #2");    /* unmask IRQ */
    int shown = 0;
    while (ticks < 5) {
        __asm__ volatile("wfi");
        while (shown < ticks) { shown++; puts_("tick "); putdec(shown); puts_("\n"); }
    }
    __asm__ volatile("msr CNTV_CTL_EL0, xzr");
    puts_("PASS\n");
}
