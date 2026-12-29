/* n_excl: EL0 LDXR/STXR on a read-only (COW) page must raise a
 * data abort so the kernel can make it writable, not silently
 * report monitor failure (musl lock spin, Linux /init Phase 5).
 * Handler flips the alias block AP=11 (user RO) to AP=01 (user RW)
 * and returns to the STXR; the retry loop then succeeds. */
#include "common.h"
#include "mmu_common.h"
static volatile int aborts;
void exc_handler(uint64_t vec, frame_t *f){
    uint64_t esr; __asm__ volatile("mrs %0,ESR_EL1":"=r"(esr));
    unsigned ec = esr >> 26, imm = esr & 0xffff;
    if (vec == 8 && ec == 0x24) { /* EL0 data abort: COW fixup */
        aborts++;
        mc_l2[2] = MC_BLK(0x40000000ULL, 0) | (1ULL << 6);
        __asm__ volatile("dsb ish; tlbi vmalle1; dsb ish; isb");
        return; /* retry STXR */
    }
    if (vec == 8 && ec == 0x15 && imm == 0) {
        puts_("aborts="); putdec(aborts); puts_(" st="); putdec(f->x[0]);
        puts_(" lock="); putdec(*(volatile uint32_t *)0x40010000ULL);
        puts_("\nn_excl PASS\n"); kexit();
    }
    puts_("unexpected vec="); putdec(vec); puts_(" ESR="); puthex(esr);
    puts_("\nFAIL\n"); kexit();
}
__attribute__((naked)) static void user_task(void){
    __asm__ volatile(
        "ldr x1, =0x40410000\n"
        "mov w3, #0\n"
        "1: ldxr w0, [x1]\n"
        "cmp w0, w3\n"
        "b.ne 2f\n"
        "add w2, w0, #1\n"
        "stxr w0, w2, [x1]\n"
        "cbnz w0, 1b\n"
        "2: svc #0\n"
        "b 2b\n");
}
void kmain(void){
    uart_init();
    mmu_identity_on();
    mc_l2[2] = MC_BLK(0x40000000ULL, 0) | (3ULL << 6); /* AP=11 user RO */
    __asm__ volatile("dsb ish; tlbi vmalle1; dsb ish; isb");
    *(volatile uint32_t *)0x40010000ULL = 0;
    uint64_t uentry = 0x40400000ULL + ((uint64_t)user_task - 0x40000000ULL);
    puts_("n_excl start\n");
    __asm__ volatile(
        "msr SP_EL0, %0\n"
        "msr ELR_EL1, %1\n"
        "msr SPSR_EL1, xzr\n"
        "eret" :: "r"(0x404f0000ULL), "r"(uentry));
    __builtin_unreachable();
}
