/* (b) MMU: identity map (TTBR0) + high map (TTBR1, 0xffff0000_40000000),
 * 4K granule, 2MiB blocks. Then deliberate translation fault; handler
 * prints ESR/FAR, skips the load, kernel finishes. Expected:
 * mmu on, high alias read/write ok
 * fault ESR=0x0000000096000005 FAR=0x0000001000000000 (EC=0x25 data abort,
 *   DFSC=0x05 translation fault level 1; ISS details may vary in WnR etc)
 * PASS */
#include "common.h"
static uint64_t l0[512] __attribute__((aligned(4096)));
static uint64_t l1[512] __attribute__((aligned(4096)));
static uint64_t l2dev[512] __attribute__((aligned(4096)));
static uint64_t l2[512] __attribute__((aligned(4096)));
static uint64_t l0h[512] __attribute__((aligned(4096)));
static uint64_t l1h[512] __attribute__((aligned(4096)));
static uint64_t l2h[512] __attribute__((aligned(4096)));
static volatile uint64_t probe_var = 0x1234;
static int fault_seen;
void exc_handler(uint64_t vec, frame_t *f){
    uint64_t esr, far;
    __asm__ volatile("mrs %0,ESR_EL1":"=r"(esr));
    __asm__ volatile("mrs %0,FAR_EL1":"=r"(far));
    puts_("fault vec="); putdec(vec);
    puts_(" ESR="); puthex(esr);
    puts_(" FAR="); puthex(far); puts_("\n");
    fault_seen = 1;
    f->elr += 4; /* skip faulting load */
}
#define BLK(pa, attr) ((pa) | ((uint64_t)(attr) << 2) | (1ULL<<10) | (3ULL<<8) | 1ULL)
void kmain(void){
    uart_init();
    /* identity: L0[0]->L1[0]->L2, 2MiB blocks; device below RAM, normal in RAM */
    l0[0] = (uint64_t)l1 | 3;
    l1[0] = (uint64_t)l2dev | 3;   /* VA 0..1GiB: devices */
    l1[1] = (uint64_t)l2 | 3;      /* VA 1..2GiB: RAM at 0x40000000 */
    for (int i = 0; i < 512; i++) {
        l2dev[i] = BLK((uint64_t)i << 21, 1);
        l2[i] = BLK(0x40000000ULL + ((uint64_t)i << 21), 0);
    }
    /* high: 0xffff000040000000 -> PA 0x40000000 */
    l0h[0] = (uint64_t)l1h | 3;
    l1h[1] = (uint64_t)l2h | 3;      /* VA offset 0x40000000: L1 index 1 */
    for (int i = 0; i < 512; i++)
        l2h[i] = BLK(0x40000000ULL + ((uint64_t)i << 21), 0);
    __asm__ volatile("msr MAIR_EL1, %0" :: "r"(0x04ffULL)); /* attr0 normal WB, attr1 device nGnRE */
    uint64_t tcr = 16 | (1ULL<<8) | (1ULL<<10) | (3ULL<<12)          /* T0SZ=16, WB, inner-shareable, TG0=4K */
                 | (16ULL<<16) | (1ULL<<24) | (1ULL<<26) | (3ULL<<28) | (2ULL<<30) /* T1SZ=16, TG1=4K */
                 | (2ULL<<32);                                        /* IPS=40-bit PA */
    __asm__ volatile("msr TCR_EL1, %0" :: "r"(tcr));
    __asm__ volatile("msr TTBR0_EL1, %0" :: "r"((uint64_t)l0));
    __asm__ volatile("msr TTBR1_EL1, %0" :: "r"((uint64_t)l0h));
    __asm__ volatile("dsb ish; tlbi vmalle1; dsb ish; isb");
    uint64_t sctlr; __asm__ volatile("mrs %0,SCTLR_EL1":"=r"(sctlr));
    sctlr |= 1 | (1<<2) | (1<<12);    /* M | C | I */
    __asm__ volatile("msr SCTLR_EL1, %0; isb" :: "r"(sctlr));
    puts_("mmu on\n");
    volatile uint64_t *hi = (volatile uint64_t*)(0xffff000040000000ULL +
        ((uint64_t)&probe_var - 0x40000000ULL));
    if (*hi != 0x1234) { puts_("FAIL high read\n"); return; }
    *hi = 0x5678;
    if (probe_var != 0x5678) { puts_("FAIL high write\n"); return; }
    puts_("high alias read/write ok\n");
    volatile uint64_t v = *(volatile uint64_t*)0x0000001000000000ULL; /* unmapped */
    (void)v;
    if (!fault_seen) { puts_("FAIL no fault\n"); return; }
    puts_("PASS\n");
}
