/* (a) hello UART. Expected:
 * hello from EL1
 * MIDR=0x... CNTFRQ=62500000 (qemu virt)
 * PASS */
#include "common.h"
void kmain(void){
    uart_init();
    puts_("hello from EL"); putdec(mrs_currentel()); puts_("\n");
    uint64_t midr; __asm__ volatile("mrs %0,MIDR_EL1":"=r"(midr));
    puts_("MIDR="); puthex(midr);
    puts_(" CNTFRQ="); putdec(mrs_cntfrq()); puts_("\nPASS\n");
}
