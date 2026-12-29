/* (j) AT S1E1R / S1E0R -> PAR_EL1. Identity map: PAR PA field =
 * VA page; unmapped VA sets PAR.F. Expected: at ok / PASS */
#include "mmu_common.h"
void exc_handler(uint64_t vec, frame_t *f){ (void)f;
    puts_("unexpected exc vec="); putdec(vec); puts_("\nFAIL\n"); kexit(); }
void kmain(void){
    uart_init();
    mmu_identity_on();
    uint64_t par;
    __asm__ volatile("at s1e1r, %1; isb; mrs %0,PAR_EL1" : "=r"(par) : "r"(0x40012345ULL));
    if (par & 1) { puts_("FAIL at s1e1r fault bit\n"); return; }
    if ((par & 0x0000fffffffff000ULL) != 0x40012000ULL) {
        puts_("FAIL at pa="); puthex(par); puts_("\n"); return; }
    __asm__ volatile("at s1e1r, %1; isb; mrs %0,PAR_EL1" : "=r"(par) : "r"(0x1000000000ULL));
    if (!(par & 1)) { puts_("FAIL at unmapped no fault\n"); return; }
    __asm__ volatile("at s1e0r, %1; isb; mrs %0,PAR_EL1" : "=r"(par) : "r"(0x40012000ULL));
    if (!(par & 1)) { puts_("FAIL at s1e0r should fault (AP=00)\n"); return; }
    puts_("at ok\nPASS\n");
}
