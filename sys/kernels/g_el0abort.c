/* (g) EL0 data abort: user code copied to its own 2MiB block
 * (AP=01, EL0 RW+exec; AP[1]=1 implies PXN so kernel text must stay
 * AP=00), load from an EL1-only block faults EC=0x24; handler
 * redirects ELR to a stub that SVCs out. Expected:
 * el0 abort esr=0x9200000e far=0x40600000 / PASS */
#include "mmu_common.h"
static void user_stub(void){ __asm__ volatile("svc #0"); for(;;){} }
static void user_task(void){
    volatile uint64_t v = *(volatile uint64_t*)0x40600000ULL; /* faults */
    (void)v;
    __asm__ volatile("svc #1"); for(;;){}
}
#define USER_BASE 0x40400000ULL
static uint64_t stub_va;
void exc_handler(uint64_t vec, frame_t *f){
    uint64_t esr, far;
    __asm__ volatile("mrs %0,ESR_EL1":"=r"(esr));
    __asm__ volatile("mrs %0,FAR_EL1":"=r"(far));
    unsigned ec = esr >> 26;
    if (vec == 8 && ec == 0x15 && (esr & 0xffff) == 0) { puts_("PASS\n"); kexit(); }
    if (vec == 8 && ec == 0x24) {
        puts_("el0 abort esr="); puthex(esr); puts_(" far="); puthex(far); puts_("\n");
        f->elr = stub_va;
        return;
    }
    puts_("unexpected exc vec="); putdec(vec); puts_(" ESR="); puthex(esr);
    puts_("\nFAIL\n"); kexit();
}
void kmain(void){
    uart_init();
    /* copy user code (position-independent) to its block pre-MMU */
    uint32_t *dst = (uint32_t*)USER_BASE;
    uint32_t *src = (uint32_t*)(uint64_t)user_task;
    for (int i = 0; i < 64; i++) dst[i] = src[i];
    uint32_t *sdst = (uint32_t*)(USER_BASE + 0x1000);
    uint32_t *ssrc = (uint32_t*)(uint64_t)user_stub;
    for (int i = 0; i < 16; i++) sdst[i] = ssrc[i];
    stub_va = USER_BASE + 0x1000;
    mmu_identity_on();
    mc_l2[2] |= 1ULL << 6;  /* VA 0x40400000 block AP=01: EL0 RW+exec */
    __asm__ volatile("dsb ish; tlbi vmalle1; dsb ish; isb");
    puts_("dropping to EL0 (EL1-only pages)\n");
    __asm__ volatile(
        "msr SP_EL0, %0\n"
        "msr ELR_EL1, %1\n"
        "msr SPSR_EL1, xzr\n"
        "eret" :: "r"(USER_BASE + 0xf0000), "r"(USER_BASE));
    __builtin_unreachable();
}
