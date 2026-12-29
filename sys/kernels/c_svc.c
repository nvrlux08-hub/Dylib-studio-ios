/* (c) Exception vectors + SVC from EL0 user task. Expected:
 * dropping to EL0
 * svc imm=66 from EL0
 * svc imm=67 from EL0
 * user got 4242
 * svc imm=0 exit
 * PASS */
#include "common.h"
void exc_handler(uint64_t vec, frame_t *f){
    uint64_t esr; __asm__ volatile("mrs %0,ESR_EL1":"=r"(esr));
    unsigned ec = esr >> 26, imm = esr & 0xffff;
    if (vec == 8 && ec == 0x15) {           /* lower-EL sync, SVC A64 */
        puts_("svc imm="); putdec(imm);
        puts_(" from EL"); putdec((f->spsr >> 2) & 3); puts_("\n");
        if (imm == 0) { puts_("PASS\n"); kexit(); }
        if (imm == 67) { puts_("user got "); putdec(f->x[1]); puts_("\n"); return; }
        f->x[0] = 4242;                     /* return value; ELR already past SVC */
        return;
    }
    puts_("unexpected exc vec="); putdec(vec); puts_(" ESR="); puthex(esr);
    puts_("\nFAIL\n"); kexit();
}
static void user_task(void){
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("svc #66" : "=r"(x0));
    /* EL0 cannot touch UART in a real system (MMU off here, honour system):
     * report via a second SVC carrying the value in x1. */
    register uint64_t x1 __asm__("x1") = x0;
    __asm__ volatile("svc #67" :: "r"(x1));
    __asm__ volatile("svc #0");
    for (;;) { }
}
void kmain(void){
    uart_init();
    puts_("dropping to EL0\n");
    __asm__ volatile(
        "msr SP_EL0, %0\n"
        "msr ELR_EL1, %1\n"
        "msr SPSR_EL1, xzr\n"   /* EL0t, DAIF clear */
        "eret" :: "r"(0x400f0000ULL), "r"((uint64_t)user_task));
    __builtin_unreachable();
}
