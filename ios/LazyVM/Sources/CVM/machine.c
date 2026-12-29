/* LazyDBT system-mode machine model: RAM + PL011 + GICv2 (multicore
 * banked) + generic timer (per-CPU) + virtio-mmio virtio-blk.
 * See machine.h for the memory map and SYS_DESIGN.md for how the DBT
 * core integrates. Deliberately small and exact about the register
 * semantics kernels actually poll; everything else reads as a
 * documented constant or RAZ/WI.
 *
 * Threading (Phase 5): one mutex serialises device/GIC/UART/timer/
 * virtio state. RAM bus accesses are atomic load/store per size and
 * do not take the lock. UART TX and virtio_notify callbacks run
 * under the lock (they must not re-enter; see machine.h). Virtio
 * queue processing runs synchronously on QueueNotify under the
 * lock, DMA-ing directly to/from guest RAM; a peer vCPU writing
 * descriptors concurrently is a guest race, same as hardware.
 */
#define _POSIX_C_SOURCE 200809L
#include "machine.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

/* ---------------- GICv2 ----------------
 * INTIDs 0..15 SGI, 16..31 PPI (per-CPU banked), 32..127 SPI (shared,
 * target-mask routed). State per INTID: enable, priority, config
 * (edge/level for SPI), software-pending latch, line level, active.
 * Pending = sw_pending || (edge ? edge_latch : line). IAR acknowledges
 * the highest-priority (lowest value) pending+enabled INTID targeted
 * at this CPU whose priority is < PMR and < running priority; ack
 * clears pending latches and sets active. EOIR clears active
 * (priority drop + deactivate combined, GICC_CTLR.EOImode=0).
 * gic_best is cached (dirty flag): irq_pending is polled at
 * dispatcher rate and a 128-entry scan per poll measured hot in the
 * Phase 5 Linux profile. */
typedef struct {
    bool enable, sw_pending, edge_latch, line, active, edge_cfg;
    uint8_t priority;
    uint8_t target; /* SPI target CPU mask */
} gic_irq;

typedef struct {
    gic_irq spi[SYS_GIC_INTIDS];              /* only >=32 used */
    gic_irq banked[SYS_MAX_CPUS][32];         /* SGI/PPI per CPU */
    uint8_t sgi_src[SYS_MAX_CPUS][16];        /* SPENDSGIR source mask */
    bool dist_enable;
    struct {
        bool cpu_enable;
        uint8_t pmr, bpr, running_prio;       /* running 0xff = idle */
        int active_id;
        int cached_best;                      /* -1 none, -2 dirty */
    } cpu_if[SYS_MAX_CPUS];
    unsigned ncpus;
} gic;

static gic_irq *irq_ptr(gic *g, unsigned cpu, unsigned id) {
    return id < 32 ? &g->banked[cpu][id] : &g->spi[id];
}
static bool gic_pending(const gic_irq *q) {
    return q->sw_pending || (q->edge_cfg ? q->edge_latch : q->line);
}
static void gic_dirty(gic *g) {
    for (unsigned c = 0; c < SYS_MAX_CPUS; c++)
        g->cpu_if[c].cached_best = -2;
}

/* Highest priority deliverable INTID for cpu, or -1. `for_iar` also
 * requires priority < running priority (preemption rule). */
static int gic_best(gic *g, unsigned cpu, bool for_iar) {
    if (!g->dist_enable || !g->cpu_if[cpu].cpu_enable) return -1;
    if (g->cpu_if[cpu].cached_best != -2 && !for_iar)
        return g->cpu_if[cpu].cached_best;
    int best = -1; unsigned best_prio = 256;
    for (int i = 0; i < SYS_GIC_INTIDS; i++) {
        gic_irq *q = irq_ptr(g, cpu, i);
        if (!q->enable || q->active || !gic_pending(q)) continue;
        if (i >= 32 && !(q->target & (1u << cpu))) continue;
        if (q->priority >= g->cpu_if[cpu].pmr) continue;
        if (q->priority < best_prio) { best_prio = q->priority; best = i; }
    }
    g->cpu_if[cpu].cached_best = best;
    if (for_iar && best >= 0 &&
        g->cpu_if[cpu].running_prio <= irq_ptr(g, cpu, best)->priority)
        return -1;
    return best;
}

static uint32_t gicd_read(gic *g, unsigned cpu, uint32_t off) {
    if (off == 0x000) return g->dist_enable ? 1 : 0;                 /* CTLR */
    if (off == 0x004) /* TYPER: ITLinesNumber + CPU count */
        return (SYS_GIC_INTIDS/32 - 1) | ((g->ncpus - 1) << 5);
    if (off == 0x008) return 0x0200043b;                             /* IIDR */
    if (off >= 0x080 && off < 0x100) return 0;                       /* IGROUPR */
    if (off >= 0x100 && off < 0x180) { /* ISENABLER / ICENABLER */
        unsigned base = ((off & 0x7f) / 4) * 32; uint32_t v = 0;
        for (int i = 0; i < 32 && base + i < SYS_GIC_INTIDS; i++)
            if (irq_ptr(g, cpu, base+i)->enable) v |= 1u << i;
        return v;
    }
    if (off >= 0x200 && off < 0x280) { /* ISPENDR / ICPENDR */
        unsigned base = ((off & 0x7f) / 4) * 32; uint32_t v = 0;
        for (int i = 0; i < 32 && base + i < SYS_GIC_INTIDS; i++)
            if (gic_pending(irq_ptr(g, cpu, base+i))) v |= 1u << i;
        return v;
    }
    if (off >= 0x300 && off < 0x380) { /* ISACTIVER / ICACTIVER */
        unsigned base = ((off & 0x7f) / 4) * 32; uint32_t v = 0;
        for (int i = 0; i < 32 && base + i < SYS_GIC_INTIDS; i++)
            if (irq_ptr(g, cpu, base+i)->active) v |= 1u << i;
        return v;
    }
    if (off >= 0x400 && off < 0x400 + SYS_GIC_INTIDS) { /* IPRIORITYR */
        uint32_t v = 0;
        for (int i = 0; i < 4; i++) {
            unsigned id = off - 0x400 + i;
            if (id < SYS_GIC_INTIDS)
                v |= (uint32_t)irq_ptr(g, cpu, id)->priority << (8*i);
        }
        return v;
    }
    if (off >= 0x800 && off < 0x800 + SYS_GIC_INTIDS) { /* ITARGETSR */
        uint32_t v = 0;
        for (int i = 0; i < 4; i++) {
            unsigned id = off - 0x800 + i;
            if (id < SYS_GIC_INTIDS)
                v |= (uint32_t)(id < 32 ? (1u << cpu)
                                        : g->spi[id].target) << (8*i);
        }
        return v;
    }
    if (off >= 0xc00 && off < 0xc00 + SYS_GIC_INTIDS/4) { /* ICFGR */
        unsigned base = (off - 0xc00) * 4; uint32_t v = 0;
        for (int i = 0; i < 16 && base + i < SYS_GIC_INTIDS; i++)
            if (irq_ptr(g, cpu, base+i)->edge_cfg) v |= 2u << (2*i);
        return v;
    }
    if (off >= 0xf10 && off < 0xf10 + 16) /* CPENDSGIR (read = pending src) */
        return g->sgi_src[cpu][off - 0xf10];
    if (off >= 0xf20 && off < 0xf20 + 16) /* SPENDSGIR */
        return g->sgi_src[cpu][off - 0xf20];
    if (off >= 0xfe0) return 0; /* peripheral/component IDs: RAZ */
    return 0;
}

static void gicd_write(gic *g, unsigned cpu, uint32_t off, uint32_t v) {
    gic_dirty(g);
    if (off == 0x000) { g->dist_enable = v & 1; return; }
    struct { uint32_t lo, hi; int field; } ranges[] = {
        {0x100, 0x140, 0}, {0x180, 0x1c0, 1}, {0x200, 0x240, 2},
        {0x280, 0x2c0, 3}, {0x300, 0x340, 4}, {0x380, 0x3c0, 5},
    };
    for (unsigned r = 0; r < sizeof ranges / sizeof ranges[0]; r++) {
        if (off >= ranges[r].lo && off < ranges[r].hi) {
            unsigned base = (off - ranges[r].lo) * 8;
            for (int i = 0; i < 32 && base + i < SYS_GIC_INTIDS; i++) {
                if (!(v >> i & 1)) continue;
                gic_irq *q = irq_ptr(g, cpu, base + i);
                switch (ranges[r].field) {
                case 0: q->enable = true; break;
                case 1: q->enable = false; break;
                case 2: q->sw_pending = true; break;
                case 3: q->sw_pending = false; q->edge_latch = false; break;
                case 4: q->active = true; break;
                case 5: q->active = false; break;
                }
            }
            return;
        }
    }
    if (off >= 0x400 && off < 0x400 + SYS_GIC_INTIDS) {
        for (int i = 0; i < 4; i++) {
            unsigned id = off - 0x400 + i;
            if (id < SYS_GIC_INTIDS)
                irq_ptr(g, cpu, id)->priority = (v >> (8*i)) & 0xff;
        }
        return;
    }
    if (off >= 0x800 && off < 0x800 + SYS_GIC_INTIDS) {
        for (int i = 0; i < 4; i++) {
            unsigned id = off - 0x800 + i;
            if (id >= 32 && id < SYS_GIC_INTIDS)
                g->spi[id].target = (v >> (8*i)) & 0xff;
        }
        return;
    }
    if (off >= 0xc00 && off < 0xc00 + SYS_GIC_INTIDS/4) {
        unsigned base = (off - 0xc00) * 4;
        for (int i = 0; i < 16 && base + i < SYS_GIC_INTIDS; i++)
            if (base + i >= 32)
                g->spi[base+i].edge_cfg = (v >> (2*i+1)) & 1;
        return;
    }
    if (off == 0xf00) { /* SGIR */
        unsigned id = v & 0xf;
        unsigned filter = (v >> 24) & 3;
        unsigned list = (v >> 16) & 0xff;
        for (unsigned c = 0; c < g->ncpus; c++) {
            bool hit = filter == 0 ? (list >> c & 1)
                     : filter == 1 ? (c != cpu)
                     : filter == 2 ? (c == cpu) : false;
            if (hit) {
                g->banked[c][id].sw_pending = true;
                g->sgi_src[c][id] |= (uint8_t)(1u << cpu);
            }
        }
        return;
    }
    if (off >= 0xf10 && off < 0xf10 + 16) { /* CPENDSGIR */
        unsigned id = off - 0xf10;
        g->sgi_src[cpu][id] &= (uint8_t)~v;
        if (!g->sgi_src[cpu][id])
            g->banked[cpu][id].sw_pending = false;
        return;
    }
    if (off >= 0xf20 && off < 0xf20 + 16) { /* SPENDSGIR */
        unsigned id = off - 0xf20;
        g->sgi_src[cpu][id] |= (uint8_t)v;
        if (v) g->banked[cpu][id].sw_pending = true;
        return;
    }
}

static uint32_t gicc_read(gic *g, unsigned cpu, uint32_t off) {
    switch (off) {
    case 0x000: return g->cpu_if[cpu].cpu_enable ? 1 : 0;  /* CTLR */
    case 0x004: return g->cpu_if[cpu].pmr;                 /* PMR */
    case 0x008: return g->cpu_if[cpu].bpr;                 /* BPR */
    case 0x00c: {                                          /* IAR */
        int id = gic_best(g, cpu, true);
        if (id < 0) return 1023;                           /* spurious */
        gic_irq *q = irq_ptr(g, cpu, id);
        q->active = true;
        q->sw_pending = false;
        q->edge_latch = false;
        if (id < 16) g->sgi_src[cpu][id] = 0;
        g->cpu_if[cpu].running_prio = q->priority;
        g->cpu_if[cpu].active_id = id;
        gic_dirty(g);
        return (uint32_t)id;
    }
    case 0x014: return g->cpu_if[cpu].running_prio;        /* RPR */
    case 0x018: { int id = gic_best(g, cpu, true);
                  return id < 0 ? 1023 : (uint32_t)id; }   /* HPPIR */
    case 0x0fc: return 0x0200043b;                         /* IIDR */
    default: return 0;
    }
}

static void gicc_write(gic *g, unsigned cpu, uint32_t off, uint32_t v) {
    gic_dirty(g);
    switch (off) {
    case 0x000: g->cpu_if[cpu].cpu_enable = v & 1; break;
    case 0x004: g->cpu_if[cpu].pmr = v & 0xff; break;
    case 0x008: g->cpu_if[cpu].bpr = v & 7; break;
    case 0x010: /* EOIR */ case 0x1000: /* DIR */ {
        unsigned id = v & 0x3ff;
        if (id < SYS_GIC_INTIDS) {
            irq_ptr(g, cpu, id)->active = false;
            if ((int)id == g->cpu_if[cpu].active_id) {
                g->cpu_if[cpu].active_id = -1;
                g->cpu_if[cpu].running_prio = 0xff;
            }
        }
        break;
    }
    default: break;
    }
}

/* ---------------- PL011 ---------------- */
#define UART_FIFO 16
#define UART_RXQ 8192
typedef struct {
    uint8_t rx[UART_FIFO]; unsigned rx_head, rx_count;
    uint8_t rxq[UART_RXQ]; unsigned rxq_head, rxq_count; /* host ring */
    uint8_t tx[UART_FIFO]; unsigned tx_head, tx_count;
    bool tx_hold;
    uint32_t cr, lcr_h, imsc, ifls, ibrd, fbrd, ris_latch;
    uint8_t rsr;
} pl011;

/* ---------------- virtio-blk ---------------- */
typedef struct {
    uint32_t device_id, status, queue_sel, int_status;
    uint32_t features_sel, driver_features_sel;
    uint32_t driver_features[2];
    struct { uint32_t num; bool ready; uint64_t desc, avail, used;
             uint16_t last_avail; } q[4];
    uint64_t notify_count[4];
    int fd;                 /* -1 = none / memory-backed */
    uint8_t *mem;           /* caller-owned, not freed */
    uint64_t mem_len;
    bool readonly;
    uint64_t capacity_sectors;
    uint64_t reqs, errors;
    /* v0.3 counters, exposed via sys_virtio_blk_stats2. Updated
     * under the machine lock; read lock-free by the getter. */
    uint64_t read_reqs, write_reqs, flush_reqs, get_id_reqs, other_reqs;
    uint64_t flush_fsync_ns;
    uint64_t suppressed_completions;
    uint64_t irq_raised;
} virtio;

/* ---------------- timer ---------------- */
typedef struct { bool enable, imask; uint64_t cval; } arch_timer;

struct sys_machine {
    sys_config cfg;
    unsigned ncpus;
    uint8_t *ram; uint64_t ram_size;
    gic gic; pl011 uart; virtio vio;
    arch_timer tmr_v[SYS_MAX_CPUS], tmr_p[SYS_MAX_CPUS];
    uint64_t now_ns;
    uint8_t *capture; size_t capture_len, capture_cap;
    pthread_mutex_t lock;
};

/* SPI line (shared) / PPI line (per-CPU). Lock held by caller. */
static void set_line(sys_machine *m, unsigned intid, bool level) {
    gic_irq *q = &m->gic.spi[intid];
    if (level && !q->line && q->edge_cfg) q->edge_latch = true;
    if (q->line != level) { q->line = level; gic_dirty(&m->gic); }
}
static void set_line_cpu(sys_machine *m, unsigned cpu, unsigned intid,
                         bool level) {
    gic_irq *q = irq_ptr(&m->gic, cpu, intid);
    if (level && !q->line && q->edge_cfg) q->edge_latch = true;
    if (q->line != level) { q->line = level; gic_dirty(&m->gic); }
}

/* UART interrupt state -> SPI line. */
static uint32_t uart_ris(sys_machine *m);
static void uart_update_irq(sys_machine *m) {
    pl011 *u = &m->uart;
    set_line(m, SYS_UART_INTID, (uart_ris(m) & u->imsc) != 0 && (u->cr & 1));
}
static uint32_t uart_ris(sys_machine *m) {
    pl011 *u = &m->uart;
    static const unsigned lvl[5] = {2, 4, 8, 12, 14};
    unsigned rx_sel = (u->ifls >> 3) & 7, tx_sel = u->ifls & 7;
    unsigned rx_thr = lvl[rx_sel < 5 ? rx_sel : 2];
    unsigned tx_thr = lvl[tx_sel < 5 ? tx_sel : 2];
    uint32_t ris = u->ris_latch;
    if (u->rx_count >= rx_thr) ris |= 1u << 4;
    if (u->tx_count <= tx_thr) ris |= 1u << 5;
    return ris;
}
static void uart_refill_rx(sys_machine *m) {
    pl011 *u = &m->uart;
    while (u->rx_count < UART_FIFO && u->rxq_count) {
        u->rx[(u->rx_head + u->rx_count) % UART_FIFO] = u->rxq[u->rxq_head];
        u->rxq_head = (u->rxq_head + 1) % UART_RXQ;
        u->rxq_count--;
        u->rx_count++;
    }
    if (u->rx_count) u->ris_latch |= 1u << 6; /* RT: short burst wakes */
}

static void uart_drain_tx(sys_machine *m) {
    pl011 *u = &m->uart;
    if (u->tx_hold) return;
    while (u->tx_count) {
        uint8_t b = u->tx[u->tx_head];
        u->tx_head = (u->tx_head + 1) % UART_FIFO; u->tx_count--;
        if (m->cfg.uart_tx) m->cfg.uart_tx(m->cfg.uart_tx_user, b);
        if (m->capture_len == m->capture_cap) {
            m->capture_cap = m->capture_cap ? m->capture_cap * 2 : 4096;
            m->capture = realloc(m->capture, m->capture_cap);
        }
        if (m->capture) m->capture[m->capture_len++] = b;
    }
}

static uint32_t uart_read(sys_machine *m, uint32_t off) {
    pl011 *u = &m->uart;
    switch (off) {
    case 0x000: { /* DR */
        if (!u->rx_count) return 0;
        uint8_t b = u->rx[u->rx_head];
        u->rx_head = (u->rx_head + 1) % UART_FIFO; u->rx_count--;
        uart_refill_rx(m);
        /* RT clears when the FIFO drains (Linux pl011 handler does
         * not ICR-clear RX/RT; a stuck RT latch wedges the IRQ
         * handler with MIS=RT and empty DR). */
        if (!u->rx_count) u->ris_latch &= ~(1u << 6);
        uart_update_irq(m);
        return b;
    }
    case 0x004: return u->rsr;                       /* RSR */
    case 0x018: {                                    /* FR */
        uint32_t fr = 0;
        if (!u->rx_count) fr |= 1u << 4;             /* RXFE */
        if (u->tx_count == 0) fr |= 1u << 7;         /* TXFE */
        if (u->rx_count == UART_FIFO) fr |= 1u << 6; /* RXFF */
        if (u->tx_count == UART_FIFO) fr |= 1u << 5; /* TXFF */
        if (u->tx_count) fr |= 1u << 3;              /* BUSY */
        return fr;
    }
    case 0x024: return u->ibrd;
    case 0x028: return u->fbrd;
    case 0x02c: return u->lcr_h;
    case 0x030: return u->cr;
    case 0x034: return u->ifls;
    case 0x038: return u->imsc;
    case 0x03c: return uart_ris(m);                  /* RIS */
    case 0x040: return uart_ris(m) & u->imsc;        /* MIS */
    case 0x044: return 0;                            /* ICR write-only */
    case 0x048: return 0;                            /* DMACR */
    case 0xfe0: return 0x11; case 0xfe4: return 0x10;
    case 0xfe8: return 0x14; case 0xfec: return 0x00; /* PeriphID */
    case 0xff0: return 0x0d; case 0xff4: return 0xf0;
    case 0xff8: return 0x05; case 0xffc: return 0xb1; /* PCellID */
    default: return 0;
    }
}

static void uart_write(sys_machine *m, uint32_t off, uint32_t v) {
    pl011 *u = &m->uart;
    switch (off) {
    case 0x000: /* DR */
        if (u->tx_count < UART_FIFO) {
            u->tx[(u->tx_head + u->tx_count) % UART_FIFO] = v & 0xff;
            u->tx_count++;
        }
        uart_drain_tx(m);
        break;
    case 0x004: u->rsr = 0; break;                   /* ECR */
    case 0x024: u->ibrd = v & 0xffff; break;
    case 0x028: u->fbrd = v & 0x3f; break;
    case 0x02c: u->lcr_h = v; break;
    case 0x030: u->cr = v; break;
    case 0x034: u->ifls = v; break;
    case 0x038: u->imsc = v; break;
    case 0x044: u->ris_latch &= ~v; break;           /* ICR */
    default: break;
    }
    uart_update_irq(m);
}

/* ---------------- virtio-mmio + blk ----------------
 * Transport: virtio 1.x mmio (Version=2). One queue (0); QueueNumMax
 * 256 for queue 0, 0 for others. Features offered: VIRTIO_BLK_F_FLUSH
 * (9), VIRTIO_BLK_F_RO (5, when readonly), VIRTIO_F_VERSION_1 (32).
 * No indirect descriptors, no EVENT_IDX: drivers must not use them
 * (not negotiated). Requests complete synchronously on QueueNotify;
 * used ring + InterruptStatus bit0 + SPI line. The SPI is a LEVEL
 * line driven from int_status (asserted until InterruptACK), so
 * the DTB must declare SPI 16 level-high (flags 4), not edge:
 * edge latching in the GIC can drop a completion that lands while
 * the line is already high or the interrupt is masked. Config
 * space: capacity (u64 sectors) at +0x00. */
static uint8_t *ram_host(sys_machine *m, uint64_t pa, uint64_t len) {
    if (pa < SYS_RAM_BASE || pa - SYS_RAM_BASE > m->ram_size ||
        len > m->ram_size - (pa - SYS_RAM_BASE))
        return NULL;
    return m->ram + (pa - SYS_RAM_BASE);
}
static bool blk_io(sys_machine *m, uint64_t sector, uint8_t *buf,
                   uint64_t len, bool write) {
    virtio *v = &m->vio;
    uint64_t off = sector * 512;
    if (sector + len / 512 > v->capacity_sectors || len % 512)
        return false;
    if (v->mem) {
        if (off + len > v->mem_len) return false;
        if (write) memcpy(v->mem + off, buf, len);
        else memcpy(buf, v->mem + off, len);
        return true;
    }
    if (v->fd < 0) return false;
    uint64_t done = 0;
    while (done < len) {
        ssize_t r = write ? pwrite(v->fd, buf + done, len - done,
                                   (off_t)(off + done))
                          : pread(v->fd, buf + done, len - done,
                                  (off_t)(off + done));
        if (r <= 0) return false;
        done += (uint64_t)r;
    }
    return true;
}

/* Process one descriptor chain; returns used length. Status byte
 * always written when the chain shape allows it. */
static uint32_t vio_process_chain(sys_machine *m, unsigned qi,
                                  uint16_t head) {
    virtio *v = &m->vio;
    struct { uint8_t *p; uint32_t len; bool write; } seg[64];
    unsigned nseg = 0;
    uint16_t idx = head;
    for (unsigned step = 0; step < v->q[qi].num && nseg < 64; step++) {
        uint8_t *d = ram_host(m, v->q[qi].desc + (uint64_t)idx * 16, 16);
        if (!d) return 0;
        uint64_t addr; uint32_t len; uint16_t flags, next;
        memcpy(&addr, d, 8); memcpy(&len, d + 8, 4);
        memcpy(&flags, d + 12, 2); memcpy(&next, d + 14, 2);
        if (flags & 4) return 0; /* INDIRECT not negotiated */
        uint8_t *p = ram_host(m, addr, len);
        if (!p && len) return 0;
        seg[nseg].p = p; seg[nseg].len = len;
        seg[nseg].write = (flags & 2) != 0;
        nseg++;
        if (!(flags & 1)) break; /* no NEXT */
        idx = next;
        if (step + 1 >= v->q[qi].num) return 0; /* chain too long */
    }
    if (nseg < 2) return 0;
    /* Header: type u32, reserved u32, sector u64 (readable, 16B).
     * Status: last segment, writable, >= 1B. */
    if (seg[0].write || seg[0].len < 16) return 0;
    if (!seg[nseg-1].write || seg[nseg-1].len < 1) return 0;
    uint32_t type; uint64_t sector;
    memcpy(&type, seg[0].p, 4);
    memcpy(&sector, seg[0].p + 8, 8);
    uint8_t status = 0; /* OK; 1 IOERR, 2 UNSUPP */
    uint32_t used = 1;
    v->reqs++;
    switch (type) {
    case 0: v->read_reqs++; break;
    case 1: v->write_reqs++; break;
    case 4: v->flush_reqs++; break;
    case 8: v->get_id_reqs++; break;
    default: v->other_reqs++; break;
    }
    if (type == 0 || type == 1) { /* IN (read) / OUT (write) */
        bool write = type == 1;
        uint64_t total = 0;
        for (unsigned i = 1; i + 1 < nseg; i++) {
            if (seg[i].write == write) status = 1; /* wrong direction */
            total += seg[i].len;
        }
        if (write && v->readonly) status = 1;
        if (!status && total % 512) status = 1;
        uint64_t done = 0;
        for (unsigned i = 1; i + 1 < nseg && !status; i++) {
            if (!blk_io(m, sector + done / 512, seg[i].p, seg[i].len,
                        write))
                status = 1;
            done += seg[i].len;
        }
        if (!status && !write) used = (uint32_t)total + 1;
    } else if (type == 4) { /* FLUSH */
        if (v->fd >= 0) {
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            if (fsync(v->fd) != 0) status = 1;
            clock_gettime(CLOCK_MONOTONIC, &t1);
            v->flush_fsync_ns += (uint64_t)(
                (int64_t)(t1.tv_sec - t0.tv_sec) * 1000000000LL +
                (int64_t)(t1.tv_nsec - t0.tv_nsec));
        }
        if (!v->mem && v->fd < 0) status = 1;
    } else if (type == 8) { /* GET_ID */
        static const char id[] = "lazydbt-blk";
        uint32_t n = 0;
        for (unsigned i = 1; i + 1 < nseg && n < sizeof id; i++) {
            uint32_t take = seg[i].len;
            if (take > sizeof id - n) take = sizeof id - n;
            memcpy(seg[i].p, id + n, take);
            n += take;
        }
        used = n + 1;
    } else {
        status = 2; /* UNSUPP: discard/write-zeroes not offered */
    }
    if (status) v->errors++;
    seg[nseg-1].p[0] = status;
    return used;
}

static void vio_process_queue(sys_machine *m, unsigned qi) {
    virtio *v = &m->vio;
    if (qi >= 4 || !v->q[qi].ready || !v->q[qi].num) return;
    uint32_t num = v->q[qi].num;
    uint8_t *avail = ram_host(m, v->q[qi].avail, 4 + 2ull * num);
    uint8_t *used = ram_host(m, v->q[qi].used, 4 + 8ull * num);
    if (!avail || !used) return;
    uint64_t completed = 0;
    /* Re-read avail idx per chain: a peer vCPU may submit while a
     * long chain (fsync, big copy) runs on this thread. */
    while (v->q[qi].last_avail !=
           __atomic_load_n((uint16_t *)(avail + 2), __ATOMIC_ACQUIRE)) {
        uint16_t head;
        memcpy(&head, avail + 4 + 2ull * (v->q[qi].last_avail % num), 2);
        uint32_t len = vio_process_chain(m, qi, head);
        uint16_t used_idx;
        memcpy(&used_idx, used + 2, 2);
        uint8_t *elem = used + 4 + 8ull * (used_idx % num);
        uint32_t id32 = head;
        memcpy(elem, &id32, 4);
        memcpy(elem + 4, &len, 4);
        __sync_synchronize();
        used_idx++;
        memcpy(used + 2, &used_idx, 2);
        v->q[qi].last_avail++;
        completed++;
    }
    if (!completed) return;
    /* Interrupt decision must sample avail flags AFTER the used
     * ring update is visible (virtio spec, split-ring notification
     * suppression): the driver clears NO_INTERRUPT and re-checks
     * the used idx before sleeping, so a flags sample taken before
     * the IO (the old code) races that sequence — driver re-enables
     * callbacks, sees no completion yet, sleeps; device completes
     * against the stale NO_INTERRUPT and never interrupts: lost
     * wake until the blk timeout. Barrier orders used-idx publish
     * before the flags read, mirroring the driver's side. */
    __sync_synchronize();
    uint16_t avail_flags =
        __atomic_load_n((uint16_t *)avail, __ATOMIC_ACQUIRE);
    if (!(avail_flags & 1)) { /* NO_INTERRUPT clear: interrupt */
        v->int_status |= 1;
        set_line(m, SYS_VIRTIO_INTID, true);
        v->irq_raised++;
    } else {
        v->suppressed_completions += completed;
    }
}

static uint32_t vio_read(sys_machine *m, uint32_t off) {
    virtio *v = &m->vio;
    switch (off) {
    case 0x000: return 0x74726976; /* Magic "virt" */
    case 0x004: return 2;          /* Version (modern) */
    case 0x008: return v->device_id;
    case 0x00c: return 0x554d4551; /* VendorID "QEMU" (kernels ignore) */
    case 0x010: /* DeviceFeatures by sel */
        if (v->features_sel == 0)
            return (1u << 9) /* FLUSH */ |
                   (v->readonly ? (1u << 5) : 0); /* RO */
        if (v->features_sel == 1) return 1; /* VERSION_1 (bit 32) */
        return 0;
    case 0x034: return v->queue_sel == 0 ? 256 : 0; /* QueueNumMax */
    case 0x044: return v->q[v->queue_sel & 3].ready ? 1 : 0;
    case 0x060: return v->int_status;
    case 0x070: return v->status;
    case 0x0fc: return 0;          /* ConfigGeneration */
    case 0x100: return (uint32_t)v->capacity_sectors;
    case 0x104: return (uint32_t)(v->capacity_sectors >> 32);
    default: return 0;
    }
}
static void vio_write(sys_machine *m, uint32_t off, uint32_t val) {
    virtio *v = &m->vio;
    unsigned qi = v->queue_sel & 3;
    switch (off) {
    case 0x014: v->features_sel = val; break;
    case 0x020: v->driver_features[v->driver_features_sel & 1] = val; break;
    case 0x024: v->driver_features_sel = val; break;
    case 0x030: v->queue_sel = val; break;
    case 0x038: v->q[qi].num = val > 256 ? 256 : val; break;
    case 0x044: v->q[qi].ready = val & 1; break;
    case 0x050: { /* QueueNotify */
        unsigned q = val & 3;
        v->notify_count[q]++;
        vio_process_queue(m, q);
        if (m->cfg.virtio_notify)
            m->cfg.virtio_notify(m->cfg.virtio_notify_user, q);
        break;
    }
    case 0x064: /* InterruptACK */
        v->int_status &= ~val;
        set_line(m, SYS_VIRTIO_INTID, v->int_status != 0);
        break;
    case 0x070: /* Status; 0 = reset */
        v->status = val;
        if (!val) {
            v->int_status = 0;
            v->driver_features[0] = v->driver_features[1] = 0;
            for (int i = 0; i < 4; i++) {
                v->q[i].ready = false;
                v->q[i].last_avail = 0;
            }
            set_line(m, SYS_VIRTIO_INTID, false);
        }
        break;
    case 0x080: v->q[qi].desc  = (v->q[qi].desc & ~0xffffffffULL) | val; break;
    case 0x084: v->q[qi].desc  = (v->q[qi].desc & 0xffffffffULL) | ((uint64_t)val << 32); break;
    case 0x090: v->q[qi].avail = (v->q[qi].avail & ~0xffffffffULL) | val; break;
    case 0x094: v->q[qi].avail = (v->q[qi].avail & 0xffffffffULL) | ((uint64_t)val << 32); break;
    case 0x0a0: v->q[qi].used  = (v->q[qi].used & ~0xffffffffULL) | val; break;
    case 0x0a4: v->q[qi].used  = (v->q[qi].used & 0xffffffffULL) | ((uint64_t)val << 32); break;
    default: break;
    }
}

/* ---------------- machine ---------------- */
sys_machine *sys_create(const sys_config *cfg) {
    sys_machine *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    if (cfg) m->cfg = *cfg; else m->cfg.virtio_device_id = 2;
    m->ncpus = m->cfg.ncpus ? m->cfg.ncpus : 1;
    if (m->ncpus > SYS_MAX_CPUS) m->ncpus = SYS_MAX_CPUS;
    m->ram_size = m->cfg.ram_size ? m->cfg.ram_size : SYS_RAM_DEFAULT;
    /* 4K-aligned: DBT software TLB stores host page pointers with
     * permission flags in the low bits. */
    m->ram = aligned_alloc(4096, (m->ram_size + 4095) & ~4095ull);
    if (m->ram) memset(m->ram, 0, m->ram_size);
    if (!m->ram) { free(m); return NULL; }
    pthread_mutex_init(&m->lock, NULL);
    m->vio.fd = -1;
    m->vio.device_id = m->cfg.virtio_device_id;
    sys_reset(m);
    if (m->cfg.virtio_blk_path &&
        !sys_attach_virtio_blk(m, m->cfg.virtio_blk_path,
                               m->cfg.virtio_blk_readonly)) {
        sys_destroy(m);
        return NULL;
    }
    return m;
}
void sys_destroy(sys_machine *m) {
    if (!m) return;
    if (m->vio.fd >= 0) close(m->vio.fd);
    pthread_mutex_destroy(&m->lock);
    free(m->ram); free(m->capture); free(m);
}
unsigned sys_ncpus(const sys_machine *m) { return m->ncpus; }

void sys_reset(sys_machine *m) {
    pthread_mutex_lock(&m->lock);
    memset(&m->gic, 0, sizeof m->gic);
    m->gic.ncpus = m->ncpus;
    for (int i = 0; i < SYS_GIC_INTIDS; i++) {
        m->gic.spi[i].priority = 0xa0;
        m->gic.spi[i].target = 0x01;
    }
    for (unsigned c = 0; c < SYS_MAX_CPUS; c++) {
        for (int i = 0; i < 32; i++)
            m->gic.banked[c][i].priority = 0xa0;
        m->gic.cpu_if[c].pmr = 0;
        m->gic.cpu_if[c].running_prio = 0xff;
        m->gic.cpu_if[c].active_id = -1;
        m->gic.cpu_if[c].cached_best = -2;
    }
    memset(&m->uart, 0, sizeof m->uart);
    m->uart.cr = 0x300;      /* TXE|RXE, UARTEN=0 at reset */
    m->uart.ifls = 0x12;     /* RX 1/2, TX 1/2 */
    /* Virtio transport resets; backing media stays attached. */
    virtio keep = m->vio;
    memset(&m->vio, 0, sizeof m->vio);
    m->vio.device_id = keep.device_id;
    m->vio.fd = keep.fd;
    m->vio.mem = keep.mem;
    m->vio.mem_len = keep.mem_len;
    m->vio.readonly = keep.readonly;
    m->vio.capacity_sectors = keep.capacity_sectors;
    memset(m->tmr_v, 0, sizeof m->tmr_v);
    memset(m->tmr_p, 0, sizeof m->tmr_p);
    m->now_ns = 0;
    m->capture_len = 0;
    pthread_mutex_unlock(&m->lock);
}

bool sys_attach_virtio_blk(sys_machine *m, const char *path, bool readonly) {
    int fd = open(path, readonly ? O_RDONLY : O_RDWR);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 512) { close(fd); return false; }
    pthread_mutex_lock(&m->lock);
    if (m->vio.fd >= 0) close(m->vio.fd);
    m->vio.fd = fd;
    m->vio.mem = NULL;
    m->vio.mem_len = 0;
    m->vio.readonly = readonly;
    m->vio.capacity_sectors = (uint64_t)st.st_size / 512;
    m->vio.device_id = 2;
    pthread_mutex_unlock(&m->lock);
    return true;
}
bool sys_attach_virtio_blk_mem(sys_machine *m, void *buf, size_t len,
                               bool readonly) {
    if (!buf || len < 512) return false;
    pthread_mutex_lock(&m->lock);
    if (m->vio.fd >= 0) { close(m->vio.fd); m->vio.fd = -1; }
    m->vio.mem = buf;
    m->vio.mem_len = len;
    m->vio.readonly = readonly;
    m->vio.capacity_sectors = len / 512;
    m->vio.device_id = 2;
    pthread_mutex_unlock(&m->lock);
    return true;
}
uint64_t sys_virtio_blk_capacity_sectors(const sys_machine *m) {
    return m->vio.capacity_sectors;
}
void sys_virtio_blk_stats(const sys_machine *m, uint64_t *reqs,
                          uint64_t *errors) {
    if (reqs) *reqs = m->vio.reqs;
    if (errors) *errors = m->vio.errors;
}
void sys_virtio_blk_stats2(const sys_machine *m,
                           sys_virtio_blk_counters *out) {
    /* Lock-free by design: callable from virtio_notify (lock held).
     * Atomic loads keep each field coherent against a concurrent
     * QueueNotify on another vCPU thread. */
    const virtio *v = &m->vio;
#define LD(f) __atomic_load_n(&v->f, __ATOMIC_RELAXED)
    out->reqs = LD(reqs);
    out->errors = LD(errors);
    out->read_reqs = LD(read_reqs);
    out->write_reqs = LD(write_reqs);
    out->flush_reqs = LD(flush_reqs);
    out->get_id_reqs = LD(get_id_reqs);
    out->other_reqs = LD(other_reqs);
    out->flush_fsync_ns = LD(flush_fsync_ns);
    out->suppressed_completions = LD(suppressed_completions);
    out->irq_raised = LD(irq_raised);
    out->notify_count = 0;
    for (int i = 0; i < 4; i++) out->notify_count += LD(notify_count[i]);
#undef LD
}

/* Device windows are 4 KiB-granular registers; access via 32-bit lane.
 * Lock held by caller. */
static bool dev_read32(sys_machine *m, unsigned cpu, uint64_t pa,
                       uint32_t *out) {
    if (pa >= SYS_GICD_BASE && pa < SYS_GICD_BASE + 0x10000) { *out = gicd_read(&m->gic, cpu, pa - SYS_GICD_BASE); return true; }
    if (pa >= SYS_GICC_BASE && pa < SYS_GICC_BASE + 0x10000) { *out = gicc_read(&m->gic, cpu, pa - SYS_GICC_BASE); return true; }
    if (pa >= SYS_UART_BASE && pa < SYS_UART_BASE + 0x1000)  { *out = uart_read(m, pa - SYS_UART_BASE); return true; }
    if (pa >= SYS_VIRTIO_BASE && pa < SYS_VIRTIO_BASE + 0x200) { *out = vio_read(m, pa - SYS_VIRTIO_BASE); return true; }
    return false;
}
static bool dev_write32(sys_machine *m, unsigned cpu, uint64_t pa,
                        uint32_t v) {
    if (pa >= SYS_GICD_BASE && pa < SYS_GICD_BASE + 0x10000) { gicd_write(&m->gic, cpu, pa - SYS_GICD_BASE, v); return true; }
    if (pa >= SYS_GICC_BASE && pa < SYS_GICC_BASE + 0x10000) { gicc_write(&m->gic, cpu, pa - SYS_GICC_BASE, v); return true; }
    if (pa >= SYS_UART_BASE && pa < SYS_UART_BASE + 0x1000)  { uart_write(m, pa - SYS_UART_BASE, v); return true; }
    if (pa >= SYS_VIRTIO_BASE && pa < SYS_VIRTIO_BASE + 0x200) { vio_write(m, pa - SYS_VIRTIO_BASE, v); return true; }
    return false;
}

bool sys_bus_read_cpu(sys_machine *m, unsigned cpu, uint64_t pa,
                      unsigned size, uint64_t *val) {
    *val = 0;
    if (cpu >= SYS_MAX_CPUS) cpu = 0;
    if (pa >= SYS_RAM_BASE && pa - SYS_RAM_BASE + size <= m->ram_size) {
        uint8_t *p = m->ram + (pa - SYS_RAM_BASE);
        switch (size) {
        case 1: *val = __atomic_load_n(p, __ATOMIC_RELAXED); break;
        case 2: *val = __atomic_load_n((uint16_t *)p, __ATOMIC_RELAXED); break;
        case 4: *val = __atomic_load_n((uint32_t *)p, __ATOMIC_RELAXED); break;
        case 8: *val = __atomic_load_n((uint64_t *)p, __ATOMIC_RELAXED); break;
        default: memcpy(val, p, size); break;
        }
        return true;
    }
    pthread_mutex_lock(&m->lock);
    bool ok;
    if (size <= 4) {
        uint32_t w;
        ok = dev_read32(m, cpu, pa & ~3ULL, &w);
        if (ok)
            *val = (w >> (8 * (pa & 3))) &
                   (size == 4 ? 0xffffffffULL : ((1ULL << (8*size)) - 1));
    } else {
        uint32_t lo, hi;
        ok = dev_read32(m, cpu, pa, &lo) && dev_read32(m, cpu, pa + 4, &hi);
        if (ok) *val = lo | ((uint64_t)hi << 32);
    }
    pthread_mutex_unlock(&m->lock);
    return ok;
}
bool sys_bus_write_cpu(sys_machine *m, unsigned cpu, uint64_t pa,
                       unsigned size, uint64_t val) {
    if (cpu >= SYS_MAX_CPUS) cpu = 0;
    if (pa >= SYS_RAM_BASE && pa - SYS_RAM_BASE + size <= m->ram_size) {
        uint8_t *p = m->ram + (pa - SYS_RAM_BASE);
        switch (size) {
        case 1: __atomic_store_n(p, (uint8_t)val, __ATOMIC_RELAXED); break;
        case 2: __atomic_store_n((uint16_t *)p, (uint16_t)val, __ATOMIC_RELAXED); break;
        case 4: __atomic_store_n((uint32_t *)p, (uint32_t)val, __ATOMIC_RELAXED); break;
        case 8: __atomic_store_n((uint64_t *)p, val, __ATOMIC_RELAXED); break;
        default: memcpy(p, &val, size); break;
        }
        return true;
    }
    pthread_mutex_lock(&m->lock);
    bool ok;
    if (size == 4) {
        ok = dev_write32(m, cpu, pa, (uint32_t)val);
    } else if (size < 4) {
        uint32_t w = 0; dev_read32(m, cpu, pa & ~3ULL, &w);
        unsigned sh = 8 * (pa & 3);
        w = (w & ~(((1u << (8*size)) - 1) << sh)) | ((uint32_t)val << sh);
        ok = dev_write32(m, cpu, pa & ~3ULL, w);
    } else {
        ok = dev_write32(m, cpu, pa, (uint32_t)val) &&
             dev_write32(m, cpu, pa + 4, val >> 32);
    }
    pthread_mutex_unlock(&m->lock);
    return ok;
}
bool sys_bus_read(sys_machine *m, uint64_t pa, unsigned size, uint64_t *val) {
    return sys_bus_read_cpu(m, 0, pa, size, val);
}
bool sys_bus_write(sys_machine *m, uint64_t pa, unsigned size, uint64_t val) {
    return sys_bus_write_cpu(m, 0, pa, size, val);
}

uint8_t *sys_ram_ptr(sys_machine *m, uint64_t pa, uint64_t len) {
    if (pa < SYS_RAM_BASE || pa - SYS_RAM_BASE + len > m->ram_size) return NULL;
    return m->ram + (pa - SYS_RAM_BASE);
}
uint64_t sys_ram_size(const sys_machine *m) { return m->ram_size; }
bool sys_load_image(sys_machine *m, uint64_t pa, const void *data, size_t len) {
    uint8_t *p = sys_ram_ptr(m, pa, len);
    if (!p) return false;
    memcpy(p, data, len);
    return true;
}

bool sys_irq_pending(sys_machine *m, unsigned cpu) {
    if (cpu >= SYS_MAX_CPUS) return false;
    pthread_mutex_lock(&m->lock);
    bool r = gic_best(&m->gic, cpu, false) >= 0;
    pthread_mutex_unlock(&m->lock);
    return r;
}
bool sys_fiq_pending(sys_machine *m, unsigned cpu) {
    (void)m; (void)cpu; return false;
}
void sys_set_spi(sys_machine *m, unsigned intid, bool level) {
    if (intid < 32 || intid >= SYS_GIC_INTIDS) return;
    pthread_mutex_lock(&m->lock);
    set_line(m, intid, level);
    pthread_mutex_unlock(&m->lock);
}

/* ---------------- timer ---------------- */
static uint64_t count_now(sys_machine *m) {
    return (uint64_t)((__uint128_t)m->now_ns * SYS_CNTFRQ / 1000000000ULL);
}
static void timer_update(sys_machine *m) {
    uint64_t c = count_now(m);
    for (unsigned cpu = 0; cpu < m->ncpus; cpu++) {
        set_line_cpu(m, cpu, SYS_TIMER_V_INTID,
                     m->tmr_v[cpu].enable && !m->tmr_v[cpu].imask &&
                     c >= m->tmr_v[cpu].cval);
        set_line_cpu(m, cpu, SYS_TIMER_P_INTID,
                     m->tmr_p[cpu].enable && !m->tmr_p[cpu].imask &&
                     c >= m->tmr_p[cpu].cval);
    }
}
void sys_tick(sys_machine *m, uint64_t now_ns) {
    pthread_mutex_lock(&m->lock);
    if (now_ns > m->now_ns) m->now_ns = now_ns;
    timer_update(m);
    pthread_mutex_unlock(&m->lock);
}
uint64_t sys_cntfrq(const sys_machine *m) { (void)m; return SYS_CNTFRQ; }
uint64_t sys_cntvct(sys_machine *m) {
    pthread_mutex_lock(&m->lock);
    uint64_t c = count_now(m);
    pthread_mutex_unlock(&m->lock);
    return c;
}
uint64_t sys_cntpct(sys_machine *m) { return sys_cntvct(m); }
static arch_timer *tmr(sys_machine *m, unsigned cpu, bool virt) {
    if (cpu >= SYS_MAX_CPUS) cpu = 0;
    return virt ? &m->tmr_v[cpu] : &m->tmr_p[cpu];
}
uint64_t sys_timer_read_ctl_cpu(sys_machine *m, unsigned cpu, bool virt) {
    pthread_mutex_lock(&m->lock);
    arch_timer *t = tmr(m, cpu, virt);
    uint64_t v = (t->enable ? 1 : 0) | (t->imask ? 2 : 0);
    if (t->enable && count_now(m) >= t->cval) v |= 4; /* ISTATUS */
    pthread_mutex_unlock(&m->lock);
    return v;
}
void sys_timer_write_ctl_cpu(sys_machine *m, unsigned cpu, bool virt,
                             uint64_t v) {
    pthread_mutex_lock(&m->lock);
    arch_timer *t = tmr(m, cpu, virt);
    t->enable = v & 1; t->imask = v & 2;
    timer_update(m);
    pthread_mutex_unlock(&m->lock);
}
uint64_t sys_timer_read_cval_cpu(sys_machine *m, unsigned cpu, bool virt) {
    pthread_mutex_lock(&m->lock);
    uint64_t v = tmr(m, cpu, virt)->cval;
    pthread_mutex_unlock(&m->lock);
    return v;
}
void sys_timer_write_cval_cpu(sys_machine *m, unsigned cpu, bool virt,
                              uint64_t v) {
    pthread_mutex_lock(&m->lock);
    tmr(m, cpu, virt)->cval = v;
    timer_update(m);
    pthread_mutex_unlock(&m->lock);
}
void sys_timer_write_tval_cpu(sys_machine *m, unsigned cpu, bool virt,
                              uint64_t v) {
    pthread_mutex_lock(&m->lock);
    tmr(m, cpu, virt)->cval = count_now(m) + (int64_t)(int32_t)v;
    timer_update(m);
    pthread_mutex_unlock(&m->lock);
}
int64_t sys_timer_read_tval_cpu(sys_machine *m, unsigned cpu, bool virt) {
    pthread_mutex_lock(&m->lock);
    int64_t v = (int64_t)(tmr(m, cpu, virt)->cval - count_now(m));
    pthread_mutex_unlock(&m->lock);
    return v;
}
uint64_t sys_timer_read_ctl(sys_machine *m, bool virt) {
    return sys_timer_read_ctl_cpu(m, 0, virt);
}
void sys_timer_write_ctl(sys_machine *m, bool virt, uint64_t v) {
    sys_timer_write_ctl_cpu(m, 0, virt, v);
}
uint64_t sys_timer_read_cval(sys_machine *m, bool virt) {
    return sys_timer_read_cval_cpu(m, 0, virt);
}
void sys_timer_write_cval(sys_machine *m, bool virt, uint64_t v) {
    sys_timer_write_cval_cpu(m, 0, virt, v);
}
void sys_timer_write_tval(sys_machine *m, bool virt, uint64_t v) {
    sys_timer_write_tval_cpu(m, 0, virt, v);
}
int64_t sys_timer_read_tval(sys_machine *m, bool virt) {
    return sys_timer_read_tval_cpu(m, 0, virt);
}
uint64_t sys_next_deadline_ns_cpu(sys_machine *m, unsigned cpu) {
    pthread_mutex_lock(&m->lock);
    uint64_t best = UINT64_MAX, c = count_now(m);
    arch_timer *ts[2] = {tmr(m, cpu, true), tmr(m, cpu, false)};
    for (int i = 0; i < 2; i++) {
        if (!ts[i]->enable || ts[i]->imask) continue;
        if (ts[i]->cval <= c) { best = m->now_ns; break; }
        uint64_t ns = (uint64_t)((__uint128_t)ts[i]->cval * 1000000000ULL /
                                 SYS_CNTFRQ);
        if (ns < best) best = ns;
    }
    pthread_mutex_unlock(&m->lock);
    return best;
}
uint64_t sys_next_deadline_ns(sys_machine *m) {
    uint64_t best = UINT64_MAX;
    for (unsigned cpu = 0; cpu < m->ncpus; cpu++) {
        uint64_t d = sys_next_deadline_ns_cpu(m, cpu);
        if (d < best) best = d;
    }
    return best;
}

/* ---------------- UART host side ---------------- */
void sys_uart_rx_inject(sys_machine *m, const uint8_t *data, size_t len) {
    pthread_mutex_lock(&m->lock);
    pl011 *u = &m->uart;
    for (size_t i = 0; i < len; i++) {
        if (u->rxq_count == UART_RXQ) {
            u->rsr |= 1u << 3; u->ris_latch |= 1u << 10; break; /* OE */
        }
        u->rxq[(u->rxq_head + u->rxq_count) % UART_RXQ] = data[i];
        u->rxq_count++;
    }
    uart_refill_rx(m);
    uart_update_irq(m);
    pthread_mutex_unlock(&m->lock);
}
size_t sys_uart_capture(sys_machine *m, const uint8_t **ptr) {
    *ptr = m->capture; return m->capture_len;
}
void sys_uart_capture_clear(sys_machine *m) {
    pthread_mutex_lock(&m->lock);
    m->capture_len = 0;
    pthread_mutex_unlock(&m->lock);
}
void sys_uart_set_tx_hold(sys_machine *m, bool hold) {
    pthread_mutex_lock(&m->lock);
    m->uart.tx_hold = hold;
    if (!hold) { uart_drain_tx(m); uart_update_irq(m); }
    pthread_mutex_unlock(&m->lock);
}

void sys_debug_uart_gic(sys_machine *m, char *buf, size_t len) {
    pthread_mutex_lock(&m->lock);
    pl011 *u = &m->uart;
    gic_irq *q = &m->gic.spi[SYS_UART_INTID];
    snprintf(buf, len,
        "uart cr=0x%x imsc=0x%x ris=0x%x mis=0x%x rx_count=%u rxq=%u "
        "tx_count=%u ifls=0x%x | gic dist=%d cpu_en=%d pmr=0x%x "
        "spi33 en=%d active=%d line=%d edge=%d latch=%d swpend=%d "
        "target=0x%x prio=0x%x best=%d running_prio=0x%x active_id=%d best_iar=%d timer27 en=%d line=%d prio=0x%x active=%d",
        u->cr, u->imsc, uart_ris(m), uart_ris(m) & u->imsc,
        u->rx_count, u->rxq_count, u->tx_count, u->ifls,
        m->gic.dist_enable, m->gic.cpu_if[0].cpu_enable,
        m->gic.cpu_if[0].pmr, q->enable, q->active, q->line,
        q->edge_cfg, q->edge_latch, q->sw_pending, q->target,
        q->priority, gic_best(&m->gic, 0, false),
        m->gic.cpu_if[0].running_prio, m->gic.cpu_if[0].active_id,
        gic_best(&m->gic, 0, true),
        m->gic.banked[0][27].enable, m->gic.banked[0][27].line,
        m->gic.banked[0][27].priority, m->gic.banked[0][27].active);
    pthread_mutex_unlock(&m->lock);
}
