/* LazyVM guest runner: sysrun.c adapted for iOS, 1-2 vCPUs.
 *
 * What is reused unchanged (synced into this target by
 * ios/build_lazyvm_ipa.sh, never edited here): the DBT core
 * (src/dbt_*.c + trampoline), the machine model (sys/machine.c) and
 * the boot harness (sys/boot_harness.c). This file is only the
 * embedder sysrun provides on the host, re-shaped for an app:
 *
 *   - vCPUs on dedicated pthreads (8 MiB stack, user-initiated QoS);
 *     dbt_run budget loop (200k back-edges/slice, as sysrun), tick
 *     from the harness clock each slice, WFI waits on a condvar
 *     (2 ms cap as timer backstop; generation-counter wake_all()
 *     broadcast on SEV / TLB broadcast / input / stop / PSCI, and
 *     on peer-IRQ-raising bus writes detected in a_bus_write:
 *     GICD SGIR/SPENDSGIR and virtio QueueNotify, whose completion
 *     is synchronous inside the write),
 *     SMC is answered -1 at pc+4, everything else stops the VM and
 *     is reported in the console + stats.
 *   - dbt_config system_mode, guest_mem = machine RAM pointer,
 *     guest_base = SYS_RAM_BASE, 256 MiB RAM, code cache = the
 *     JIT-claimed region (vm_jit.c; rx view + code_write_cache alias
 *     + icache_flush/code_writable, the iOS pieces sysrun's RWX mmap
 *     does not need). With 2 vCPUs the claimed region is split
 *     equally: vCPU i gets rx+i*slice and the matching rw-alias
 *     offset (MAP_JIT single mapping: code_write_cache NULL and the
 *     per-thread write-protect toggle is scoped to the emitting
 *     thread, so one vCPU emitting does not unprotect the other's
 *     execution). Each vCPU has its own dbt_ctx + callbacks
 *     (opaque = its vcpu struct, cpu_id = its id); ctxs are created
 *     up front in vm_start2 so creation failure is a synchronous
 *     start error, and reset by the owning thread on each bring-up.
 *   - SMP is sysrun's Phase 5 embedder ported: PSCI CPU_ON /
 *     AFFINITY_INFO, TLBI/SMC broadcast with apply-ack
 *     (dbt_sys_request_invalidate + wait for dbt_sys_applied_seq,
 *     applying own pending meanwhile), SEV broadcast. cpu0 starts
 *     immediately; cpu1's thread is created by the first PSCI
 *     CPU_ON and reused across CPU_OFF/CPU_ON (reset_cpu flushes its
 *     TLB/blocks on re-entry). The SMP callbacks are installed only
 *     when ncpus == 2, so the 1-vCPU path keeps exact v0.1
 *     semantics (CPU_OFF = poweroff, MPIDR.U = 1).
 *   - host_cntvct = true exactly as sysrun: the core only inlines
 *     CNTVCT when host CNTFRQ == guest CNTFRQ (62.5 MHz); on iPhone
 *     (24 MHz) the check fails and reads exit to the machine model,
 *     so this is a no-op safeguard, not a correctness risk.
 *   - Optional virtio-blk disk: boot_harness_config.virtio_blk_path
 *     + virtio_device_id = 2 when a disk path is given (the machine
 *     forces DeviceID=2 on attach anyway); no disk leaves
 *     DeviceID=0 so the slot probes empty, as in the proven sysrun
 *     shell boot. The disk file is opened read-write by the machine
 *     and pre-validated here for a precise start error.
 *   - UART TX -> 1 MiB ring the UI polls; RX from the UI input field
 *     straight into boot_harness_uart_rx. The TX tap also watches
 *     for the guest's "LAZYVM_READY" marker and stamps
 *     stats.boot_ready_s. Stats: each vCPU thread snapshots its own
 *     ctx into its own slot each slice and re-sums the slots under
 *     the stats lock, so the UI never races a ctx.
 *   - Kernel Image is embedded gzip-compressed (33 MiB -> ~9 MiB;
 *     the IPA zip would compress it anyway, but the installed bundle
 *     stays ~24 MiB smaller) and inflated with zlib at start; the
 *     decompressed size is logged to the console.
 *
 * Locking: g_lifecycle_lock serialises vm_start2/vm_stop/teardown.
 * g_lock+g_cond guard SMP state (started/online/done/entry/x0,
 * g_stop, g_wake_gen) and the WFI/CPU_OFF waits. g_stats_lock guards
 * g_stats and the per-vCPU stat slots. g_ring_lock guards the
 * console ring, the UART byte count and the boot-ready marker state
 * (the UART tap runs with the machine lock held, so it must never
 * take g_lock or the lifecycle lock). g_ncpus/g_mach/g_harness are
 * set before the vCPU threads start and only cleared after they are
 * joined, so vCPU threads read them without locking; vm_send_input
 * is the exception (UI thread, any time) and checks
 * g_harness/g_stop under g_lock.
 *
 * Lock ordering (v0.3): the only nesting edges are
 * g_lifecycle_lock -> g_lock (start/stop/teardown),
 * g_lock -> machine lock (vm_send_input injects UART RX while
 * holding g_lock), and machine lock -> g_ring_lock (UART TX tap).
 * There is deliberately NO machine -> g_lock edge: wake_all() is
 * never called with the machine lock held. a_bus_write detects
 * IRQ-raising writes only after sys_bus_write_cpu returns (machine
 * lock dropped, IRQ state already visible to the woken peer), and
 * any future machine/boot_harness completion hook registered at the
 * marked point in vm_start2 must likewise fire after the machine
 * lock is released, or it deadlocks against vm_send_input.
 * g_stats_lock and g_ring_lock are leaves (never held while taking
 * another lock). Every g_cond broadcast goes through
 * wake_all_locked()/wake_all() so g_wake_gen always advances with
 * the broadcast; vcpu_wfi_wait snapshots the generation before its
 * IRQ check and re-checks it under g_lock, closing the lost-wake
 * window between the IRQ check and the condvar wait.
 */
#define _POSIX_C_SOURCE 200809L /* host syntax check; no-op on Apple */
#include "cvm.h"
#include "vm_internal.h"
#include "dbt.h"
#include "machine.h"
#include "boot_harness.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>
#include <pthread.h>
#include <sys/stat.h>
#include <zlib.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

#define VM_RAM_SIZE BOOT_RAM_SIZE /* 256 MiB, matches the DTBs */
#define VM_BUDGET 200000          /* back-edges per dbt_run slice */
#define VM_MAX_CPUS 2

static uint64_t host_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Guest-start epoch for elapsed_s / boot_ready_s. Atomic: written by
 * vm_start2 before the vCPU threads start, read by the UART tap and
 * vm_get_stats from other threads. */
static uint64_t g_t0_ns;
static uint64_t t0_load(void) { return __atomic_load_n(&g_t0_ns, __ATOMIC_ACQUIRE); }
static void t0_store(uint64_t v) { __atomic_store_n(&g_t0_ns, v, __ATOMIC_RELEASE); }

/* ---------------- console ring (UART TX + status lines) ------------- */
#define RING_SIZE (1u << 20)
static char g_ring[RING_SIZE];
static size_t g_ring_head; /* next write */
static size_t g_ring_tail; /* next read */
static uint64_t g_uart_bytes;
static pthread_mutex_t g_ring_lock = PTHREAD_MUTEX_INITIALIZER;

/* Boot-ready marker watch, all under g_ring_lock: rolling tail of
 * recent UART bytes, compared against the marker on each byte until
 * first seen (then boot_ready_s >= 0 and the watch stops). */
#define BOOT_MARKER "LAZYVM_READY"
#define BOOT_MARKER_LEN (sizeof(BOOT_MARKER) - 1)
static char g_marker_tail[BOOT_MARKER_LEN];
static size_t g_marker_len;
static double g_boot_ready_s = -1;

static void ring_push(const char *data, size_t len) {
    pthread_mutex_lock(&g_ring_lock);
    for (size_t i = 0; i < len; i++) {
        g_ring[g_ring_head] = data[i];
        g_ring_head = (g_ring_head + 1) & (RING_SIZE - 1);
        if (g_ring_head == g_ring_tail) /* full: drop oldest */
            g_ring_tail = (g_ring_tail + 1) & (RING_SIZE - 1);
    }
    pthread_mutex_unlock(&g_ring_lock);
}

static void console_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) ring_push(buf, (size_t)n < sizeof(buf) ? (size_t)n
                                                      : sizeof(buf) - 1);
}

int vm_poll_output(char *buf, int cap) {
    if (!buf || cap <= 0) return 0;
    pthread_mutex_lock(&g_ring_lock);
    int n = 0;
    while (n < cap && g_ring_tail != g_ring_head) {
        buf[n++] = g_ring[g_ring_tail];
        g_ring_tail = (g_ring_tail + 1) & (RING_SIZE - 1);
    }
    pthread_mutex_unlock(&g_ring_lock);
    return n;
}

/* ---------------- VM state ---------------- */
typedef struct vcpu {
    unsigned id;
    pthread_t th;
    int started, online, done; /* g_lock */
    uint64_t entry, x0;        /* g_lock; set by vm_start2 (cpu0)
                                  or PSCI CPU_ON (cpu1 / re-ON) */
    dbt_ctx *ctx;
    dbt_sys_callbacks cb;
    dbt_trap_kind final_trap;
    /* Stat slot: written only by this vCPU's thread, read (summed)
     * under g_stats_lock. */
    uint64_t slot_pc, slot_blocks, slot_dispatcher, slot_indirect,
             slot_code_used, slot_flushes, slot_bcast_sent,
             slot_bcast_coalesced;
} vcpu;

static boot_harness *g_harness;
static sys_machine *g_mach;
static vcpu g_v[VM_MAX_CPUS];
static int g_ncpus; /* configured vCPUs; immutable while threads run */
static int g_stop;  /* g_lock */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
/* WFI wake generation (g_lock): bumped on every g_cond broadcast.
 * vcpu_wfi_wait snapshots it before checking IRQ-pending and
 * re-checks under g_lock before sleeping, so a wake that lands
 * between the IRQ check and the wait is observed as a generation
 * change instead of being lost until the 2 ms cap. */
static uint64_t g_wake_gen;
static void wake_all_locked(void) { /* g_lock held */
    g_wake_gen++;
    pthread_cond_broadcast(&g_cond);
}
static void wake_all(void) {
    pthread_mutex_lock(&g_lock);
    wake_all_locked();
    pthread_mutex_unlock(&g_lock);
}
/* Registration target for a future boot_harness/machine
 * virtio-completion or IRQ-raised hook (see the marked registration
 * point in vm_start2). Contract: the hook must invoke this WITHOUT
 * the machine lock held (lock ordering, file header). Unused until
 * that hook exists; a_bus_write detection covers completion today. */
__attribute__((unused)) static void wake_all_cb(void *user) {
    (void)user;
    wake_all();
}
static vm_stats g_stats = { .state = VM_STATE_IDLE, .trap = -1,
                            .boot_ready_s = -1 };
static pthread_mutex_t g_stats_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;

static void stats_set_state(int state, int trap) {
    pthread_mutex_lock(&g_stats_lock);
    g_stats.state = state;
    if (trap >= 0) g_stats.trap = trap;
    pthread_mutex_unlock(&g_stats_lock);
}

/* First terminal exit wins the reported state/trap; the peer vCPU
 * exits on the stop request with DBT_TRAP_BUDGET and must not
 * overwrite the real reason. */
static void stats_transition_stopped(int trap) {
    pthread_mutex_lock(&g_stats_lock);
    if (g_stats.state == VM_STATE_RUNNING) {
        g_stats.state = VM_STATE_STOPPED;
        g_stats.trap = trap;
    }
    pthread_mutex_unlock(&g_stats_lock);
}

void vm_get_stats(vm_stats *out) {
    pthread_mutex_lock(&g_stats_lock);
    *out = g_stats;
    pthread_mutex_unlock(&g_stats_lock);
    out->code_cache_size = vm_code_size();
    pthread_mutex_lock(&g_ring_lock);
    out->uart_bytes = g_uart_bytes;
    out->boot_ready_s = g_boot_ready_s;
    pthread_mutex_unlock(&g_ring_lock);
    uint64_t t0 = t0_load();
    if (t0 && out->state == VM_STATE_RUNNING)
        out->elapsed_s = (double)(host_now_ns() - t0) / 1e9;
}

int vm_is_running(void) {
    pthread_mutex_lock(&g_stats_lock);
    int s = g_stats.state;
    pthread_mutex_unlock(&g_stats_lock);
    return s == VM_STATE_RUNNING;
}

static void request_stop(void) {
    pthread_mutex_lock(&g_lock);
    g_stop = 1;
    wake_all_locked();
    pthread_mutex_unlock(&g_lock);
}

static int stop_requested(void) {
    pthread_mutex_lock(&g_lock);
    int s = g_stop;
    pthread_mutex_unlock(&g_lock);
    return s;
}

/* UART TX tap: called with the machine lock held — only touch the
 * ring/marker state (its own mutex, never held while taking the
 * machine lock). */
static void uart_tap(void *user, uint8_t byte) {
    (void)user;
    char c = (char)byte;
    pthread_mutex_lock(&g_ring_lock);
    g_uart_bytes++;
    if (g_boot_ready_s < 0) {
        if (g_marker_len == BOOT_MARKER_LEN) {
            memmove(g_marker_tail, g_marker_tail + 1, BOOT_MARKER_LEN - 1);
            g_marker_len--;
        }
        g_marker_tail[g_marker_len++] = c;
        if (g_marker_len == BOOT_MARKER_LEN &&
            memcmp(g_marker_tail, BOOT_MARKER, BOOT_MARKER_LEN) == 0) {
            uint64_t t0 = t0_load();
            g_boot_ready_s = t0 ? (double)(host_now_ns() - t0) / 1e9 : 0;
        }
    }
    pthread_mutex_unlock(&g_ring_lock);
    ring_push(&c, 1);
}

void vm_send_input(const uint8_t *data, int len) {
    if (!data || len <= 0) return;
    /* g_lock makes the harness check + inject atomic against
     * teardown (which sets g_stop under g_lock before joining and
     * destroying). Holding g_lock across the inject is safe: the
     * machine lock taken inside is never held while taking g_lock
     * (the UART tap takes only g_ring_lock). The broadcast wakes a
     * WFI waiter immediately instead of at its 2 ms cap. */
    pthread_mutex_lock(&g_lock);
    if (g_harness && !g_stop) {
        boot_harness_uart_rx(g_harness, data, (size_t)len);
        wake_all_locked();
    }
    pthread_mutex_unlock(&g_lock);
}

/* ---------------- machine callbacks (sysrun, per-vCPU) ---------------- */
static bool a_bus_read(void *op, uint64_t pa, unsigned sz, uint64_t *v)
{ vcpu *c = op; return sys_bus_read_cpu(g_mach, c->id, pa, sz, v); }
static bool pa_overlaps(uint64_t pa, unsigned sz, uint64_t base,
                        uint64_t len) {
    return pa < base + len && pa + sz > base;
}
/* Bus writes that can raise an IRQ on the peer vCPU, which may be
 * parked in vcpu_wfi_wait: GICD SGIR (0xf00, SGI target list) and
 * SPENDSGIR (0xf20..0xf2f, set-pending SGI), and virtio QueueNotify
 * (+0x50), inside which the machine completes the request and
 * raises the virtio SPI synchronously. No boot_harness completion
 * hook exists yet (checked v0.3 tree), so completion wake is
 * detected here; see the registration point in vm_start2. */
static bool write_raises_peer_irq(uint64_t pa, unsigned sz) {
    return pa_overlaps(pa, sz, SYS_GICD_BASE + 0xf00, 4) ||
           pa_overlaps(pa, sz, SYS_GICD_BASE + 0xf20, 16) ||
           pa_overlaps(pa, sz, SYS_VIRTIO_BASE + 0x50, 4);
}
static bool a_bus_write(void *op, uint64_t pa, unsigned sz, uint64_t v) {
    vcpu *c = op;
    bool ok = sys_bus_write_cpu(g_mach, c->id, pa, sz, v);
    /* Wake AFTER the write returns: the machine lock is dropped
     * (no machine -> g_lock edge) and the IRQ is already pending,
     * so the woken peer observes it. 1 vCPU has no peer waiter, so
     * the default boot pays no mutex per QueueNotify. */
    if (ok && g_ncpus > 1 && write_raises_peer_irq(pa, sz))
        wake_all();
    return ok;
}
static bool a_irq(void *op, unsigned cpu)
{ (void)op; return sys_irq_pending(g_mach, cpu); }
static bool a_fiq(void *op, unsigned cpu)
{ (void)op; return sys_fiq_pending(g_mach, cpu); }
static void a_tick(void *op) { (void)op; boot_harness_tick_now(g_harness); }
static uint64_t a_cntfrq(void *op) { (void)op; return sys_cntfrq(g_mach); }
static uint64_t a_cntvct(void *op)
{ (void)op; boot_harness_tick_now(g_harness); return sys_cntvct(g_mach); }
static uint64_t a_tctl_r(void *op, bool v)
{ vcpu *c = op; return sys_timer_read_ctl_cpu(g_mach, c->id, v); }
static void a_tctl_w(void *op, bool v, uint64_t x)
{ vcpu *c = op; sys_timer_write_ctl_cpu(g_mach, c->id, v, x); }
static uint64_t a_tcval_r(void *op, bool v)
{ vcpu *c = op; return sys_timer_read_cval_cpu(g_mach, c->id, v); }
static void a_tcval_w(void *op, bool v, uint64_t x)
{ vcpu *c = op; sys_timer_write_cval_cpu(g_mach, c->id, v, x); }
static void a_ttval_w(void *op, bool v, uint64_t x)
{ vcpu *c = op; sys_timer_write_tval_cpu(g_mach, c->id, v, x); }
static int64_t a_ttval_r(void *op, bool v)
{ vcpu *c = op; return sys_timer_read_tval_cpu(g_mach, c->id, v); }

/* ---------------- SMP callbacks (sysrun Phase 5 port) ---------------- */
static void *vcpu_main(void *arg);

static int a_psci_cpu_on(void *op, uint64_t target, uint64_t entry,
                         uint64_t context_id) {
    (void)op;
    if (target >= (uint64_t)g_ncpus) return -3; /* INVALID_PARAMETERS */
    int rc = 0;
    pthread_mutex_lock(&g_lock);
    vcpu *t = &g_v[target];
    if (g_stop) {
        rc = -6; /* INTERNAL_FAILURE: VM is shutting down; creating a
                    thread now would race teardown's join snapshot */
    } else if (t->online) {
        rc = -2; /* ALREADY_ON */
    } else {
        t->entry = entry;
        t->x0 = context_id;
        t->online = 1;
        t->done = 0;
        if (!t->started) {
            t->started = 1;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setstacksize(&attr, 8u << 20);
            int prc = pthread_create(&t->th, &attr, vcpu_main, t);
            pthread_attr_destroy(&attr);
            if (prc != 0) {
                t->started = 0;
                t->online = 0;
                rc = -6;
            }
        } else {
            wake_all_locked(); /* wake CPU_OFF wait */
        }
    }
    pthread_mutex_unlock(&g_lock);
    console_log("[LazyVM] PSCI CPU_ON cpu%llu entry=0x%llx ctx=0x%llx -> %d\n",
                (unsigned long long)target, (unsigned long long)entry,
                (unsigned long long)context_id, rc);
    return rc;
}

static int a_psci_affinity(void *op, uint64_t target) {
    (void)op;
    if (target >= (uint64_t)g_ncpus) return -3;
    pthread_mutex_lock(&g_lock);
    int v = g_v[target].online ? 0 : 1; /* ON / OFF */
    pthread_mutex_unlock(&g_lock);
    return v;
}

static void a_tlb_broadcast(void *op, int kind, uint64_t va, uint64_t asid) {
    vcpu *c = op;
    if (g_ncpus < 2) return;
    uint64_t seq[VM_MAX_CPUS] = {0};
    for (int i = 0; i < g_ncpus; i++) {
        if (i == (int)c->id) continue;
        pthread_mutex_lock(&g_lock);
        int online = g_v[i].online && g_v[i].ctx != NULL;
        pthread_mutex_unlock(&g_lock);
        /* An offline peer needs no request: reset_cpu flushes its
         * TLB/blocks when it is next brought up. */
        if (online)
            seq[i] = dbt_sys_request_invalidate(g_v[i].ctx, kind, va, asid);
    }
    wake_all(); /* wake WFI waiters to apply */
    for (int i = 0; i < g_ncpus; i++) {
        if (!seq[i]) continue;
        while (dbt_sys_applied_seq(g_v[i].ctx) < seq[i]) {
            pthread_mutex_lock(&g_lock);
            int online = g_v[i].online && !g_stop;
            pthread_mutex_unlock(&g_lock);
            /* Peer went CPU_OFF / VM stopping: its next reset (or
             * teardown) covers the invalidation; do not hang. */
            if (!online) break;
            if (c->ctx) dbt_sys_apply_pending(c->ctx);
            sched_yield();
        }
    }
}

static void a_sev_broadcast(void *op) {
    vcpu *c = op;
    for (int i = 0; i < g_ncpus; i++) {
        if (i == (int)c->id) continue;
        if (g_v[i].ctx) dbt_sys_set_event(g_v[i].ctx);
    }
    wake_all();
}

static void vcpu_callbacks(vcpu *c) {
    memset(&c->cb, 0, sizeof(c->cb));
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
    c->cb.ram_size = sys_ram_size(g_mach);
    c->cb.cpu_id = c->id;
    if (g_ncpus > 1) {
        c->cb.psci_cpu_on = a_psci_cpu_on;
        c->cb.psci_affinity_info = a_psci_affinity;
        c->cb.tlb_broadcast = a_tlb_broadcast;
        c->cb.sev_broadcast = a_sev_broadcast;
    }
    c->cb.host_cntvct = true; /* core verifies CNTFRQ match; see header */
}

static const char *trap_name(dbt_trap_kind t) {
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

/* Called only from vCPU c's own thread: read its ctx, publish into
 * its slot, re-sum all slots into g_stats. */
static void snapshot_stats(vcpu *c) {
    if (!c->ctx) return;
    dbt_stats s;
    dbt_get_stats(c->ctx, &s);
    const dbt_state *st = dbt_get_state(c->ctx);
    sys_virtio_blk_counters vc;
    memset(&vc, 0, sizeof vc);
    if (g_mach)
        /* Lock-free getter (atomic loads); snapshot may span two
         * instants under concurrent notify, fine for an overlay. */
        sys_virtio_blk_stats2(g_mach, &vc);
    pthread_mutex_lock(&g_stats_lock);
    c->slot_pc = st->pc;
    c->slot_blocks = s.blocks_translated;
    c->slot_dispatcher = s.dispatcher_entries;
    c->slot_indirect = s.indirect_exits;
    c->slot_code_used = s.code_cache_used;
    c->slot_flushes = s.code_cache_flushes;
    c->slot_bcast_sent = s.sys_bcast_sent;
    c->slot_bcast_coalesced = s.sys_bcast_coalesced;
    uint64_t blocks = 0, dispatcher = 0, indirect = 0, code_used = 0,
             flushes = 0, bcast_sent = 0, bcast_coalesced = 0;
    for (int i = 0; i < g_ncpus; i++) {
        blocks += g_v[i].slot_blocks;
        dispatcher += g_v[i].slot_dispatcher;
        indirect += g_v[i].slot_indirect;
        code_used += g_v[i].slot_code_used;
        flushes += g_v[i].slot_flushes;
        bcast_sent += g_v[i].slot_bcast_sent;
        bcast_coalesced += g_v[i].slot_bcast_coalesced;
    }
    if (g_v[0].slot_pc) g_stats.pc = g_v[0].slot_pc;
    g_stats.blocks = blocks;
    g_stats.dispatcher = dispatcher;
    g_stats.indirect = indirect;
    g_stats.code_used = code_used;
    g_stats.flushes = flushes;
    g_stats.virtio_reqs = vc.reqs;
    g_stats.virtio_flush_reqs = vc.flush_reqs;
    g_stats.virtio_flush_ms = (double)vc.flush_fsync_ns / 1e6;
    g_stats.virtio_suppressed = vc.suppressed_completions;
    g_stats.bcast_sent = bcast_sent;
    g_stats.bcast_coalesced = bcast_coalesced;
    uint64_t t0 = t0_load();
    if (t0) g_stats.elapsed_s = (double)(host_now_ns() - t0) / 1e9;
    pthread_mutex_unlock(&g_stats_lock);
}

static void vcpu_wfi_wait(vcpu *c) {
    /* Snapshot the wake generation BEFORE the tick/IRQ check: any
     * wake_all() after this point (SEV, TLB broadcast, input, stop,
     * peer SGI/virtio completion via a_bus_write) advances
     * g_wake_gen, and the re-check under g_lock below observes it
     * instead of sleeping through the broadcast until the cap.
     * A wake from before the snapshot is covered by the IRQ check:
     * its IRQ state was already visible when it broadcast. */
    pthread_mutex_lock(&g_lock);
    uint64_t gen0 = g_wake_gen;
    int stop = g_stop;
    pthread_mutex_unlock(&g_lock);
    if (stop) return;
    boot_harness_tick_now(g_harness);
    if (sys_irq_pending(g_mach, c->id)) return;
    pthread_mutex_lock(&g_lock);
    if (!g_stop && g_wake_gen == gen0) {
        /* 2 ms cap (sysrun) is now only the timer backstop: timer
         * expiry raises an IRQ with no broadcast source, so it is
         * still polled at the cap; every other wake source bumps
         * the generation and broadcasts for an immediate wake.
         * Never busy-spin. A wake meant for the peer also returns
         * here early; dbt_run re-checks IRQ/WFI and re-waits with a
         * fresh snapshot. */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 2 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_cond, &g_lock, &ts);
    }
    pthread_mutex_unlock(&g_lock);
    boot_harness_tick_now(g_harness);
}

static void *vcpu_main(void *arg) {
    vcpu *c = arg;
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
    for (;;) {
        /* Wait until brought online (cpu0: preset by vm_start2;
         * cpu1: PSCI CPU_ON, including re-ON after CPU_OFF). */
        pthread_mutex_lock(&g_lock);
        while (!c->online && !g_stop)
            pthread_cond_wait(&g_cond, &g_lock);
        int stop = g_stop;
        uint64_t entry = c->entry, x0 = c->x0;
        pthread_mutex_unlock(&g_lock);
        if (stop) break;

        dbt_sys_reset_cpu(c->ctx, entry, x0, c->id);
        dbt_trap_kind trap = DBT_TRAP_BUDGET;
        for (;;) {
            if (stop_requested()) { trap = DBT_TRAP_BUDGET; break; }
            boot_harness_tick_now(g_harness);
            trap = dbt_run(c->ctx, VM_BUDGET);
            snapshot_stats(c);
            if (trap == DBT_TRAP_WFI) { vcpu_wfi_wait(c); continue; }
            if (trap == DBT_TRAP_SMC) {
                dbt_state *st = dbt_get_state(c->ctx);
                console_log("\n[LazyVM] cpu%u SMC fn=0x%llx at 0x%llx -> -1\n",
                            c->id,
                            (unsigned long long)st->x[0],
                            (unsigned long long)st->pc);
                st->x[0] = (uint64_t)-1;
                st->pc += 4;
                continue;
            }
            if (trap != DBT_TRAP_BUDGET) break;
        }
        c->final_trap = trap;
        snapshot_stats(c);

        if (trap == DBT_TRAP_CPU_OFF && !stop_requested()) {
            pthread_mutex_lock(&g_lock);
            c->online = 0;
            wake_all_locked();
            pthread_mutex_unlock(&g_lock);
            console_log("[LazyVM] cpu%u CPU_OFF (waiting for PSCI CPU_ON)\n",
                        c->id);
            continue; /* outer loop waits for re-ON or stop */
        }

        const dbt_state *st = dbt_get_state(c->ctx);
        uint64_t t0 = t0_load();
        double secs = t0 ? (double)(host_now_ns() - t0) / 1e9 : 0;
        if (trap == DBT_TRAP_BUDGET && stop_requested())
            console_log("\n[LazyVM] cpu%u stopped at pc=0x%llx el=%llu "
                        "after %.1fs\n",
                        c->id, (unsigned long long)st->pc,
                        (unsigned long long)st->sys.el, secs);
        else
            console_log("\n[LazyVM] cpu%u guest stopped: trap=%s pc=0x%llx "
                        "el=%llu esr=0x%llx far=0x%llx undef=0x%llx/0x%08x "
                        "after %.1fs\n",
                        c->id, trap_name(trap),
                        (unsigned long long)st->pc,
                        (unsigned long long)st->sys.el,
                        (unsigned long long)st->sys.esr_el1,
                        (unsigned long long)st->sys.far_el1,
                        (unsigned long long)st->sys.last_undef_pc,
                        st->sys.last_undef_insn, secs);
        stats_transition_stopped((int)trap);
        request_stop(); /* bring the peer vCPU down too */
        break;
    }
    pthread_mutex_lock(&g_lock);
    c->online = 0;
    c->done = 1;
    wake_all_locked();
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* ---------------- file loading ---------------- */
static uint8_t *read_file(const char *path, size_t *len_out,
                          char *err, size_t err_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(err, err_len, "cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) {
        fclose(f);
        snprintf(err, err_len, "empty file %s", path);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        snprintf(err, err_len, "short read %s", path);
        return NULL;
    }
    fclose(f);
    *len_out = (size_t)n;
    return buf;
}

/* Inflate a gzip buffer (zlib windowBits 31 also verifies the gzip
 * CRC + ISIZE trailer, so a corrupt bundle resource fails here, not
 * as a guest crash). Output capped at 128 MiB. */
static uint8_t *gunzip(const uint8_t *in, size_t in_len, size_t *out_len,
                       char *err, size_t err_len) {
    size_t cap = 40u << 20, len = 0;
    uint8_t *out = malloc(cap);
    if (!out) {
        snprintf(err, err_len, "out of memory inflating kernel");
        return NULL;
    }
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 31) != Z_OK) {
        free(out);
        snprintf(err, err_len, "inflateInit2 failed");
        return NULL;
    }
    zs.next_in = (Bytef *)in;
    zs.avail_in = (uInt)in_len;
    int rc;
    do {
        if (len == cap) {
            if (cap >= (128u << 20)) {
                inflateEnd(&zs);
                free(out);
                snprintf(err, err_len, "kernel Image inflates past 128 MiB cap");
                return NULL;
            }
            cap *= 2;
            uint8_t *grown = realloc(out, cap);
            if (!grown) {
                inflateEnd(&zs);
                free(out);
                snprintf(err, err_len, "out of memory inflating kernel");
                return NULL;
            }
            out = grown;
        }
        zs.next_out = out + len;
        zs.avail_out = (uInt)(cap - len);
        rc = inflate(&zs, Z_NO_FLUSH);
        len = zs.total_out;
        if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
            snprintf(err, err_len, "kernel gunzip failed: zlib rc=%d %s",
                     rc, zs.msg ? zs.msg : "");
            inflateEnd(&zs);
            free(out);
            return NULL;
        }
    } while (rc != Z_STREAM_END);
    inflateEnd(&zs);
    *out_len = len;
    return out;
}

/* ---------------- lifecycle ---------------- */
/* Stop + join every started vCPU thread. Lifecycle lock held.
 * Setting g_stop under g_lock before snapshotting `started` is what
 * makes this race-free against PSCI CPU_ON creating cpu1's thread:
 * either CPU_ON ran first (started=1, included in the join) or it
 * sees g_stop and refuses. */
static void join_all_locked(void) {
    pthread_t th[VM_MAX_CPUS];
    int join[VM_MAX_CPUS] = {0};
    pthread_mutex_lock(&g_lock);
    g_stop = 1;
    wake_all_locked();
    for (int i = 0; i < VM_MAX_CPUS; i++) {
        join[i] = g_v[i].started;
        th[i] = g_v[i].th;
    }
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < VM_MAX_CPUS; i++)
        if (join[i]) pthread_join(th[i], NULL);
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < VM_MAX_CPUS; i++) {
        g_v[i].started = 0;
        g_v[i].online = 0;
        g_v[i].done = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

static void teardown_locked(void) {
    join_all_locked();
    for (int i = 0; i < VM_MAX_CPUS; i++) {
        if (g_v[i].ctx) { dbt_destroy(g_v[i].ctx); g_v[i].ctx = NULL; }
    }
    pthread_mutex_lock(&g_lock);
    boot_harness *h = g_harness;
    g_harness = NULL;
    g_mach = NULL;
    pthread_mutex_unlock(&g_lock);
    if (h) boot_harness_destroy(h);
}

void vm_stop(void) {
    pthread_mutex_lock(&g_lifecycle_lock);
    join_all_locked();
    pthread_mutex_unlock(&g_lifecycle_lock);
}

int vm_start2(const char *kernel_gz_path, const char *dtb_path,
              const char *initrd_path, const char *disk_path,
              int ncpus, char *err, int errlen) {
    char local_err[256] = "";
    if (!err || errlen <= 0) { err = local_err; errlen = sizeof(local_err); }
    err[0] = 0;
    if (initrd_path && !initrd_path[0]) initrd_path = NULL;
    if (disk_path && !disk_path[0]) disk_path = NULL;

    pthread_mutex_lock(&g_lifecycle_lock);

    /* Cheap validation first: a bad call must not kill a running VM. */
    if (ncpus != 1 && ncpus != 2) {
        snprintf(err, (size_t)errlen, "ncpus must be 1 or 2 (got %d)", ncpus);
        pthread_mutex_unlock(&g_lifecycle_lock);
        return -1;
    }
    if (!kernel_gz_path || !kernel_gz_path[0] ||
        !dtb_path || !dtb_path[0]) {
        snprintf(err, (size_t)errlen, "kernel and dtb paths are required");
        pthread_mutex_unlock(&g_lifecycle_lock);
        return -1;
    }
    if (disk_path) {
        struct stat st;
        if (stat(disk_path, &st) != 0) {
            snprintf(err, (size_t)errlen, "disk %s: %s",
                     disk_path, strerror(errno));
            pthread_mutex_unlock(&g_lifecycle_lock);
            return -1;
        }
        if (st.st_size < 512) {
            snprintf(err, (size_t)errlen,
                     "disk %s is %lld bytes (need >= 512)",
                     disk_path, (long long)st.st_size);
            pthread_mutex_unlock(&g_lifecycle_lock);
            return -1;
        }
        if (access(disk_path, R_OK | W_OK) != 0) {
            snprintf(err, (size_t)errlen, "disk %s not read-write: %s",
                     disk_path, strerror(errno));
            pthread_mutex_unlock(&g_lifecycle_lock);
            return -1;
        }
    }
    if (!vm_code_rx() || vm_code_size() == 0) {
        snprintf(err, (size_t)errlen,
                 "JIT code cache not claimed yet — enable JIT first");
        pthread_mutex_unlock(&g_lifecycle_lock);
        return -1;
    }
    /* Equal split of the claimed region, page-aligned (claim sizes
     * are 64/32/16 MiB, so 2 vCPUs get 32/16/8 MiB each). */
    size_t slice = (vm_code_size() / (size_t)ncpus) & ~(size_t)16383;
    if (slice < (1u << 20)) {
        snprintf(err, (size_t)errlen,
                 "code cache %zu bytes too small for %d vCPU(s)",
                 vm_code_size(), ncpus);
        pthread_mutex_unlock(&g_lifecycle_lock);
        return -1;
    }

    teardown_locked(); /* reboot semantics: fresh machine + ctxs */

    /* Reset per-run state. No vCPU threads exist here; vm_get_stats
     * may run concurrently and only reads g_stats under its lock. */
    pthread_mutex_lock(&g_lock);
    g_stop = 0;
    g_wake_gen = 0;
    g_ncpus = ncpus;
    for (int i = 0; i < VM_MAX_CPUS; i++) {
        g_v[i].id = (unsigned)i;
        g_v[i].started = g_v[i].online = g_v[i].done = 0;
        g_v[i].entry = g_v[i].x0 = 0;
        g_v[i].ctx = NULL;
        g_v[i].final_trap = DBT_TRAP_BUDGET;
        g_v[i].slot_pc = g_v[i].slot_blocks = g_v[i].slot_dispatcher =
            g_v[i].slot_indirect = g_v[i].slot_code_used =
            g_v[i].slot_flushes = 0;
    }
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_lock(&g_stats_lock);
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.state = VM_STATE_IDLE;
    g_stats.trap = -1;
    g_stats.ncpus = ncpus;
    g_stats.disk_attached = 0;
    g_stats.boot_ready_s = -1;
    pthread_mutex_unlock(&g_stats_lock);
    pthread_mutex_lock(&g_ring_lock);
    g_uart_bytes = 0;
    g_boot_ready_s = -1;
    g_marker_len = 0;
    pthread_mutex_unlock(&g_ring_lock);
    t0_store(0);

    size_t gz_len = 0, dtb_len = 0, initrd_len = 0, kernel_len = 0;
    uint8_t *gz = read_file(kernel_gz_path, &gz_len, err, (size_t)errlen);
    uint8_t *kernel = gz ? gunzip(gz, gz_len, &kernel_len, err, (size_t)errlen)
                         : NULL;
    uint8_t *dtb = kernel ? read_file(dtb_path, &dtb_len, err, (size_t)errlen)
                          : NULL;
    uint8_t *initrd = NULL;
    if (dtb && initrd_path)
        initrd = read_file(initrd_path, &initrd_len, err, (size_t)errlen);
    if (!dtb || (initrd_path && !initrd)) {
        console_log("[LazyVM] start failed: %s\n", err);
        free(gz); free(kernel); free(dtb); free(initrd);
        stats_set_state(VM_STATE_FAILED, -1);
        pthread_mutex_unlock(&g_lifecycle_lock);
        return -1;
    }
    console_log("[LazyVM] kernel Image.gz %zu -> %zu bytes, initrd %zu, "
                "dtb %zu\n", gz_len, kernel_len, initrd_len, dtb_len);
    console_log("[LazyVM] config: %d vCPU(s), code cache %zu MiB (%s) "
                "split %zu MiB/vCPU, guest RAM %llu MiB, disk %s\n",
                ncpus, vm_code_size() >> 20, vm_code_route_name(),
                slice >> 20, (unsigned long long)(VM_RAM_SIZE >> 20),
                disk_path ? disk_path : "none");

    boot_harness_config hcfg;
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.ram_size = VM_RAM_SIZE;
    hcfg.ncpus = (unsigned)ncpus;
    hcfg.uart_tx = uart_tap;
    /* Disk: attach read-write, DeviceID=2 (machine also forces 2 on
     * attach). No disk: DeviceID=0, slot probes empty. */
    hcfg.virtio_blk_path = disk_path;
    hcfg.virtio_device_id = disk_path ? 2 : 0;
    hcfg.virtio_blk_readonly = false;
    /* REGISTRATION POINT (v0.3 lane C): boot_harness_config has no
     * virtio-completion / IRQ-raised hook in the current tree. If
     * the machine lane adds one (e.g. hcfg.on_irq_raised +
     * hcfg.on_irq_raised_user), register it here as
     *     hcfg.on_irq_raised = wake_all_cb;
     *     hcfg.on_irq_raised_user = NULL;
     * Contract: the callback must fire WITHOUT the machine lock
     * held (wake_all takes g_lock; vm_send_input nests
     * g_lock -> machine lock, so machine -> g_lock would deadlock).
     * Until then, a_bus_write's SGIR/SPENDSGIR/QueueNotify
     * detection is the completion wake path. */
    g_harness = boot_harness_create(&hcfg);
    if (!g_harness) {
        snprintf(err, (size_t)errlen,
                 "boot_harness_create failed (RAM alloc%s)",
                 disk_path ? " or disk open" : "");
        console_log("[LazyVM] start failed: %s\n", err);
        free(gz); free(kernel); free(dtb); free(initrd);
        stats_set_state(VM_STATE_FAILED, -1);
        pthread_mutex_unlock(&g_lifecycle_lock);
        return -1;
    }
    g_mach = boot_harness_machine(g_harness);
    if (disk_path) {
        uint64_t sectors = sys_virtio_blk_capacity_sectors(g_mach);
        console_log("[LazyVM] virtio-blk attached: %llu sectors "
                    "(%llu MiB), read-write\n",
                    (unsigned long long)sectors,
                    (unsigned long long)(sectors >> 11));
        pthread_mutex_lock(&g_stats_lock);
        g_stats.disk_attached = 1;
        pthread_mutex_unlock(&g_stats_lock);
    }

    char load_err[256] = "";
    if (!boot_harness_load(g_harness, kernel, kernel_len, dtb, dtb_len,
                           initrd, initrd_len, load_err, sizeof(load_err))) {
        snprintf(err, (size_t)errlen, "linux load failed: %s", load_err);
        console_log("[LazyVM] start failed: %s\n", err);
        free(gz); free(kernel); free(dtb); free(initrd);
        teardown_locked();
        stats_set_state(VM_STATE_FAILED, -1);
        pthread_mutex_unlock(&g_lifecycle_lock);
        return -1;
    }
    free(gz); free(kernel); free(dtb); free(initrd);

    boot_cpu_reset reset;
    boot_harness_reset_state(g_harness, &reset);
    g_v[0].entry = reset.pc;
    g_v[0].x0 = reset.x[0];

    uint8_t *rx = vm_code_rx();
    uint8_t *rw = vm_code_rw();
    int dual_map = (rw && rw != rx);
    for (int i = 0; i < ncpus; i++) {
        vcpu *c = &g_v[i];
        vcpu_callbacks(c);
        dbt_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.guest_mem = sys_ram_ptr(g_mach, SYS_RAM_BASE, c->cb.ram_size);
        cfg.guest_base = SYS_RAM_BASE;
        cfg.guest_size = c->cb.ram_size;
        cfg.code_cache = rx + (size_t)i * slice;
        cfg.code_cache_size = slice;
        cfg.code_write_cache = dual_map ? rw + (size_t)i * slice : NULL;
        cfg.icache_flush = vm_icache_flush;
        cfg.code_writable = vm_code_writable;
        cfg.system_mode = true;
        cfg.sys_callbacks = &c->cb;
        cfg.now_ns = vm_now_ns;
        c->ctx = dbt_create(&cfg);
        if (!c->ctx) {
            snprintf(err, (size_t)errlen, "dbt_create failed for cpu%d", i);
            console_log("[LazyVM] start failed: %s\n", err);
            teardown_locked();
            stats_set_state(VM_STATE_FAILED, -1);
            pthread_mutex_unlock(&g_lifecycle_lock);
            return -1;
        }
    }

    pthread_mutex_lock(&g_stats_lock);
    g_stats.state = VM_STATE_RUNNING;
    g_stats.trap = -1;
    g_stats.pc = reset.pc;
    pthread_mutex_unlock(&g_stats_lock);
    t0_store(host_now_ns());

    console_log("[LazyVM] starting cpu0 at pc=0x%llx x0(dtb)=0x%llx "
                "(%d vCPU(s)%s, disk %s)\n",
                (unsigned long long)reset.pc,
                (unsigned long long)reset.x[0], ncpus,
                ncpus > 1 ? ", cpu1 via PSCI CPU_ON" : "",
                disk_path ? "attached" : "none");

    pthread_mutex_lock(&g_lock);
    g_v[0].online = 1;
    g_v[0].started = 1; /* before create; cleared on failure below.
                            Lifecycle lock is held throughout, so no
                            join can observe this before the thread
                            exists. */
    pthread_mutex_unlock(&g_lock);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    int rc = pthread_create(&g_v[0].th, &attr, vcpu_main, &g_v[0]);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        pthread_mutex_lock(&g_lock);
        g_v[0].started = 0;
        g_v[0].online = 0;
        pthread_mutex_unlock(&g_lock);
        snprintf(err, (size_t)errlen, "pthread_create cpu0 failed: %d", rc);
        console_log("[LazyVM] start failed: %s\n", err);
        teardown_locked();
        stats_set_state(VM_STATE_FAILED, -1);
        pthread_mutex_unlock(&g_lifecycle_lock);
        return -1;
    }
    pthread_mutex_unlock(&g_lifecycle_lock);
    return 0;
}

int vm_start(const char *kernel_gz_path, const char *dtb_path,
             const char *initrd_path, char *err, int errlen) {
    return vm_start2(kernel_gz_path, dtb_path, initrd_path, NULL, 1,
                     err, errlen);
}
