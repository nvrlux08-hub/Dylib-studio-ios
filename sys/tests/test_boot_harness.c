/* Boot harness unit tests: Image header parse, FDT chosen parse,
 * placement/overlap validation, load into machine RAM, PL011 TX
 * wiring, core-callback IRQ/timer plumbing, WFI wait.
 * Synthetic kernel/DTB buffers keep this hermetic; if the real
 * Alpine artifacts + virt.dtb are present (paths relative to sys/),
 * they are loaded and verified too. Run from sys/: make test. */
#include "../boot_harness.h"
#include <stdlib.h>
#include <string.h>

static int checks, failures;
#define CHECK(cond, name) do { \
    checks++; \
    if (!(cond)) { failures++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, name); } \
} while (0)

static void put32le(uint8_t *p, uint32_t v) {
    p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}
static void put64le(uint8_t *p, uint64_t v) {
    put32le(p, (uint32_t)v); put32le(p + 4, (uint32_t)(v >> 32));
}
static void put32be(uint8_t *p, uint32_t v) {
    p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

/* Synthetic Image: text_offset, image_size, flags as given. */
static uint8_t *make_image(size_t len, uint64_t text_off,
                           uint64_t image_size, uint64_t flags) {
    uint8_t *b = calloc(1, len);
    put64le(b + 8, text_off);
    put64le(b + 16, image_size);
    put64le(b + 24, flags);
    memcpy(b + 56, "ARM\x64", 4);
    b[64] = 0xaa; /* payload marker */
    return b;
}

/* Minimal FDT: / { chosen { bootargs; linux,initrd-start/end; }; };
 * Built by hand so the parser is tested against the format, not
 * against dtc output alone (real virt.dtb is also parsed below). */
static size_t make_fdt(uint8_t *buf, uint32_t initrd_start,
                       uint32_t initrd_end, const char *bootargs) {
    /* strings block */
    char strings[128];
    size_t soff = 0;
    struct { const char *s; uint32_t off; } names[3];
    const char *want[3] = {"bootargs", "linux,initrd-start",
                           "linux,initrd-end"};
    for (int i = 0; i < 3; i++) {
        names[i].s = want[i];
        names[i].off = (uint32_t)soff;
        size_t n = strlen(want[i]) + 1;
        memcpy(strings + soff, want[i], n);
        soff += n;
    }
    uint8_t *st = buf + 64; /* struct block after header+reserve */
    uint8_t *p = st;
    #define TOK(v) do { put32be(p, v); p += 4; } while (0)
    #define NAME(s) do { size_t n = strlen(s) + 1; memcpy(p, s, n); \
                         p += (n + 3) & ~(size_t)3; } while (0)
    #define PROP(off, len, val) do { TOK(3); put32be(p, len); p += 4; \
        put32be(p, off); p += 4; memcpy(p, val, len); \
        p += ((len) + 3) & ~(size_t)3; } while (0)
    TOK(1); NAME("");            /* root */
    TOK(1); NAME("chosen");
    uint8_t v4[4];
    PROP(names[0].off, (uint32_t)strlen(bootargs) + 1, bootargs);
    put32be(v4, initrd_start); PROP(names[1].off, 4, v4);
    put32be(v4, initrd_end);   PROP(names[2].off, 4, v4);
    TOK(2);                      /* end chosen */
    TOK(2);                      /* end root */
    TOK(9);                      /* FDT_END */
    size_t struct_size = (size_t)(p - st);
    memcpy(p, strings, soff);
    size_t total = 64 + struct_size + soff;
    memset(buf, 0, 64);
    put32be(buf + 0, 0xd00dfeed);
    put32be(buf + 4, (uint32_t)total);
    put32be(buf + 8, 64);                        /* off_dt_struct */
    put32be(buf + 12, (uint32_t)(64 + struct_size)); /* off_dt_strings */
    put32be(buf + 16, 40);                       /* off_mem_rsvmap */
    put32be(buf + 20, 17);                       /* version */
    put32be(buf + 24, 16);                       /* last_comp_version */
    put32be(buf + 32, (uint32_t)soff);           /* size_dt_strings */
    put32be(buf + 36, (uint32_t)struct_size);    /* size_dt_struct */
    return total;
    #undef TOK
    #undef NAME
    #undef PROP
}

static char tx_log[256];
static size_t tx_len;
static void tx_tap(void *user, uint8_t b) {
    (void)user;
    if (tx_len < sizeof tx_log - 1) tx_log[tx_len++] = (char)b;
    tx_log[tx_len] = 0;
}

int main(void) {
    char err[256];
    boot_image_header hdr;
    boot_fdt_info fdt;
    boot_plan plan;

    /* --- Image header --- */
    uint8_t *img = make_image(4096, 0, 0x20d0000, 0xa); /* Alpine-like */
    CHECK(boot_parse_image_header(img, 4096, &hdr, err, sizeof err),
          "alpine-like header parses");
    CHECK(hdr.text_offset == 0 && hdr.image_size == 0x20d0000 &&
          hdr.page_size == 4096 && !hdr.big_endian, "header fields");
    uint8_t bad[128] = {0};
    CHECK(!boot_parse_image_header(bad, sizeof bad, &hdr, err, sizeof err),
          "bad magic rejected");
    CHECK(!boot_parse_image_header(img, 32, &hdr, err, sizeof err),
          "short image rejected");
    uint8_t *be = make_image(4096, 0, 0x10000, 0xb); /* BE + 4K */
    CHECK(!boot_parse_image_header(be, 4096, &hdr, err, sizeof err),
          "big-endian rejected");
    free(be);

    /* --- FDT chosen --- */
    uint8_t dtb[1024];
    size_t dtb_len = make_fdt(dtb, 0x49000000, 0x49001000,
                              "console=ttyAMA0");
    CHECK(boot_parse_fdt(dtb, dtb_len, &fdt, err, sizeof err),
          "synthetic fdt parses");
    CHECK(fdt.has_initrd && fdt.initrd_start == 0x49000000 &&
          fdt.initrd_end == 0x49001000, "chosen initrd range");
    CHECK(strcmp(fdt.bootargs, "console=ttyAMA0") == 0, "chosen bootargs");
    uint8_t badfdt[64] = {0};
    CHECK(!boot_parse_fdt(badfdt, sizeof badfdt, &fdt, err, sizeof err),
          "bad fdt magic rejected");

    /* --- Plan: happy path --- */
    boot_parse_image_header(img, 4096, &hdr, err, sizeof err);
    boot_parse_fdt(dtb, dtb_len, &fdt, err, sizeof err);
    CHECK(boot_plan_compute(&hdr, 4096, dtb_len, 0x1000, &fdt, 0,
                            &plan, err, sizeof err), "plan computes");
    CHECK(plan.entry_pc == SYS_RAM_BASE && plan.x0_dtb == BOOT_DTB_ADDR,
          "entry/x0 per boot protocol");
    CHECK(plan.kernel_end == SYS_RAM_BASE + 0x20d0000,
          "kernel span uses image_size (BSS protected)");
    boot_cpu_reset rst;
    boot_plan_reset_state(&plan, &rst);
    CHECK(rst.pc == plan.entry_pc && rst.x[0] == BOOT_DTB_ADDR &&
          rst.x[1] == 0 && rst.x[2] == 0 && rst.x[3] == 0 &&
          rst.el == 1 && rst.sp_sel && rst.daif == 0xf && !rst.mmu_on,
          "reset state EL1h DAIF masked MMU off");

    /* --- Plan: rejections --- */
    CHECK(!boot_plan_compute(&hdr, 4096, dtb_len, 0x2000, &fdt, 0,
                             &plan, err, sizeof err),
          "initrd size vs DTB chosen mismatch rejected");
    CHECK(!boot_plan_compute(&hdr, 4096, dtb_len, 0, &fdt, 0,
                             &plan, err, sizeof err),
          "DTB initrd but none loaded rejected");
    uint8_t *img16k = make_image(4096, 0, 0x10000, 2 << 1); /* 16K pages */
    boot_parse_image_header(img16k, 4096, &hdr, err, sizeof err);
    CHECK(hdr.page_size == 16384, "16K page size decoded");
    CHECK(!boot_plan_compute(&hdr, 4096, dtb_len, 0x1000, &fdt, 0,
                             &plan, err, sizeof err),
          "16K kernel rejected (4K walker first)");
    free(img16k);
    /* text_offset pushing kernel into DTB region */
    uint8_t *imgbig = make_image(4096, 0x7000000, 0x7100000, 0xa);
    boot_parse_image_header(imgbig, 4096, &hdr, err, sizeof err);
    CHECK(!boot_plan_compute(&hdr, 4096, dtb_len, 0x1000, &fdt, 0,
                             &plan, err, sizeof err),
          "kernel/DTB overlap rejected");
    free(imgbig);
    /* RAM too small for initrd placement */
    boot_parse_image_header(img, 4096, &hdr, err, sizeof err);
    CHECK(!boot_plan_compute(&hdr, 4096, dtb_len, 0x1000, &fdt,
                             128ULL << 20, &plan, err, sizeof err),
          "128MiB RAM rejects 0x49000000 initrd");

    /* --- Load into machine + callbacks --- */
    boot_harness_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.uart_tx = tx_tap;
    boot_harness *h = boot_harness_create(&cfg);
    CHECK(h != NULL, "harness creates (256MiB machine)");
    uint8_t initrd[0x1000];
    memset(initrd, 0x5a, sizeof initrd);
    CHECK(boot_harness_load(h, img, 4096, dtb, dtb_len,
                            initrd, sizeof initrd, err, sizeof err),
          "load synthetic kernel+dtb+initrd");
    sys_machine *m = boot_harness_machine(h);
    uint8_t *ram = sys_ram_ptr(m, SYS_RAM_BASE, 128);
    CHECK(ram && ram[64] == 0xaa, "kernel bytes at RAM base");
    uint8_t *dram = sys_ram_ptr(m, BOOT_DTB_ADDR, 4);
    CHECK(dram && dram[0] == 0xd0 && dram[1] == 0x0d,
          "DTB magic at 0x47000000");
    uint8_t *iram = sys_ram_ptr(m, BOOT_INITRD_ADDR, 4);
    CHECK(iram && iram[0] == 0x5a, "initrd at 0x49000000");
    CHECK(boot_harness_plan(h) &&
          boot_harness_plan(h)->entry_pc == SYS_RAM_BASE, "plan recorded");

    boot_core_callbacks cb;
    boot_harness_core_callbacks(h, &cb);
    uint64_t v = 0;
    CHECK(cb.bus_read(cb.opaque, SYS_UART_BASE + 0x018, 4, &v),
          "bus_read PL011 FR via callbacks");
    CHECK(cb.cntfrq(cb.opaque) == SYS_CNTFRQ, "CNTFRQ via callbacks");
    CHECK(!cb.irq_pending(cb.opaque, 0), "no IRQ at reset");

    /* PL011 TX wiring: guest-style DR writes reach the tap + capture */
    tx_len = 0; tx_log[0] = 0;
    const char *msg = "hi\n";
    for (const char *s = msg; *s; s++)
        cb.bus_write(cb.opaque, SYS_UART_BASE, 4, (uint8_t)*s);
    CHECK(strcmp(tx_log, "hi\n") == 0, "PL011 TX reaches uart_tx tap");
    const uint8_t *cap = NULL;
    size_t caplen = sys_uart_capture(m, &cap);
    CHECK(caplen == 3 && memcmp(cap, "hi\n", 3) == 0,
          "PL011 TX in machine capture buffer");

    /* Timer IRQ plumbing through callbacks: enable CNTV in 1ms of
     * virtual time, tick past it, GIC must raise IRQ once the PPI
     * is enabled in the distributor + CPU interface. */
    cb.tick(cb.opaque, 0);
    cb.timer_write_tval(cb.opaque, true, (int32_t)(SYS_CNTFRQ / 1000));
    cb.timer_write_ctl(cb.opaque, true, 1); /* ENABLE, unmasked */
    /* GIC: enable distributor, PPI27, priority 0, CPU iface on, PMR=ff */
    cb.bus_write(cb.opaque, SYS_GICD_BASE + 0x000, 4, 1);        /* CTLR */
    cb.bus_write(cb.opaque, SYS_GICD_BASE + 0x100, 4, 1u << 27); /* ISENABLER0 */
    cb.bus_write(cb.opaque, SYS_GICD_BASE + 0x400 + 27, 1, 0);   /* priority */
    cb.bus_write(cb.opaque, SYS_GICC_BASE + 0x000, 4, 1);        /* CTLR */
    cb.bus_write(cb.opaque, SYS_GICC_BASE + 0x004, 4, 0xff);     /* PMR */
    CHECK(!cb.irq_pending(cb.opaque, 0), "timer not yet expired");
    CHECK(cb.next_deadline_ns(cb.opaque) != UINT64_MAX,
          "next deadline reported for WFI");
    cb.tick(cb.opaque, 2000000); /* 2ms */
    CHECK(cb.irq_pending(cb.opaque, 0), "CNTV expiry raises IRQ via GIC");
    CHECK(cb.wfi_wait(cb.opaque, 1), "wfi_wait returns immediately on IRQ");
    uint64_t iar = 0;
    cb.bus_read(cb.opaque, SYS_GICC_BASE + 0x00c, 4, &iar);
    CHECK((iar & 0x3ff) == SYS_TIMER_V_INTID, "IAR acknowledges PPI27");
    cb.bus_write(cb.opaque, SYS_GICC_BASE + 0x010, 4, iar); /* EOIR */
    cb.timer_write_ctl(cb.opaque, true, 0);
    boot_harness_destroy(h);
    free(img);

    /* --- Real artifacts, when present (make artifacts / fetch script) --- */
    FILE *probe = fopen("artifacts/Image", "rb");
    if (probe) {
        fclose(probe);
        boot_harness *rh = boot_harness_create(NULL);
        CHECK(rh != NULL, "real-artifact harness creates");
        bool ok = boot_harness_load_files(rh, "artifacts/Image",
                                          "virt.dtb",
                                          "artifacts/initramfs-virt",
                                          err, sizeof err);
        if (!ok) printf("real load error: %s\n", err);
        CHECK(ok, "Alpine Image + virt.dtb + initramfs load + chosen match");
        if (ok) {
            const boot_plan *rp = boot_harness_plan(rh);
            CHECK(rp->entry_pc == SYS_RAM_BASE &&
                  rp->initrd_end - rp->initrd_addr == 8791628,
                  "real plan: entry at RAM base, initrd size pinned");
            boot_cpu_reset rr;
            boot_harness_reset_state(rh, &rr);
            CHECK(rr.x[0] == BOOT_DTB_ADDR, "real reset x0 = DTB");
        }
        boot_harness_destroy(rh);
    } else {
        printf("note: artifacts/Image absent, real-artifact checks skipped "
               "(run sys/fetch_artifacts.sh)\n");
    }

    printf("boot_harness: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
