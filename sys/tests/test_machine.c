/* Host unit tests for sys/machine.c. Build+run: make -C sys test */
#include "../machine.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int pass, fail;
#define CHECK(cond, name) do { if (cond) pass++; else { fail++; \
    printf("FAIL %s:%d %s\n", __FILE__, __LINE__, name); } } while (0)
#define R32(m,a) ({ uint64_t v=0; sys_bus_read(m,a,4,&v); (uint32_t)v; })
#define W32(m,a,v) sys_bus_write(m,a,4,v)

static void gic_setup(sys_machine *m) {
    W32(m, SYS_GICD_BASE + 0x000, 1);          /* dist enable */
    W32(m, SYS_GICC_BASE + 0x004, 0xf0);       /* PMR */
    W32(m, SYS_GICC_BASE + 0x000, 1);          /* cpu enable */
}
static void gic_enable(sys_machine *m, unsigned id, unsigned prio) {
    uint64_t v; sys_bus_read(m, SYS_GICD_BASE + 0x400 + (id & ~3u), 4, &v);
    v = (v & ~(0xffULL << (8*(id&3)))) | ((uint64_t)prio << (8*(id&3)));
    W32(m, SYS_GICD_BASE + 0x400 + (id & ~3u), (uint32_t)v);
    W32(m, SYS_GICD_BASE + 0x100 + 4*(id/32), 1u << (id%32)); /* ISENABLER */
}

int main(void) {
    sys_machine *m = sys_create(NULL);
    CHECK(m != NULL, "create");
    uint64_t v;

    /* RAM */
    CHECK(sys_bus_write(m, SYS_RAM_BASE, 8, 0x1122334455667788ULL), "ram w64");
    CHECK(sys_bus_read(m, SYS_RAM_BASE, 8, &v) && v == 0x1122334455667788ULL, "ram r64");
    CHECK(sys_bus_read(m, SYS_RAM_BASE + 2, 2, &v) && v == 0x5566, "ram r16 lane");
    CHECK(!sys_bus_read(m, 0x1000, 4, &v), "unmapped read fails");
    CHECK(!sys_bus_write(m, SYS_RAM_BASE + sys_ram_size(m), 4, 1), "past RAM fails");
    CHECK(sys_load_image(m, SYS_RAM_BASE + 0x1000, "IMG!", 4), "load image");
    CHECK(sys_ram_ptr(m, SYS_RAM_BASE + 0x1000, 4)[0] == 'I', "ram ptr");

    /* UART TX capture + FR */
    W32(m, SYS_UART_BASE + 0x030, 0x301); /* UARTEN|TXE|RXE */
    for (const char *s = "Hi\n"; *s; s++) W32(m, SYS_UART_BASE, (uint8_t)*s);
    const uint8_t *cap; size_t n = sys_uart_capture(m, &cap);
    CHECK(n == 3 && !memcmp(cap, "Hi\n", 3), "uart tx capture");
    CHECK(R32(m, SYS_UART_BASE + 0x018) & (1u<<7), "FR TXFE after drain");
    CHECK(R32(m, SYS_UART_BASE + 0x018) & (1u<<4), "FR RXFE empty");
    CHECK(R32(m, SYS_UART_BASE + 0xfe0) == 0x11, "PL011 PeriphID0");
    CHECK(R32(m, SYS_UART_BASE + 0xff0) == 0x0d, "PL011 PCellID0");

    /* UART RX + interrupt through GIC */
    gic_setup(m); gic_enable(m, SYS_UART_INTID, 0x80);
    W32(m, SYS_UART_BASE + 0x038, (1u<<4)|(1u<<6)); /* IMSC RX|RT */
    sys_uart_rx_inject(m, (const uint8_t*)"abc", 3);
    CHECK(!(R32(m, SYS_UART_BASE + 0x018) & (1u<<4)), "FR RXFE clear with data");
    CHECK(R32(m, SYS_UART_BASE + 0x040) != 0, "MIS asserted");
    CHECK(sys_irq_pending(m, 0), "uart irq pending at GIC");
    CHECK(R32(m, SYS_GICC_BASE + 0x00c) == SYS_UART_INTID, "IAR ack uart");
    CHECK(!sys_irq_pending(m, 0), "no re-pending while active");
    CHECK(R32(m, SYS_UART_BASE) == 'a', "DR rx a");
    CHECK(R32(m, SYS_UART_BASE) == 'b', "DR rx b");
    CHECK(R32(m, SYS_UART_BASE) == 'c', "DR rx c");
    W32(m, SYS_UART_BASE + 0x044, 0x7ff); /* ICR all */
    W32(m, SYS_GICC_BASE + 0x010, SYS_UART_INTID); /* EOIR */
    CHECK(!sys_irq_pending(m, 0), "irq clear after drain+EOI");

    /* TX FIFO full with hold */
    sys_uart_set_tx_hold(m, true);
    for (int i = 0; i < 16; i++) W32(m, SYS_UART_BASE, 'x');
    CHECK(R32(m, SYS_UART_BASE + 0x018) & (1u<<5), "FR TXFF when held full");
    sys_uart_set_tx_hold(m, false);
    CHECK(R32(m, SYS_UART_BASE + 0x018) & (1u<<7), "FR TXFE after release");

    /* GIC priority + PMR + SGI + spurious */
    gic_enable(m, 40, 0x90); gic_enable(m, 41, 0x70); /* 41 higher prio */
    W32(m, SYS_GICD_BASE + 0x200 + 4, (1u<<8)|(1u<<9)); /* ISPENDR SPIs 40,41 */
    CHECK(sys_irq_pending(m, 0), "spi pending");
    CHECK(R32(m, SYS_GICC_BASE + 0x018) == 41, "HPPIR highest priority");
    CHECK(R32(m, SYS_GICC_BASE + 0x00c) == 41, "IAR 41 first");
    CHECK(R32(m, SYS_GICC_BASE + 0x014) == 0x70, "RPR running priority");
    W32(m, SYS_GICC_BASE + 0x010, 41);
    CHECK(R32(m, SYS_GICC_BASE + 0x00c) == 40, "IAR 40 next");
    W32(m, SYS_GICC_BASE + 0x010, 40);
    CHECK(R32(m, SYS_GICC_BASE + 0x00c) == 1023, "IAR spurious 1023");
    W32(m, SYS_GICC_BASE + 0x004, 0x60); /* PMR below both prios */
    W32(m, SYS_GICD_BASE + 0x200 + 4, 1u<<8);
    CHECK(!sys_irq_pending(m, 0), "PMR masks pending");
    W32(m, SYS_GICC_BASE + 0x004, 0xf0);
    CHECK(sys_irq_pending(m, 0), "PMR unmask re-pends");
    W32(m, SYS_GICD_BASE + 0x280 + 4, 1u<<8); /* ICPENDR */
    CHECK(!sys_irq_pending(m, 0), "ICPENDR clears");
    gic_enable(m, 5, 0x80); /* SGI 5 */
    W32(m, SYS_GICD_BASE + 0xf00, (1u<<16) | 5); /* SGIR cpu0, id5 */
    CHECK(R32(m, SYS_GICC_BASE + 0x00c) == 5, "SGI ack");
    W32(m, SYS_GICC_BASE + 0x010, 5);
    /* disable */
    W32(m, SYS_GICD_BASE + 0x180 + 4, 1u<<9); /* ICENABLER SPI41 */
    W32(m, SYS_GICD_BASE + 0x200 + 4, 1u<<9);
    CHECK(!sys_irq_pending(m, 0), "disabled SPI not pending");
    CHECK((R32(m, SYS_GICD_BASE + 0x004) & 0x1f) == 3, "TYPER ITLines 128 ids");

    /* Edge-triggered SPI latches */
    W32(m, SYS_GICD_BASE + 0xc00 + 4*(42/16), 2u << (2*(42%16))); /* ICFGR edge */
    gic_enable(m, 42, 0x80);
    sys_set_spi(m, 42, true); sys_set_spi(m, 42, false);
    CHECK(sys_irq_pending(m, 0), "edge SPI latched after pulse");
    CHECK(R32(m, SYS_GICC_BASE + 0x00c) == 42, "edge ack");
    W32(m, SYS_GICC_BASE + 0x010, 42);
    CHECK(!sys_irq_pending(m, 0), "edge cleared by ack");

    /* Timer: virtual PPI 27 */
    gic_enable(m, SYS_TIMER_V_INTID, 0x80);
    sys_tick(m, 1000000000ULL); /* t=1s */
    CHECK(sys_cntvct(m) == SYS_CNTFRQ, "CNTVCT 1s");
    CHECK(sys_cntfrq(m) == 62500000ULL, "CNTFRQ");
    sys_timer_write_tval(m, true, (int32_t)(SYS_CNTFRQ/100)); /* +10ms */
    sys_timer_write_ctl(m, true, 1);
    CHECK(!(sys_timer_read_ctl(m, true) & 4), "ISTATUS clear before expiry");
    CHECK(!sys_irq_pending(m, 0), "timer not pending early");
    CHECK(sys_next_deadline_ns(m) == 1010000000ULL, "next deadline");
    sys_tick(m, 1010000000ULL);
    CHECK(sys_timer_read_ctl(m, true) & 4, "ISTATUS at expiry");
    CHECK(sys_irq_pending(m, 0), "timer PPI pending");
    CHECK(R32(m, SYS_GICC_BASE + 0x00c) == SYS_TIMER_V_INTID, "timer ack");
    sys_timer_write_ctl(m, true, 0); /* disable in handler */
    W32(m, SYS_GICC_BASE + 0x010, SYS_TIMER_V_INTID);
    CHECK(!sys_irq_pending(m, 0), "timer irq clear");
    /* IMASK suppresses line but not ISTATUS */
    sys_timer_write_tval(m, true, -1000);
    sys_timer_write_ctl(m, true, 1|2);
    sys_tick(m, 1020000000ULL);
    CHECK(sys_timer_read_ctl(m, true) & 4, "ISTATUS with IMASK");
    CHECK(!sys_irq_pending(m, 0), "IMASK suppresses PPI");
    CHECK(sys_timer_read_tval(m, true) < 0, "TVAL negative after expiry");

    /* Virtio-mmio probe + notify */
    CHECK(R32(m, SYS_VIRTIO_BASE + 0x000) == 0x74726976, "virtio magic");
    CHECK(R32(m, SYS_VIRTIO_BASE + 0x004) == 2, "virtio version 2");
    CHECK(R32(m, SYS_VIRTIO_BASE + 0x008) == 2, "virtio device id blk");
    CHECK(R32(m, SYS_VIRTIO_BASE + 0x034) == 256, "QueueNumMax");
    W32(m, SYS_VIRTIO_BASE + 0x070, 1|2|8); /* ACK|DRIVER|FEATURES_OK */
    CHECK(R32(m, SYS_VIRTIO_BASE + 0x070) == 0xb, "virtio status");
    W32(m, SYS_VIRTIO_BASE + 0x030, 0);     /* QueueSel 0 */
    W32(m, SYS_VIRTIO_BASE + 0x038, 128);   /* QueueNum */
    W32(m, SYS_VIRTIO_BASE + 0x080, 0x1000);
    W32(m, SYS_VIRTIO_BASE + 0x084, 0);
    W32(m, SYS_VIRTIO_BASE + 0x044, 1);     /* QueueReady */
    CHECK(R32(m, SYS_VIRTIO_BASE + 0x044) == 1, "QueueReady readback");
    W32(m, SYS_VIRTIO_BASE + 0x050, 0);     /* QueueNotify */
    CHECK(R32(m, SYS_VIRTIO_BASE + 0x060) == 0, "no spurious virtio irq");

    /* ---- Phase 5: multicore GIC/timer, UART RX queue, virtio-blk ---- */
    {
        sys_config cfg; memset(&cfg, 0, sizeof cfg);
        cfg.ncpus = 2;
        sys_machine *m2 = sys_create(&cfg);
        CHECK(m2 && sys_ncpus(m2) == 2, "smp create 2 cpus");
        /* TYPER CPU count field */
        CHECK(((R32(m2, SYS_GICD_BASE + 0x004) >> 5) & 7) == 1,
              "GICD TYPER 2 cpus");
        W32(m2, SYS_GICD_BASE + 0x000, 1);
        /* Per-CPU GICC enable via cpu-tagged bus access */
        uint64_t vv;
        sys_bus_write_cpu(m2, 1, SYS_GICC_BASE + 0x004, 4, 0xff);
        sys_bus_write_cpu(m2, 1, SYS_GICC_BASE + 0x000, 4, 1);
        sys_bus_write_cpu(m2, 0, SYS_GICC_BASE + 0x004, 4, 0xff);
        sys_bus_write_cpu(m2, 0, SYS_GICC_BASE + 0x000, 4, 1);
        /* Banked SGI enable: enable SGI1 on cpu1 only */
        sys_bus_write_cpu(m2, 1, SYS_GICD_BASE + 0x100, 4, 1u << 1);
        sys_bus_read_cpu(m2, 0, SYS_GICD_BASE + 0x100, 4, &vv);
        CHECK(!(vv & (1u << 1)), "SGI enable banked (cpu0 clear)");
        sys_bus_read_cpu(m2, 1, SYS_GICD_BASE + 0x100, 4, &vv);
        CHECK(vv & (1u << 1), "SGI enable banked (cpu1 set)");
        /* ITARGETSR banked reads as own cpu */
        sys_bus_read_cpu(m2, 1, SYS_GICD_BASE + 0x800, 4, &vv);
        CHECK((vv & 0xff) == 2, "ITARGETSR SGI reads cpu1 mask");
        /* SGIR from cpu0 to cpu1 SGI1 */
        sys_bus_write_cpu(m2, 0, SYS_GICD_BASE + 0xF00, 4, (2u << 16) | 1);
        CHECK(sys_irq_pending(m2, 1), "SGI pending on cpu1");
        CHECK(!sys_irq_pending(m2, 0), "SGI not pending on cpu0");
        sys_bus_read_cpu(m2, 1, SYS_GICC_BASE + 0x00c, 4, &vv);
        CHECK((vv & 0x3ff) == 1, "cpu1 IAR SGI1");
        sys_bus_write_cpu(m2, 1, SYS_GICC_BASE + 0x010, 4, vv);
        /* SPI target mask: UART SPI33 targeted at cpu1 only */
        gic_enable(m2, SYS_UART_INTID, 0x80);
        W32(m2, SYS_GICD_BASE + 0x800 + (SYS_UART_INTID & ~3u),
            2u << (8 * (SYS_UART_INTID & 3)));
        W32(m2, SYS_UART_BASE + 0x030, 0x301);
        W32(m2, SYS_UART_BASE + 0x038, (1u<<4)|(1u<<6));
        sys_uart_rx_inject(m2, (const uint8_t*)"x", 1);
        CHECK(sys_irq_pending(m2, 1), "SPI routed to cpu1");
        CHECK(!sys_irq_pending(m2, 0), "SPI not routed to cpu0");
        /* UART RX queue: 64 bytes in, FIFO refills as drained */
        char big[64]; for (int i = 0; i < 64; i++) big[i] = (char)('A' + i % 26);
        sys_uart_rx_inject(m2, (const uint8_t*)big, 64);
        int rxok = (R32(m2, SYS_UART_BASE) == 'x');
        for (int i = 0; i < 64; i++)
            if (R32(m2, SYS_UART_BASE) != (uint32_t)big[i]) rxok = 0;
        CHECK(rxok, "uart rx queue 65 bytes no truncation");
        /* RT/RX IRQ deasserts once FIFO drained (pl011 handler
         * relies on this; stuck RT wedged Linux IRQ handler). */
        CHECK((R32(m2, SYS_UART_BASE + 0x040) & 0x50) == 0,
              "uart MIS RX/RT clear after drain");
        CHECK(!sys_irq_pending(m2, 1), "uart SPI deasserted after drain");
        /* Per-CPU timer: cpu1 virtual timer fires PPI27 on cpu1 only */
        sys_bus_write_cpu(m2, 1, SYS_GICD_BASE + 0x100, 4, 1u << 27);
        sys_timer_write_tval_cpu(m2, 1, true, 1000);
        sys_timer_write_ctl_cpu(m2, 1, true, 1); /* ENABLE */
        sys_tick(m2, 100000000ULL); /* 100ms > 1000 ticks @62.5MHz */
        CHECK(sys_irq_pending(m2, 1), "cpu1 timer PPI pending");
        sys_bus_read_cpu(m2, 1, SYS_GICC_BASE + 0x00c, 4, &vv);
        CHECK((vv & 0x3ff) == 27, "cpu1 IAR timer PPI27");
        sys_timer_write_ctl_cpu(m2, 1, true, 0);
        sys_destroy(m2);
    }
    {
        /* virtio-blk over caller memory: queue, chains, IRQ, errors */
        static uint8_t img[64 * 512];
        for (int i = 0; i < (int)sizeof img; i++) img[i] = (uint8_t)(i >> 9);
        sys_machine *m3 = sys_create(NULL);
        CHECK(sys_attach_virtio_blk_mem(m3, img, sizeof img, false),
              "blk mem attach");
        CHECK(sys_virtio_blk_capacity_sectors(m3) == 64, "blk capacity");
        CHECK(R32(m3, SYS_VIRTIO_BASE + 0x008) == 2, "blk deviceid 2");
        CHECK(R32(m3, SYS_VIRTIO_BASE + 0x100) == 64, "blk config capacity");
        gic_setup(m3); gic_enable(m3, SYS_VIRTIO_INTID, 0x80);
        W32(m3, SYS_GICD_BASE + 0x800 + (SYS_VIRTIO_INTID & ~3u),
            1u << (8 * (SYS_VIRTIO_INTID & 3)));
        W32(m3, SYS_VIRTIO_BASE + 0x070, 0);
        W32(m3, SYS_VIRTIO_BASE + 0x070, 1|2);
        W32(m3, SYS_VIRTIO_BASE + 0x014, 0);
        CHECK(R32(m3, SYS_VIRTIO_BASE + 0x010) & (1u<<9), "blk FLUSH feature");
        W32(m3, SYS_VIRTIO_BASE + 0x014, 1);
        CHECK(R32(m3, SYS_VIRTIO_BASE + 0x010) & 1, "VERSION_1 feature");
        W32(m3, SYS_VIRTIO_BASE + 0x024, 0);
        W32(m3, SYS_VIRTIO_BASE + 0x020, 1u<<9);
        W32(m3, SYS_VIRTIO_BASE + 0x024, 1);
        W32(m3, SYS_VIRTIO_BASE + 0x020, 1);
        W32(m3, SYS_VIRTIO_BASE + 0x070, 1|2|8);
        CHECK(R32(m3, SYS_VIRTIO_BASE + 0x070) & 8, "FEATURES_OK kept");
        /* Queue in guest RAM at +0x10000: desc/avail/used/bufs */
        uint64_t q = SYS_RAM_BASE + 0x10000;
        W32(m3, SYS_VIRTIO_BASE + 0x030, 0);
        W32(m3, SYS_VIRTIO_BASE + 0x038, 16);
        W32(m3, SYS_VIRTIO_BASE + 0x080, (uint32_t)q);
        W32(m3, SYS_VIRTIO_BASE + 0x084, (uint32_t)(q >> 32));
        W32(m3, SYS_VIRTIO_BASE + 0x090, (uint32_t)(q + 0x1000));
        W32(m3, SYS_VIRTIO_BASE + 0x094, (uint32_t)(q >> 32));
        W32(m3, SYS_VIRTIO_BASE + 0x0A0, (uint32_t)(q + 0x2000));
        W32(m3, SYS_VIRTIO_BASE + 0x0A4, (uint32_t)(q >> 32));
        W32(m3, SYS_VIRTIO_BASE + 0x044, 1);
        W32(m3, SYS_VIRTIO_BASE + 0x070, 1|2|8|4);
        uint8_t *ram = sys_ram_ptr(m3, SYS_RAM_BASE, 0x20000);
        /* helper via macros on ram offsets */
        #define RAMOFF(a) ((a) - SYS_RAM_BASE)
        /* read sector 3 into q+0x3000, status q+0x4000 */
        uint64_t hdr = q + 0x3800, data = q + 0x3000, stat = q + 0x4000;
        memset(ram + RAMOFF(hdr), 0, 16);
        ram[RAMOFF(hdr)] = 0; /* type IN */
        memcpy(ram + RAMOFF(hdr) + 8, &(uint64_t){3}, 8);
        struct { uint64_t a; uint32_t l; uint16_t f, n; } dsc[3] = {
            {hdr, 16, 1, 1}, {data, 512, 1|2, 2}, {stat, 1, 2, 0}};
        memcpy(ram + RAMOFF(q), dsc, sizeof dsc);
        ram[RAMOFF(stat)] = 0xff;
        memset(ram + RAMOFF(q + 0x1000), 0, 64);
        memset(ram + RAMOFF(q + 0x2000), 0, 64);
        ram[RAMOFF(q + 0x1000) + 4] = 0; /* avail ring[0]=head 0 */
        ram[RAMOFF(q + 0x1000) + 2] = 1; /* avail idx=1 */
        W32(m3, SYS_VIRTIO_BASE + 0x050, 0); /* notify */
        CHECK(ram[RAMOFF(stat)] == 0, "blk read status ok");
        CHECK(ram[RAMOFF(data)] == 3 && ram[RAMOFF(data) + 511] == 3,
              "blk read sector data");
        CHECK(ram[RAMOFF(q + 0x2000) + 2] == 1, "blk used idx 1");
        uint32_t usedlen; memcpy(&usedlen, ram + RAMOFF(q + 0x2000) + 8, 4);
        CHECK(usedlen == 513, "blk used len 513");
        CHECK(R32(m3, SYS_VIRTIO_BASE + 0x060) & 1, "blk int status");
        CHECK(sys_irq_pending(m3, 0), "blk SPI pending");
        CHECK(R32(m3, SYS_GICC_BASE + 0x00c) == SYS_VIRTIO_INTID,
              "blk IAR 48");
        W32(m3, SYS_VIRTIO_BASE + 0x064, 1); /* InterruptACK */
        CHECK(R32(m3, SYS_VIRTIO_BASE + 0x060) == 0, "blk int acked");
        /* write sector 4 pattern, flush, verify backing */
        for (int i = 0; i < 512; i++) ram[RAMOFF(data) + i] = 0x5a;
        ram[RAMOFF(hdr)] = 1; /* OUT */
        memcpy(ram + RAMOFF(hdr) + 8, &(uint64_t){4}, 8);
        dsc[1].f = 1; /* data readable */
        memcpy(ram + RAMOFF(q), dsc, sizeof dsc);
        ram[RAMOFF(stat)] = 0xff;
        ram[RAMOFF(q + 0x1000) + 4 + 2] = 0;
        ram[RAMOFF(q + 0x1000) + 2] = 2;
        W32(m3, SYS_VIRTIO_BASE + 0x050, 0);
        CHECK(ram[RAMOFF(stat)] == 0 && img[4 * 512] == 0x5a &&
              img[4 * 512 + 511] == 0x5a, "blk write backing");
        ram[RAMOFF(hdr)] = 4; /* FLUSH, header+status only */
        dsc[0].n = 2;
        memcpy(ram + RAMOFF(q), dsc, sizeof dsc);
        ram[RAMOFF(stat)] = 0xff;
        ram[RAMOFF(q + 0x1000) + 4 + 4] = 0;
        ram[RAMOFF(q + 0x1000) + 2] = 3;
        W32(m3, SYS_VIRTIO_BASE + 0x050, 0);
        CHECK(ram[RAMOFF(stat)] == 0, "blk flush ok");
        /* out of range -> IOERR */
        ram[RAMOFF(hdr)] = 0;
        memcpy(ram + RAMOFF(hdr) + 8, &(uint64_t){1000}, 8);
        dsc[0].n = 1; dsc[1].f = 1|2;
        memcpy(ram + RAMOFF(q), dsc, sizeof dsc);
        ram[RAMOFF(stat)] = 0xff;
        ram[RAMOFF(q + 0x1000) + 4 + 6] = 0;
        ram[RAMOFF(q + 0x1000) + 2] = 4;
        W32(m3, SYS_VIRTIO_BASE + 0x050, 0);
        CHECK(ram[RAMOFF(stat)] == 1, "blk oob IOERR");
        uint64_t reqs, errs;
        sys_virtio_blk_stats(m3, &reqs, &errs);
        CHECK(reqs == 4 && errs == 1, "blk stats reqs/errors");
        sys_destroy(m3);
    }

    /* Reset restores */
    sys_reset(m);
    CHECK(!sys_irq_pending(m, 0), "reset no irq");
    CHECK(sys_cntvct(m) == 0, "reset time");
    sys_destroy(m);

    printf("test_machine: %d pass, %d fail\n", pass, fail);
    return fail ? 1 : 0;
}
