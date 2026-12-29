/* Identity-map helper for extra kernels: TTBR0, 4K granule, 2MiB
 * blocks, device below RAM, normal WB in RAM (b_mmu pattern). */
#ifndef MMU_COMMON_H
#define MMU_COMMON_H
#include "common.h"
static uint64_t mc_l0[512] __attribute__((aligned(4096)));
static uint64_t mc_l1[512] __attribute__((aligned(4096)));
static uint64_t mc_l2dev[512] __attribute__((aligned(4096)));
static uint64_t mc_l2[512] __attribute__((aligned(4096)));
#define MC_BLK(pa, attr) ((pa) | ((uint64_t)(attr) << 2) | (1ULL<<10) | (3ULL<<8) | 1ULL)
static void mmu_identity_on(void){
    mc_l0[0] = (uint64_t)mc_l1 | 3;
    mc_l1[0] = (uint64_t)mc_l2dev | 3;
    mc_l1[1] = (uint64_t)mc_l2 | 3;
    for (int i = 0; i < 512; i++) {
        mc_l2dev[i] = MC_BLK((uint64_t)i << 21, 1);
        mc_l2[i] = MC_BLK(0x40000000ULL + ((uint64_t)i << 21), 0);
    }
    __asm__ volatile("msr MAIR_EL1, %0" :: "r"(0x04ffULL));
    uint64_t tcr = 16 | (1ULL<<8) | (1ULL<<10) | (3ULL<<12)
                 | (16ULL<<16) | (1ULL<<24) | (1ULL<<26) | (3ULL<<28) | (2ULL<<30)
                 | (2ULL<<32);
    __asm__ volatile("msr TCR_EL1, %0" :: "r"(tcr));
    __asm__ volatile("msr TTBR0_EL1, %0" :: "r"((uint64_t)mc_l0));
    __asm__ volatile("msr TTBR1_EL1, xzr");
    __asm__ volatile("dsb ish; tlbi vmalle1; dsb ish; isb");
    uint64_t sctlr; __asm__ volatile("mrs %0,SCTLR_EL1":"=r"(sctlr));
    sctlr |= 1 | (1<<2) | (1<<12);
    __asm__ volatile("msr SCTLR_EL1, %0; isb" :: "r"(sctlr));
}
/* Secondary CPU: same tables (built by primary), own sysregs. */
static void mmu_on_secondary(void){
    __asm__ volatile("msr MAIR_EL1, %0" :: "r"(0x04ffULL));
    uint64_t tcr = 16 | (1ULL<<8) | (1ULL<<10) | (3ULL<<12)
                 | (16ULL<<16) | (1ULL<<24) | (1ULL<<26) | (3ULL<<28) | (2ULL<<30)
                 | (2ULL<<32);
    __asm__ volatile("msr TCR_EL1, %0" :: "r"(tcr));
    __asm__ volatile("msr TTBR0_EL1, %0" :: "r"((uint64_t)mc_l0));
    __asm__ volatile("msr TTBR1_EL1, xzr");
    __asm__ volatile("dsb ish; tlbi vmalle1; dsb ish; isb");
    uint64_t sctlr; __asm__ volatile("mrs %0,SCTLR_EL1":"=r"(sctlr));
    sctlr |= 1 | (1<<2) | (1<<12);
    __asm__ volatile("msr SCTLR_EL1, %0; isb" :: "r"(sctlr));
}
#endif
