#include "common.h"
void uart_init(void){
    wr32(UART0+0x030, 0);            /* CR: disable */
    wr32(UART0+0x024, 13);           /* IBRD (baud ignored by model/QEMU) */
    wr32(UART0+0x028, 1);            /* FBRD */
    wr32(UART0+0x02c, 0x70);         /* LCR_H: 8n1, FIFOs on */
    wr32(UART0+0x038, 0);            /* IMSC: no interrupts */
    wr32(UART0+0x044, 0x7ff);        /* ICR: clear */
    wr32(UART0+0x030, 0x301);        /* CR: UARTEN|TXE|RXE */
}
void putc_(char c){
    while (rd32(UART0+0x018) & (1u<<5)) { }  /* FR.TXFF */
    wr32(UART0, (uint8_t)c);
}
void puts_(const char *s){ while (*s) putc_(*s++); }
void puthex(uint64_t v){
    puts_("0x");
    for (int i = 60; i >= 0; i -= 4) {
        unsigned d = (v >> i) & 0xf;
        putc_(d < 10 ? '0'+d : 'a'+d-10);
    }
}
void putdec(uint64_t v){
    char buf[21]; int i = 0;
    if (!v) { putc_('0'); return; }
    while (v) { buf[i++] = '0' + v % 10; v /= 10; }
    while (i) putc_(buf[--i]);
}
void kexit(void){
    /* ARM semihosting SYS_EXIT; under LazyDBT this HLT is the exit trap. */
    register uint64_t x0 __asm__("x0") = 0x18;
    register uint64_t x1 __asm__("x1") = 0x20026; /* ADP_Stopped_ApplicationExit */
    __asm__ volatile("hlt #0xf000" :: "r"(x0), "r"(x1));
    for (;;) __asm__ volatile("wfi");
}
/* Default handler: report and halt. Kernels override by defining their
 * own exc_handler (this one is weak). */
__attribute__((weak)) void exc_handler(uint64_t vec, frame_t *f){
    uint64_t esr, far;
    __asm__ volatile("mrs %0,ESR_EL1":"=r"(esr));
    __asm__ volatile("mrs %0,FAR_EL1":"=r"(far));
    puts_("\nEXC vec="); putdec(vec);
    puts_(" ESR="); puthex(esr);
    puts_(" FAR="); puthex(far);
    puts_(" ELR="); puthex(f->elr); puts_("\nFAIL\n");
    kexit();
}

__attribute__((weak)) void kmain_secondary(uint64_t ctx){
    (void)ctx;
    for (;;) __asm__ volatile("wfi");
}
