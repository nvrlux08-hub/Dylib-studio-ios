/* l_smp: 2-vCPU SMP prototype test (Phase 5).
 * Primary: MMU identity + alias VA, PSCI CPU_ON secondary, IPI
 * ping-pong (SGI1/SGI2), shared counter via LSE LDADD + LDXR/STXR
 * from both CPUs (exact total), TLBI shootdown (remap alias VA,
 * tlbi vae1is, secondary must see new page), WFE/SEV handshakes,
 * CPU_OFF + AFFINITY_INFO, CPU_ON again, CPU_OFF.
 * Run: sysrun --smp 2 (interp x86 threads / DBT aarch64 threads)
 * or qemu-system -smp 2. */
#include "common.h"
#include "mmu_common.h"

#define DR(off) (*(volatile uint32_t *)(GICD + (off)))
#define CR(off) (*(volatile uint32_t *)(GICC + (off)))
#define ALIAS_VA 0x40200000ULL
#define PAGE_A   0x40400000ULL
#define PAGE_B   0x40600000ULL

static volatile uint64_t shared_counter;
static volatile uint32_t secondary_online, secondary_done;
static volatile uint32_t pong_count, ping_ack;
static volatile uint32_t shoot_req, shoot_done;
static volatile uint64_t shoot_val;
static volatile uint32_t off_req, boot_count, rebooted;
static volatile uint64_t ctx_seen;

static uint64_t psci(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3){
    register uint64_t x0 __asm__("x0") = fn;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3)
                     : "memory");
    return x0;
}
#define PSCI_CPU_ON 0xC4000003ULL
#define PSCI_CPU_OFF 0x84000002ULL
#define PSCI_AFFINITY 0xC4000004ULL

static void send_sgi(unsigned id, unsigned target_mask){
    DR(0xF00) = (target_mask << 16) | id; /* SGIR list filter */
}
static void sev(void){ __asm__ volatile("sev" ::: "memory"); }
static void wfe(void){ __asm__ volatile("wfe" ::: "memory"); }
static void dmb(void){ __asm__ volatile("dmb ish" ::: "memory"); }

void exc_handler(uint64_t vec, frame_t *f){ (void)f;
    if (vec != 5) { puts_("unexpected vec\nFAIL\n"); kexit(); }
    uint32_t iar = CR(0x0C);
    uint32_t id = iar & 0x3FF;
    if (id == 1){          /* ping -> pong to cpu0 */
        __atomic_fetch_add(&pong_count, 1, __ATOMIC_RELAXED);
        send_sgi(2, 1);
    } else if (id == 2){   /* pong received */
        __atomic_fetch_add(&ping_ack, 1, __ATOMIC_RELAXED);
    }
    CR(0x10) = iar;
}

static void gic_cpu_init(void){
    /* Banked SGI/PPI: enable SGI1+SGI2, priority, this CPU. */
    DR(0x100) = (1u << 1) | (1u << 2);       /* ISENABLER0 */
    *(volatile uint8_t *)(GICD + 0x400 + 1) = 0x80;
    *(volatile uint8_t *)(GICD + 0x400 + 2) = 0x80;
    CR(0x04) = 0xFF;
    CR(0x00) = 1;
    __asm__ volatile("msr daifclr,#2");
}

#define NADD 10000
static void counter_work(void){
    for (int i = 0; i < NADD; i++){
        uint64_t one = 1, old;
        __asm__ volatile("ldadd %1, %0, [%2]"
                         : "=r"(old) : "r"(one), "r"(&shared_counter)
                         : "memory");
    }
    for (int i = 0; i < NADD; i++){
        uint64_t v; uint32_t st;
        do {
            __asm__ volatile("ldxr %0, [%1]" : "=r"(v)
                             : "r"(&shared_counter) : "memory");
            v++;
            __asm__ volatile("stxr %w0, %1, [%2]" : "=&r"(st)
                             : "r"(v), "r"(&shared_counter) : "memory");
        } while (st);
    }
}

static int wait_flag(volatile uint32_t *f, uint32_t want, const char *what){
    uint64_t deadline = mrs_cntvct() + mrs_cntfrq() * 10;
    while (__atomic_load_n(f, __ATOMIC_ACQUIRE) != want){
        if (mrs_cntvct() > deadline){
            puts_("FAIL timeout "); puts_(what); puts_("\n");
            return 0;
        }
    }
    return 1;
}

extern void secondary_entry(void);

void kmain_secondary(uint64_t ctx){
    uint32_t boot = __atomic_fetch_add(&boot_count, 1, __ATOMIC_RELAXED);
    if (boot > 0){
        __atomic_store_n(&rebooted, 1, __ATOMIC_RELEASE);
        sev();
        psci(PSCI_CPU_OFF, 0, 0, 0);
        for (;;) wfe();
    }
    ctx_seen = ctx;
    mmu_on_secondary();
    gic_cpu_init();
    __atomic_store_n(&secondary_online, 1, __ATOMIC_RELEASE);
    sev();
    counter_work();
    __atomic_store_n(&secondary_done, 1, __ATOMIC_RELEASE);
    sev();
    /* TLBI shootdown rounds + off request, WFE/SEV handshake. */
    uint32_t seen = 0;
    for (;;){
        if (__atomic_load_n(&off_req, __ATOMIC_ACQUIRE)){
            psci(PSCI_CPU_OFF, 0, 0, 0);
            for (;;) wfe();
        }
        uint32_t req = __atomic_load_n(&shoot_req, __ATOMIC_ACQUIRE);
        if (req != seen){
            seen = req;
            shoot_val = *(volatile uint64_t *)ALIAS_VA;
            dmb();
            __atomic_store_n(&shoot_done, req, __ATOMIC_RELEASE);
            sev();
            continue;
        }
        wfe();
    }
}

void kmain(void){
    uart_init();
    puts_("l_smp start\n");
    DR(0x000) = 1; /* GICD enable */
    gic_cpu_init();
    /* Alias VA -> PAGE_A (2 MiB block in L1 index 1). */
    *(volatile uint64_t *)PAGE_A = 0xAAAAAAAA00000001ULL;
    *(volatile uint64_t *)PAGE_B = 0xBBBBBBBB00000002ULL;
    dmb();
    mmu_identity_on();
    mc_l2[1] = MC_BLK(PAGE_A, 0); /* alias VA block -> PAGE_A */
    __asm__ volatile("dsb ish; tlbi vae1is, %0; dsb ish; isb"
                     :: "r"(ALIAS_VA >> 12) : "memory");
    puts_("alias_before="); puthex(*(volatile uint64_t *)ALIAS_VA);
    puts_("\n");

    int64_t r = (int64_t)psci(PSCI_CPU_ON, 1, (uint64_t)secondary_entry,
                              0xC0FFEEULL);
    puts_("cpu_on_ret="); putdec((uint64_t)r); puts_("\n");
    if (r != 0){ puts_("FAIL cpu_on\n"); return; }
    if (!wait_flag(&secondary_online, 1, "online")) return;
    puts_("secondary_online ctx="); puthex(ctx_seen); puts_("\n");
    if (ctx_seen != 0xC0FFEEULL){ puts_("FAIL ctx\n"); return; }
    int64_t aff = (int64_t)psci(PSCI_AFFINITY, 1, 0, 0);
    puts_("affinity_on="); putdec((uint64_t)aff); puts_("\n");

    /* IPI ping-pong x100. */
    for (int i = 1; i <= 100; i++){
        send_sgi(1, 2);
        if (!wait_flag(&ping_ack, (uint32_t)i, "pong")) return;
    }
    puts_("ipi_pingpong=100 pong_count=");
    putdec(pong_count); puts_("\n");

    counter_work();
    if (!wait_flag(&secondary_done, 1, "counter")) return;
    puts_("shared_counter="); putdec(shared_counter);
    puts_(" expected="); putdec(4 * NADD); puts_("\n");
    if (shared_counter != 4 * NADD){ puts_("FAIL counter\n"); return; }

    /* TLBI shootdown: secondary reads alias (A), primary remaps to
     * B + broadcast TLBI, secondary must read B. */
    __atomic_store_n(&shoot_req, 1, __ATOMIC_RELEASE); sev();
    if (!wait_flag(&shoot_done, 1, "shoot1")) return;
    puts_("shoot_val1="); puthex(shoot_val); puts_("\n");
    if (shoot_val != 0xAAAAAAAA00000001ULL){ puts_("FAIL shoot1\n"); return; }
    mc_l2[1] = MC_BLK(PAGE_B, 0);
    __asm__ volatile("dsb ish; tlbi vae1is, %0; dsb ish; isb"
                     :: "r"(ALIAS_VA >> 12) : "memory");
    __atomic_store_n(&shoot_req, 2, __ATOMIC_RELEASE); sev();
    if (!wait_flag(&shoot_done, 2, "shoot2")) return;
    puts_("shoot_val2="); puthex(shoot_val); puts_("\n");
    if (shoot_val != 0xBBBBBBBB00000002ULL){
        puts_("FAIL shootdown stale TLB\n"); return;
    }
    puts_("tlbi_shootdown_ok\n");

    /* CPU_OFF, affinity, CPU_ON again, CPU_OFF. */
    __atomic_store_n(&off_req, 1, __ATOMIC_RELEASE); sev();
    uint64_t deadline = mrs_cntvct() + mrs_cntfrq() * 10;
    do {
        aff = (int64_t)psci(PSCI_AFFINITY, 1, 0, 0);
        if (mrs_cntvct() > deadline){ puts_("FAIL affinity off\n"); return; }
    } while (aff != 1);
    puts_("affinity_off=1\n");
    r = (int64_t)psci(PSCI_CPU_ON, 1, (uint64_t)secondary_entry, 0xBEEFULL);
    puts_("cpu_on2_ret="); putdec((uint64_t)r); puts_("\n");
    if (r != 0){ puts_("FAIL cpu_on2\n"); return; }
    if (!wait_flag(&rebooted, 1, "reboot")) return;
    deadline = mrs_cntvct() + mrs_cntfrq() * 10;
    do {
        aff = (int64_t)psci(PSCI_AFFINITY, 1, 0, 0);
        if (mrs_cntvct() > deadline){ puts_("FAIL affinity off2\n"); return; }
    } while (aff != 1);
    puts_("affinity_off2=1 boot_count="); putdec(boot_count); puts_("\n");
    puts_("l_smp PASS\n");
}
