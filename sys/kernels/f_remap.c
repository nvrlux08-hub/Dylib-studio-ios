/* (f) Remap a 2MiB block + TLBI VAE1IS: VA 0x40200000 first aliases
 * PA 0x40400000, then PA 0x40600000 after TLBI. Expected:
 * remap before ok / remap after ok / PASS */
#include "mmu_common.h"
void exc_handler(uint64_t vec, frame_t *f){ (void)f;
    puts_("unexpected exc vec="); putdec(vec); puts_("\nFAIL\n"); kexit(); }
void kmain(void){
    uart_init();
    *(volatile uint64_t*)0x40400000ULL = 0xAAAA;
    *(volatile uint64_t*)0x40600000ULL = 0xBBBB;
    mmu_identity_on();
    mc_l2[1] = MC_BLK(0x40400000ULL, 0);   /* VA 0x40200000 -> PA 0x40400000 */
    __asm__ volatile("dsb ish; tlbi vmalle1; dsb ish; isb");
    if (*(volatile uint64_t*)0x40200000ULL != 0xAAAA) { puts_("FAIL before\n"); return; }
    puts_("remap before ok\n");
    mc_l2[1] = MC_BLK(0x40600000ULL, 0);
    uint64_t va = 0x40200000ULL >> 12;
    __asm__ volatile("dsb ish; tlbi vae1is, %0; dsb ish; isb" :: "r"(va));
    if (*(volatile uint64_t*)0x40200000ULL != 0xBBBB) { puts_("FAIL after (stale TLB)\n"); return; }
    puts_("remap after ok\nPASS\n");
}
