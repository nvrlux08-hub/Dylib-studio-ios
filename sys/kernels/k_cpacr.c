/* (k) CPACR_EL1 FPEN trap: FPEN=0 -> FP insn traps EC=0x07;
 * handler enables FPEN=3, retries, FP works. Expected:
 * fp trap ok / fp ok / PASS */
#include "common.h"
static volatile int trapped;
void exc_handler(uint64_t vec, frame_t *f){
    uint64_t esr; __asm__ volatile("mrs %0,ESR_EL1":"=r"(esr));
    if ((esr >> 26) == 0x07 && !trapped) {
        trapped = 1;
        puts_("fp trap ok\n");
        __asm__ volatile("msr CPACR_EL1, %0; isb" :: "r"(3ULL << 20));
        return; /* retry faulting insn */
    }
    (void)vec; (void)f;
    puts_("unexpected ESR="); puthex(esr); puts_("\nFAIL\n"); kexit();
}
void kmain(void){
    uart_init();
    __asm__ volatile("msr CPACR_EL1, xzr; isb");   /* FPEN=0 */
    uint64_t bits;
    __asm__ volatile(".inst 0x1e6f1000\n .inst 0x9e660009\n mov %0, x9" : "=r"(bits) :: "x9");
    if (!trapped) { puts_("FAIL no fp trap\n"); return; }
    if (bits != 0x3ff8000000000000ULL) { puts_("FAIL fp value\n"); return; }
    puts_("fp ok\nPASS\n");
}
