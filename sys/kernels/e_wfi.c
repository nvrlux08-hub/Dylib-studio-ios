/* (e) WFI idle + timer IRQ wake (50 ms). Expected:
 * sleeping (wfi)
 * woke after ~50ms
 * PASS */
#include "common.h"
static volatile int woke;
void exc_handler(uint64_t vec, frame_t *f){
    (void)vec; (void)f;
    uint32_t iar = rd32(GICC+0x00c);
    if ((iar & 0x3ff) == 27) {
        __asm__ volatile("msr CNTV_CTL_EL0, xzr");
        woke = 1;
    }
    wr32(GICC+0x010, iar);
}
void kmain(void){
    uart_init();
    wr32(GICD+0x000, 1);
    uint32_t w = rd32(GICD+0x418); wr32(GICD+0x418, (w & 0x00ffffff) | 0x80000000u);
    wr32(GICD+0x100, 1u<<27);
    wr32(GICC+0x004, 0xf0);
    wr32(GICC+0x000, 1);
    uint64_t frq = mrs_cntfrq(), t0 = mrs_cntvct();
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(frq/20)); /* 50 ms */
    __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(1ULL));
    __asm__ volatile("msr daifclr, #2");
    puts_("sleeping (wfi)\n");
    while (!woke) __asm__ volatile("wfi");
    uint64_t ms = (mrs_cntvct() - t0) * 1000 / frq;
    puts_("woke after "); putdec(ms); puts_("ms\n");
    if (ms < 40 || ms > 5000) { puts_("FAIL timing\n"); return; }
    puts_("PASS\n");
}
