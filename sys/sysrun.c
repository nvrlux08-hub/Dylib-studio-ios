/* sysrun: run a bare-metal kernel or Linux under LazyDBT system mode
 * (DBT translated code or interpreter oracle) on the sys/ machine
 * model. UART TX goes to stdout (or --log file, tee'd to stdout);
 * diagnostics + stats go to stderr.
 *
 *   sysrun --mode interp|dbt --kernel kernels/a_hello.bin
 *   sysrun --mode dbt --linux artifacts/Image virt.dtb \
 *          artifacts/initramfs-virt --log logs/dbt-linux-shell.log \
 *          --input-after "recovery shell" --input $'echo hello\n' \
 *          --exit-after hello --timeout 600
 *   sysrun --mode dbt --kernel kernels/l_smp.bin --smp 2
 *   sysrun --mode dbt --kernel kernels/m_virtio.bin \
 *          --virtio-blk /tmp/blk.img
 *
 * Phase 5: --smp N runs N vCPUs on host threads (per-vCPU dbt_ctx /
 * interp_ctx, shared machine RAM, PSCI CPU_ON/OFF, TLBI/SMC
 * broadcast with apply-ack, SEV/WFE wake). Secondary vCPUs start
 * only via guest PSCI CPU_ON. --virtio-blk attaches a block image
 * (DeviceID=2). --input-after PATTERN injects --input when the UART
 * output contains PATTERN (shell prompt timing); --exit-after
 * PATTERN stops cleanly (exit 0) once PATTERN is seen.
 * --trace-undef prints each new undefined-insn PC/encoding to stderr.
 * --trace-svc appends svc total + last nr/pc to --stats-interval
 * lines and dumps the top syscall histogram + last-16 SVC ring
 * (nr/pc/x0/el) per vCPU at exit. Recording is always-on in the
 * core (dbt_sys_state.svc_*); the flag only gates printing.
 *
 * Exit: 0 = HLT semihosting exit, PSCI SYSTEM_OFF, or --exit-after
 * matched; 3 = SYSTEM_RESET; 124 = wall-clock timeout; 2 = other
 * trap / usage. The DBT leg needs an aarch64 build (translated code
 * executes on the host; under qemu-aarch64-static on this x86 VM,
 * whose guest threads map to host threads); interp runs anywhere.
 */
#define _POSIX_C_SOURCE 200809L
#include "boot_harness.h"
#include "../src/dbt.h"
#include "../src/dbt_interp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>
#include <pthread.h>
#include <sys/mman.h>

static uint64_t host_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

typedef struct runner runner;
typedef struct vcpu {
    runner *r;
    unsigned id;
    pthread_t th;
    bool started, online, done;
    uint64_t entry, x0;
    dbt_ctx *ctx;
    interp_ctx ic;
    void *code_cache;
    dbt_sys_callbacks cb;
    dbt_trap_kind final_trap;
    uint64_t last_undef_pc;
    uint32_t last_undef_insn;
    uint64_t next_stats_ns;
} vcpu;

struct runner {
    boot_harness *h;
    sys_machine *mach;
    FILE *log;
    uint64_t uart_bytes;
    bool use_dbt;
    unsigned ncpus;
    vcpu v[SYS_MAX_CPUS];
    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool stop;
    int exit_code;
    uint64_t t0, deadline;
    const char *input;
    long input_delay_ms;
    const char *input_after;
    const char *exit_after;
    bool input_sent, input_ready;
    bool trace_undef;
    bool trace_svc;
    bool sample_pc;
    uint64_t stats_interval_ns; /* --stats-interval s: periodic
                                   per-vCPU stats+PC line to stderr
                                   (survives harness kill/restart) */
    struct { uint64_t pc, el, x8, count; uint64_t x[31]; uint64_t sp; } samples[8192];
    char tail[512];
    size_t tail_len;
};

static void uart_tap(void *user, uint8_t byte)
{
    runner *r = user;
    r->uart_bytes++;
    fputc(byte, stdout);
    if (r->log) { fputc(byte, r->log); fflush(r->log); }
    fflush(stdout);
    pthread_mutex_lock(&r->lock);
    if (r->tail_len == sizeof r->tail - 1) {
        memmove(r->tail, r->tail + 256, r->tail_len - 256);
        r->tail_len -= 256;
    }
    r->tail[r->tail_len++] = (char)byte;
    r->tail[r->tail_len] = 0;
    if (r->input_after && !r->input_sent &&
        strstr(r->tail, r->input_after))
        r->input_ready = true;
    if (r->exit_after && strstr(r->tail, r->exit_after) && !r->stop) {
        r->stop = true;
        r->exit_code = 0;
        pthread_cond_broadcast(&r->cond);
    }
    pthread_mutex_unlock(&r->lock);
}

static bool a_bus_read(void *op, uint64_t pa, unsigned sz, uint64_t *v)
{ vcpu *c = op; return sys_bus_read_cpu(c->r->mach, c->id, pa, sz, v); }
static bool a_bus_write(void *op, uint64_t pa, unsigned sz, uint64_t v)
{ vcpu *c = op; return sys_bus_write_cpu(c->r->mach, c->id, pa, sz, v); }
static bool a_irq(void *op, unsigned cpu)
{ vcpu *c = op; return sys_irq_pending(c->r->mach, cpu); }
static bool a_fiq(void *op, unsigned cpu)
{ vcpu *c = op; return sys_fiq_pending(c->r->mach, cpu); }
static void a_tick(void *op)
{ vcpu *c = op; boot_harness_tick_now(c->r->h); }
static uint64_t a_cntfrq(void *op)
{ vcpu *c = op; return sys_cntfrq(c->r->mach); }
static uint64_t a_cntvct(void *op)
{ vcpu *c = op; boot_harness_tick_now(c->r->h);
  return sys_cntvct(c->r->mach); }
static uint64_t a_tctl_r(void *op, bool v)
{ vcpu *c = op; return sys_timer_read_ctl_cpu(c->r->mach, c->id, v); }
static void a_tctl_w(void *op, bool v, uint64_t x)
{ vcpu *c = op; sys_timer_write_ctl_cpu(c->r->mach, c->id, v, x); }
static uint64_t a_tcval_r(void *op, bool v)
{ vcpu *c = op; return sys_timer_read_cval_cpu(c->r->mach, c->id, v); }
static void a_tcval_w(void *op, bool v, uint64_t x)
{ vcpu *c = op; sys_timer_write_cval_cpu(c->r->mach, c->id, v, x); }
static void a_ttval_w(void *op, bool v, uint64_t x)
{ vcpu *c = op; sys_timer_write_tval_cpu(c->r->mach, c->id, v, x); }
static int64_t a_ttval_r(void *op, bool v)
{ vcpu *c = op; return sys_timer_read_tval_cpu(c->r->mach, c->id, v); }

static void *vcpu_main(void *arg);
static int a_psci_cpu_on(void *op, uint64_t target, uint64_t entry,
                         uint64_t context_id)
{
    vcpu *c = op;
    runner *r = c->r;
    if (target >= r->ncpus) return -3;
    pthread_mutex_lock(&r->lock);
    vcpu *t = &r->v[target];
    if (t->online) { pthread_mutex_unlock(&r->lock); return -2; }
    t->entry = entry;
    t->x0 = context_id;
    t->online = true;
    t->done = false;
    if (!t->started) {
        t->started = true;
        pthread_create(&t->th, NULL, vcpu_main, t);
    } else {
        pthread_cond_broadcast(&r->cond);
    }
    pthread_mutex_unlock(&r->lock);
    fprintf(stderr, "[sysrun] PSCI CPU_ON cpu%llu entry=0x%llx ctx=0x%llx\n",
            (unsigned long long)target, (unsigned long long)entry,
            (unsigned long long)context_id);
    return 0;
}
static int a_psci_affinity(void *op, uint64_t target)
{
    vcpu *c = op;
    if (target >= c->r->ncpus) return -3;
    pthread_mutex_lock(&c->r->lock);
    int v = c->r->v[target].online ? 0 : 1;
    pthread_mutex_unlock(&c->r->lock);
    return v;
}
static void a_tlb_broadcast(void *op, int kind, uint64_t va, uint64_t asid)
{
    vcpu *c = op;
    runner *r = c->r;
    if (!r->use_dbt) return;
    uint64_t seq[SYS_MAX_CPUS] = {0};
    for (unsigned i = 0; i < r->ncpus; i++) {
        if (i == c->id) continue;
        pthread_mutex_lock(&r->lock);
        bool online = r->v[i].online && r->v[i].ctx;
        pthread_mutex_unlock(&r->lock);
        if (online)
            seq[i] = dbt_sys_request_invalidate(r->v[i].ctx, kind, va, asid);
    }
    pthread_mutex_lock(&r->lock);
    pthread_cond_broadcast(&r->cond);
    pthread_mutex_unlock(&r->lock);
    for (unsigned i = 0; i < r->ncpus; i++) {
        if (!seq[i]) continue;
        while (dbt_sys_applied_seq(r->v[i].ctx) < seq[i]) {
            pthread_mutex_lock(&r->lock);
            bool online = r->v[i].online && !r->stop;
            pthread_mutex_unlock(&r->lock);
            if (!online) break;
            if (c->ctx) dbt_sys_apply_pending(c->ctx);
            sched_yield();
        }
    }
}
static void a_sev_broadcast(void *op)
{
    vcpu *c = op;
    runner *r = c->r;
    for (unsigned i = 0; i < r->ncpus; i++) {
        if (i == c->id) continue;
        if (r->use_dbt) {
            if (r->v[i].ctx) dbt_sys_set_event(r->v[i].ctx);
        } else {
            __atomic_store_n(&r->v[i].ic.st.sys.event_reg, 1,
                             __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_lock(&r->lock);
    pthread_cond_broadcast(&r->cond);
    pthread_mutex_unlock(&r->lock);
}

static void vcpu_callbacks(vcpu *c)
{
    memset(&c->cb, 0, sizeof c->cb);
    c->cb.opaque = c;
    c->cb.bus_read = a_bus_read;
    c->cb.bus_write = a_bus_write;
    c->cb.irq_pending = a_irq;
    c->cb.fiq_pending = a_fiq;
    c->cb.tick = a_tick;
    c->cb.cntfrq = a_cntfrq;
    c->cb.cntvct = a_cntvct;
    c->cb.timer_read_ctl = a_tctl_r;
    c->cb.timer_write_ctl = a_tctl_w;
    c->cb.timer_read_cval = a_tcval_r;
    c->cb.timer_write_cval = a_tcval_w;
    c->cb.timer_write_tval = a_ttval_w;
    c->cb.timer_read_tval = a_ttval_r;
    c->cb.ram_base = SYS_RAM_BASE;
    c->cb.ram_size = sys_ram_size(c->r->mach);
    c->cb.cpu_id = c->id;
    if (c->r->ncpus > 1) {
        c->cb.psci_cpu_on = a_psci_cpu_on;
        c->cb.psci_affinity_info = a_psci_affinity;
        c->cb.tlb_broadcast = a_tlb_broadcast;
        c->cb.sev_broadcast = a_sev_broadcast;
    }
    c->cb.host_cntvct = true;
}

static const char *trap_name(dbt_trap_kind t)
{
    switch (t) {
    case DBT_TRAP_NONE: return "NONE";
    case DBT_TRAP_EXIT: return "EXIT";
    case DBT_TRAP_SVC: return "SVC";
    case DBT_TRAP_BRK: return "BRK";
    case DBT_TRAP_HLT: return "HLT";
    case DBT_TRAP_UNIMPLEMENTED: return "UNIMPLEMENTED";
    case DBT_TRAP_SYSTEM: return "SYSTEM";
    case DBT_TRAP_MEM_FAULT: return "MEM_FAULT";
    case DBT_TRAP_BUDGET: return "BUDGET";
    case DBT_TRAP_WFI: return "WFI";
    case DBT_TRAP_HVC: return "HVC";
    case DBT_TRAP_SMC: return "SMC";
    case DBT_TRAP_SYS_OFF: return "SYS_OFF";
    case DBT_TRAP_SYS_RESET: return "SYS_RESET";
    case DBT_TRAP_CPU_OFF: return "CPU_OFF";
    }
    return "?";
}

static void runner_stop(runner *r, int code)
{
    pthread_mutex_lock(&r->lock);
    if (!r->stop) { r->stop = true; r->exit_code = code; }
    pthread_cond_broadcast(&r->cond);
    pthread_mutex_unlock(&r->lock);
}

static void vcpu_wfi_wait(vcpu *c)
{
    runner *r = c->r;
    boot_harness_tick_now(r->h);
    if (sys_irq_pending(r->mach, c->id)) return;
    pthread_mutex_lock(&r->lock);
    if (!r->stop) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 2 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&r->cond, &r->lock, &ts);
    }
    pthread_mutex_unlock(&r->lock);
    boot_harness_tick_now(r->h);
}

static void maybe_inject_input(runner *r)
{
    if (!r->input) return;
    pthread_mutex_lock(&r->lock);
    bool go = !r->input_sent &&
              ((r->input_after && r->input_ready) ||
               (!r->input_after && r->input_delay_ms >= 0 &&
                host_now_ns() - r->t0 >=
                    (uint64_t)r->input_delay_ms * 1000000ull));
    if (go) r->input_sent = true;
    pthread_mutex_unlock(&r->lock);
    if (go) {
        boot_harness_uart_rx(r->h, (const uint8_t *)r->input,
                             strlen(r->input));
        fprintf(stderr, "[sysrun] input injected (%zu bytes)\n",
                strlen(r->input));
    }
}

static void *vcpu_main(void *arg)
{
    vcpu *c = arg;
    runner *r = c->r;
    for (;;) {
        vcpu_callbacks(c);
        if (r->use_dbt) {
            if (!c->ctx) {
                /* 256 MiB/vCPU: kernel+systemd working set blew
                 * through 64 MiB (390k blocks by switch_root in
                 * boot9), flush-all retranslated everything. */
                size_t cc_size = 256u << 20;
                c->code_cache = mmap(NULL, cc_size,
                                     PROT_READ | PROT_WRITE | PROT_EXEC,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (c->code_cache == MAP_FAILED) {
                    runner_stop(r, 2);
                    return NULL;
                }
                dbt_config cfg;
                memset(&cfg, 0, sizeof cfg);
                cfg.guest_mem = sys_ram_ptr(r->mach, SYS_RAM_BASE,
                                            c->cb.ram_size);
                cfg.guest_base = SYS_RAM_BASE;
                cfg.guest_size = c->cb.ram_size;
                cfg.code_cache = c->code_cache;
                cfg.code_cache_size = cc_size;
                cfg.system_mode = true;
                cfg.sys_callbacks = &c->cb;
                c->ctx = dbt_create(&cfg);
                if (!c->ctx) { runner_stop(r, 2); return NULL; }
            }
            dbt_sys_reset_cpu(c->ctx, c->entry, c->x0, c->id);
        } else {
            interp_sys_init_cpu(&c->ic, &c->cb, c->entry, c->x0, c->id);
        }
        dbt_trap_kind trap = DBT_TRAP_BUDGET;
        for (;;) {
            boot_harness_tick_now(r->h);
            maybe_inject_input(r);
            pthread_mutex_lock(&r->lock);
            bool stop = r->stop;
            pthread_mutex_unlock(&r->lock);
            if (stop) { trap = DBT_TRAP_BUDGET; break; }
            if (host_now_ns() > r->deadline) {
                runner_stop(r, 124);
                trap = DBT_TRAP_BUDGET;
                break;
            }
            trap = r->use_dbt ? dbt_run(c->ctx, 200000)
                              : interp_run(&c->ic, 2000000);
            if (r->sample_pc) {
                const dbt_state *sst = r->use_dbt ? dbt_get_state(c->ctx)
                                                  : &c->ic.st;
                unsigned h = (unsigned)((sst->pc >> 2) & 8191);
                for (unsigned k = 0; k < 8192; k++) {
                    unsigned i = (h + k) & 8191;
                    if (!r->samples[i].count ||
                        r->samples[i].pc == sst->pc) {
                        r->samples[i].pc = sst->pc;
                        r->samples[i].el = sst->sys.el;
                        r->samples[i].x8 = sst->x[8];
                        memcpy(r->samples[i].x, sst->x, sizeof sst->x);
                        r->samples[i].sp = sst->sp;
                        r->samples[i].count++;
                        break;
                    }
                }
            }
            const dbt_state *st = r->use_dbt ? dbt_get_state(c->ctx)
                                             : &c->ic.st;
            if (r->stats_interval_ns &&
                host_now_ns() >= c->next_stats_ns) {
                c->next_stats_ns = host_now_ns() + r->stats_interval_ns;
                if (r->use_dbt && c->ctx) {
                    dbt_stats s;
                    dbt_get_stats(c->ctx, &s);
                    fprintf(stderr,
                        "[stats t=%.0fs cpu%u] pc=0x%llx el=%llu x8=%llu "
                        "blocks=%llu dispatcher=%llu indirect_exits=%llu "
                        "pic_installs=%llu pic_misses=%llu "
                        "pic_demotions=%llu uart=%llu irq=%llu wfi=%llu "
                        "flushes=%llu cc_used=%llu tlb_fills=%llu "
                        "mem_slow=%llu insn_exits=%llu invalidations=%llu "
                        "inv_all=%llu inv_va_asid=%llu inv_asid=%llu "
                        "inv_va_all=%llu inv_tlb=%llu inv_smc=%llu "
                        "inv_freed=%llu",
                        (double)(host_now_ns() - r->t0) / 1e9, c->id,
                        (unsigned long long)st->pc,
                        (unsigned long long)st->sys.el,
                        (unsigned long long)st->x[8],
                        (unsigned long long)s.blocks_translated,
                        (unsigned long long)s.dispatcher_entries,
                        (unsigned long long)s.indirect_exits,
                        (unsigned long long)s.pic_installs,
                        (unsigned long long)s.pic_misses,
                        (unsigned long long)s.pic_demotions,
                        (unsigned long long)r->uart_bytes,
                        (unsigned long long)st->sys.irq_count,
                        (unsigned long long)st->sys.wfi_count,
                        (unsigned long long)s.code_cache_flushes,
                        (unsigned long long)s.code_cache_used,
                        (unsigned long long)s.sys_tlb_fills,
                        (unsigned long long)s.sys_mem_slow,
                        (unsigned long long)s.sys_insn_exits,
                        (unsigned long long)s.invalidations,
                        (unsigned long long)s.sys_inv_kind[0],
                        (unsigned long long)s.sys_inv_kind[1],
                        (unsigned long long)s.sys_inv_kind[2],
                        (unsigned long long)s.sys_inv_kind[3],
                        (unsigned long long)s.sys_inv_kind[4],
                        (unsigned long long)s.sys_inv_kind[5],
                        (unsigned long long)s.sys_inv_blocks_freed);
                } else {
                    fprintf(stderr,
                        "[stats t=%.0fs cpu%u] pc=0x%llx el=%llu x8=%llu "
                        "insns=%llu uart=%llu",
                        (double)(host_now_ns() - r->t0) / 1e9, c->id,
                        (unsigned long long)st->pc,
                        (unsigned long long)st->sys.el,
                        (unsigned long long)st->x[8],
                        (unsigned long long)c->ic.insns_executed,
                        (unsigned long long)r->uart_bytes);
                }
                if (r->trace_svc)
                    fprintf(stderr,
                        " svc=%llu last_svc_nr=%llu last_svc_pc=0x%llx",
                        (unsigned long long)st->sys.svc_count,
                        (unsigned long long)st->sys.svc_last_nr,
                        (unsigned long long)st->sys.svc_last_pc);
                fprintf(stderr, "\n");
                fflush(stderr);
            }
            if (r->trace_undef &&
                (st->sys.last_undef_pc != c->last_undef_pc ||
                 st->sys.last_undef_insn != c->last_undef_insn) &&
                st->sys.last_undef_insn) {
                c->last_undef_pc = st->sys.last_undef_pc;
                c->last_undef_insn = st->sys.last_undef_insn;
                fprintf(stderr,
                        "[sysrun cpu%u] undef pc=0x%llx insn=0x%08x el=%llu\n",
                        c->id,
                        (unsigned long long)c->last_undef_pc,
                        c->last_undef_insn,
                        (unsigned long long)st->sys.el);
            }
            if (trap == DBT_TRAP_WFI) { vcpu_wfi_wait(c); continue; }
            if (trap == DBT_TRAP_SMC) {
                dbt_state *mst = r->use_dbt ? dbt_get_state(c->ctx)
                                            : &c->ic.st;
                fprintf(stderr, "[sysrun cpu%u] SMC fn=0x%llx at 0x%llx -> -1\n",
                        c->id, (unsigned long long)mst->x[0],
                        (unsigned long long)mst->pc);
                mst->x[0] = (uint64_t)-1;
                mst->pc += 4;
                continue;
            }
            if (trap != DBT_TRAP_BUDGET) break;
        }
        c->final_trap = trap;
        if (trap == DBT_TRAP_CPU_OFF) {
            pthread_mutex_lock(&r->lock);
            c->online = false;
            fprintf(stderr, "[sysrun] cpu%u CPU_OFF\n", c->id);
            while (!c->online && !r->stop)
                pthread_cond_wait(&r->cond, &r->lock);
            bool stop = r->stop;
            pthread_mutex_unlock(&r->lock);
            if (stop) break;
            continue;
        }
        if (trap == DBT_TRAP_HLT || trap == DBT_TRAP_SYS_OFF)
            runner_stop(r, 0);
        else if (trap == DBT_TRAP_SYS_RESET)
            runner_stop(r, 3);
        else if (trap != DBT_TRAP_BUDGET)
            runner_stop(r, 2);
        break;
    }
    pthread_mutex_lock(&r->lock);
    c->online = false;
    c->done = true;
    pthread_cond_broadcast(&r->cond);
    pthread_mutex_unlock(&r->lock);
    return NULL;
}

static void dump_vcpu(runner *r, vcpu *c, double secs)
{
    const dbt_state *st = r->use_dbt
        ? (c->ctx ? dbt_get_state(c->ctx) : NULL) : &c->ic.st;
    if (!st) return;
    fprintf(stderr,
            "[sysrun %s cpu%u] trap=%s pc=0x%llx el=%llu daif=%llx "
            "esr=0x%llx far=0x%llx elr=0x%llx spsr=0x%llx "
            "exc=%llu irq=%llu wfi=%llu last_undef=0x%llx/0x%08x "
            "ttbr0=0x%llx ttbr1=0x%llx tcr=0x%llx sctlr=0x%llx wall=%.2fs\n",
            r->use_dbt ? "dbt" : "interp", c->id,
            trap_name(c->final_trap), (unsigned long long)st->pc,
            (unsigned long long)st->sys.el,
            (unsigned long long)st->sys.daif,
            (unsigned long long)st->sys.esr_el1,
            (unsigned long long)st->sys.far_el1,
            (unsigned long long)st->sys.elr_el1,
            (unsigned long long)st->sys.spsr_el1,
            (unsigned long long)st->sys.exc_count,
            (unsigned long long)st->sys.irq_count,
            (unsigned long long)st->sys.wfi_count,
            (unsigned long long)st->sys.last_undef_pc,
            st->sys.last_undef_insn,
            (unsigned long long)st->sys.ttbr0_el1,
            (unsigned long long)st->sys.ttbr1_el1,
            (unsigned long long)st->sys.tcr_el1,
            (unsigned long long)st->sys.sctlr_el1, secs);
    if (r->use_dbt && c->ctx) {
        dbt_stats s;
        dbt_get_stats(c->ctx, &s);
        fprintf(stderr,
                "[sysrun dbt cpu%u] blocks=%llu guest_insns_translated=%llu "
                "host_insns=%llu dispatcher=%llu chain_patches=%llu "
                "indirect_exits=%llu code_used=%llu flushes=%llu "
                "sys_exc=%llu sys_irq=%llu sys_wfi=%llu tlb_fills=%llu "
                "mem_slow=%llu insn_exits=%llu walks=%llu uart=%llu "
                "insn_split cntvct=%llu daif=%llu eret_svc=%llu "
                "tlbi=%llu other=%llu other_last=0x%08x/%llu "
                "mem_split force=%llu fault=%llu device=%llu el0=%llu\n",
                c->id,
                (unsigned long long)s.blocks_translated,
                (unsigned long long)s.guest_insns_translated,
                (unsigned long long)s.host_insns_emitted,
                (unsigned long long)s.dispatcher_entries,
                (unsigned long long)s.chain_patches,
                (unsigned long long)s.indirect_exits,
                (unsigned long long)s.code_cache_used,
                (unsigned long long)s.code_cache_flushes,
                (unsigned long long)s.sys_exceptions,
                (unsigned long long)s.sys_irqs,
                (unsigned long long)s.sys_wfi_exits,
                (unsigned long long)s.sys_tlb_fills,
                (unsigned long long)s.sys_mem_slow,
                (unsigned long long)s.sys_insn_exits,
                (unsigned long long)s.sys_walks,
                (unsigned long long)r->uart_bytes,
                (unsigned long long)s.sys_insn_cntvct,
                (unsigned long long)s.sys_insn_daif,
                (unsigned long long)s.sys_insn_eret_svc,
                (unsigned long long)s.sys_insn_tlbi,
                (unsigned long long)s.sys_insn_other,
                s.sys_insn_other_last,
                (unsigned long long)s.sys_insn_other_last_count,
                (unsigned long long)s.sys_mem_force,
                (unsigned long long)s.sys_mem_fault,
                (unsigned long long)s.sys_mem_device,
                (unsigned long long)s.sys_mem_el0);
        /* top sys-insn encodings, sorted desc (insertion sort) */
        {
            int idx[16];
            for (int i = 0; i < 16; i++) idx[i] = i;
            for (int i = 1; i < 16; i++) {
                int v = idx[i], j = i - 1;
                while (j >= 0 && s.sys_insn_top_count[idx[j]] <
                                     s.sys_insn_top_count[v]) {
                    idx[j + 1] = idx[j]; j--;
                }
                idx[j + 1] = v;
            }
            fprintf(stderr, "[sysrun dbt cpu%u] insn_top", c->id);
            for (int i = 0; i < 16 && s.sys_insn_top_count[idx[i]]; i++)
                fprintf(stderr, " 0x%08x=%llu",
                        s.sys_insn_top_enc[idx[i]],
                        (unsigned long long)s.sys_insn_top_count[idx[i]]);
            fprintf(stderr, "\n");
        }
    } else if (!r->use_dbt) {
        fprintf(stderr, "[sysrun interp cpu%u] insns=%llu uart=%llu\n",
                c->id, (unsigned long long)c->ic.insns_executed,
                (unsigned long long)r->uart_bytes);
    }
    if (r->trace_svc) {
        /* top-20 histogram (selection over 512 buckets, exit-only) */
        uint64_t hist[512];
        memcpy(hist, st->sys.svc_hist, sizeof hist);
        fprintf(stderr,
                "[svc cpu%u] total=%llu last_nr=%llu last_pc=0x%llx top:",
                c->id, (unsigned long long)st->sys.svc_count,
                (unsigned long long)st->sys.svc_last_nr,
                (unsigned long long)st->sys.svc_last_pc);
        for (int rank = 0; rank < 20; rank++) {
            int best = -1;
            for (int i = 0; i < 512; i++)
                if (hist[i] && (best < 0 || hist[i] > hist[best]))
                    best = i;
            if (best < 0) break;
            if (best == 511)
                fprintf(stderr, " >=511=%llu",
                        (unsigned long long)hist[best]);
            else
                fprintf(stderr, " %d=%llu", best,
                        (unsigned long long)hist[best]);
            hist[best] = 0;
        }
        fprintf(stderr, "\n");
        uint64_t n = st->sys.svc_count < 16 ? st->sys.svc_count : 16;
        fprintf(stderr, "[svc cpu%u] ring last %llu (oldest first):\n",
                c->id, (unsigned long long)n);
        for (uint64_t k = 0; k < n; k++) {
            uint64_t i = (st->sys.svc_ring_head + 16 - n + k) & 15;
            fprintf(stderr,
                    "[svc cpu%u]   nr=%llu pc=0x%llx x0=0x%llx el=%llu\n",
                    c->id,
                    (unsigned long long)st->sys.svc_ring[i].nr,
                    (unsigned long long)st->sys.svc_ring[i].pc,
                    (unsigned long long)st->sys.svc_ring[i].x0,
                    (unsigned long long)st->sys.svc_ring[i].el);
        }
    }
}

int main(int argc, char **argv)
{
    const char *mode = NULL, *kernel = NULL, *log_path = NULL;
    const char *linux_args[3] = {0, 0, 0};
    const char *input = NULL, *input_after = NULL, *exit_after = NULL;
    const char *virtio_blk = NULL, *dump_ram = NULL;
    bool virtio_blk_ro = false, trace_undef = false, sample_pc = false;
    bool trace_svc = false;
    double timeout_s = 30, stats_interval_s = 0;
    long input_delay_ms = -1;
    unsigned ncpus = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--mode") && i + 1 < argc) mode = argv[++i];
        else if (!strcmp(argv[i], "--kernel") && i + 1 < argc)
            kernel = argv[++i];
        else if (!strcmp(argv[i], "--linux") && i + 3 < argc) {
            linux_args[0] = argv[++i];
            linux_args[1] = argv[++i];
            linux_args[2] = argv[++i];
        } else if (!strcmp(argv[i], "--log") && i + 1 < argc)
            log_path = argv[++i];
        else if (!strcmp(argv[i], "--timeout") && i + 1 < argc)
            timeout_s = atof(argv[++i]);
        else if (!strcmp(argv[i], "--input") && i + 1 < argc)
            input = argv[++i];
        else if (!strcmp(argv[i], "--input-delay-ms") && i + 1 < argc)
            input_delay_ms = atol(argv[++i]);
        else if (!strcmp(argv[i], "--input-after") && i + 1 < argc)
            input_after = argv[++i];
        else if (!strcmp(argv[i], "--exit-after") && i + 1 < argc)
            exit_after = argv[++i];
        else if (!strcmp(argv[i], "--smp") && i + 1 < argc)
            ncpus = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--virtio-blk") && i + 1 < argc)
            virtio_blk = argv[++i];
        else if (!strcmp(argv[i], "--virtio-blk-ro"))
            virtio_blk_ro = true;
        else if (!strcmp(argv[i], "--trace-undef"))
            trace_undef = true;
        else if (!strcmp(argv[i], "--trace-svc"))
            trace_svc = true;
        else if (!strcmp(argv[i], "--sample-pc"))
            sample_pc = true;
        else if (!strcmp(argv[i], "--stats-interval") && i + 1 < argc)
            stats_interval_s = atof(argv[++i]);
        else if (!strcmp(argv[i], "--dump-ram") && i + 1 < argc)
            dump_ram = argv[++i];
        else {
            fprintf(stderr, "usage: sysrun --mode interp|dbt "
                            "(--kernel file.bin | --linux Image dtb initrd) "
                            "[--log file] [--timeout s] [--input str] "
                            "[--input-delay-ms n | --input-after pat] "
                            "[--exit-after pat] [--smp n] "
                            "[--virtio-blk img [--virtio-blk-ro]] "
                            "[--trace-undef] [--trace-svc] "
                            "[--stats-interval s] [--sample-pc]\n");
            return 2;
        }
    }
    if (!mode || (!kernel && !linux_args[0])) {
        fprintf(stderr, "sysrun: --mode and --kernel/--linux required\n");
        return 2;
    }
    bool use_dbt = !strcmp(mode, "dbt");
    if (!use_dbt && strcmp(mode, "interp")) {
        fprintf(stderr, "sysrun: mode must be interp or dbt\n");
        return 2;
    }
    if (ncpus < 1 || ncpus > SYS_MAX_CPUS) {
        fprintf(stderr, "sysrun: --smp must be 1..%d\n", SYS_MAX_CPUS);
        return 2;
    }

    runner r;
    memset(&r, 0, sizeof r);
    r.use_dbt = use_dbt;
    r.ncpus = ncpus;
    r.input = input;
    r.input_delay_ms = input_delay_ms;
    r.input_after = input_after;
    r.exit_after = exit_after;
    r.trace_undef = trace_undef;
    r.trace_svc = trace_svc;
    r.sample_pc = sample_pc;
    r.stats_interval_ns = (uint64_t)(stats_interval_s * 1e9);
    r.exit_code = 124;
    pthread_mutex_init(&r.lock, NULL);
    pthread_cond_init(&r.cond, NULL);
    if (log_path) {
        r.log = fopen(log_path, "w");
        if (!r.log) { perror("log"); return 2; }
    }
    boot_harness_config hcfg;
    memset(&hcfg, 0, sizeof hcfg);
    hcfg.uart_tx = uart_tap;
    hcfg.uart_tx_user = &r;
    hcfg.ncpus = ncpus;
    hcfg.virtio_blk_path = virtio_blk;
    hcfg.virtio_blk_readonly = virtio_blk_ro;
    if (virtio_blk) hcfg.virtio_device_id = 2;
    r.h = boot_harness_create(&hcfg);
    if (!r.h) { fprintf(stderr, "harness create failed\n"); return 2; }
    r.mach = boot_harness_machine(r.h);

    uint64_t entry_pc, x0 = 0;
    if (kernel) {
        FILE *f = fopen(kernel, "rb");
        if (!f) { perror(kernel); return 2; }
        fseek(f, 0, SEEK_END);
        long len = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *buf = malloc(len);
        if (fread(buf, 1, len, f) != (size_t)len) { perror("read"); return 2; }
        fclose(f);
        if (!sys_load_image(r.mach, SYS_RAM_BASE, buf, len)) {
            fprintf(stderr, "kernel load failed\n");
            return 2;
        }
        free(buf);
        entry_pc = SYS_RAM_BASE;
    } else {
        char err[256];
        if (!boot_harness_load_files(r.h, linux_args[0], linux_args[1],
                                     linux_args[2], err, sizeof err)) {
            fprintf(stderr, "linux load failed: %s\n", err);
            return 2;
        }
        boot_cpu_reset reset;
        boot_harness_reset_state(r.h, &reset);
        entry_pc = reset.pc;
        x0 = reset.x[0];
    }
    fprintf(stderr, "[sysrun %s] entry=0x%llx x0=0x%llx timeout=%.0fs smp=%u%s\n",
            mode, (unsigned long long)entry_pc,
            (unsigned long long)x0, timeout_s, ncpus,
            virtio_blk ? " virtio-blk" : "");
    if (virtio_blk)
        fprintf(stderr, "[sysrun] virtio-blk capacity=%llu sectors\n",
                (unsigned long long)
                    sys_virtio_blk_capacity_sectors(r.mach));

    r.t0 = host_now_ns();
    r.deadline = r.t0 + (uint64_t)(timeout_s * 1e9);
    for (unsigned i = 0; i < ncpus; i++) {
        r.v[i].r = &r;
        r.v[i].id = i;
        r.v[i].final_trap = DBT_TRAP_BUDGET;
    }
    r.v[0].entry = entry_pc;
    r.v[0].x0 = x0;
    r.v[0].online = true;
    r.v[0].started = true;
    pthread_create(&r.v[0].th, NULL, vcpu_main, &r.v[0]);
    for (unsigned i = 0; i < ncpus; i++)
        if (r.v[i].started) pthread_join(r.v[i].th, NULL);
    double secs = (host_now_ns() - r.t0) / 1e9;
    for (unsigned i = 0; i < ncpus; i++)
        if (r.v[i].started) dump_vcpu(&r, &r.v[i], secs);
    {
        char dbg[512];
        sys_debug_uart_gic(r.mach, dbg, sizeof dbg);
        fprintf(stderr, "[sysrun debug] %s\n", dbg);
    }
    if (virtio_blk) {
        uint64_t reqs, errors;
        sys_virtio_blk_stats(r.mach, &reqs, &errors);
        fprintf(stderr, "[sysrun] virtio-blk reqs=%llu errors=%llu\n",
                (unsigned long long)reqs, (unsigned long long)errors);
    }
    if (dump_ram) {
        FILE *f = fopen(dump_ram, "wb");
        if (f) {
            fwrite(sys_ram_ptr(r.mach, SYS_RAM_BASE, sys_ram_size(r.mach)),
                   1, sys_ram_size(r.mach), f);
            fclose(f);
        }
    }
    if (sample_pc) {
        for (int rank = 0; rank < 20; rank++) {
            int best = -1;
            for (int i = 0; i < 8192; i++)
                if (r.samples[i].count &&
                    (best < 0 || r.samples[i].count > r.samples[best].count))
                    best = i;
            if (best < 0) break;
            fprintf(stderr, "[sample] pc=0x%llx el=%llu x8=%llu count=%llu\n",
                    (unsigned long long)r.samples[best].pc,
                    (unsigned long long)r.samples[best].el,
                    (unsigned long long)r.samples[best].x8,
                    (unsigned long long)r.samples[best].count);
            fprintf(stderr, "[sample-regs] sp=0x%llx",
                    (unsigned long long)r.samples[best].sp);
            for (int i = 0; i < 31; i++)
                fprintf(stderr, " x%d=0x%llx", i,
                        (unsigned long long)r.samples[best].x[i]);
            fprintf(stderr, "\n");
            r.samples[best].count = 0;
        }
    }
    if (r.log) fclose(r.log);
    return r.exit_code;
}
