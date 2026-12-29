/* (i) DC ZVA zeroes a 64B block (DCZID BS=4). Expected:
 * zva ok / PASS */
#include "common.h"
static uint8_t buf[256] __attribute__((aligned(64)));
void exc_handler(uint64_t vec, frame_t *f){ (void)f;
    puts_("unexpected exc vec="); putdec(vec); puts_("\nFAIL\n"); kexit(); }
void kmain(void){
    uart_init();
    for (int i = 0; i < 256; i++) buf[i] = 0x5a;
    uint64_t dczid; __asm__ volatile("mrs %0,DCZID_EL0":"=r"(dczid));
    if ((dczid & 0xf) != 4) { puts_("FAIL dczid bs\n"); return; }
    __asm__ volatile("dc zva, %0" :: "r"((uint64_t)(buf + 64)));
    for (int i = 0; i < 64; i++) if (buf[i] != 0x5a) { puts_("FAIL zva underflow\n"); return; }
    for (int i = 64; i < 128; i++) if (buf[i] != 0) { puts_("FAIL zva not zero\n"); return; }
    for (int i = 128; i < 256; i++) if (buf[i] != 0x5a) { puts_("FAIL zva overflow\n"); return; }
    puts_("zva ok\nPASS\n");
}
