/* See boot_harness.h. Loader + machine wiring only; no guest code
 * executes here (that is the DBT core's job when system mode lands). */
#define _POSIX_C_SOURCE 200809L
#include "boot_harness.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

static bool fail(char *err, size_t err_len, const char *msg) {
    if (err && err_len) snprintf(err, err_len, "%s", msg);
    return false;
}
static bool failf(char *err, size_t err_len, const char *fmt,
                  unsigned long long a, unsigned long long b) {
    if (err && err_len) snprintf(err, err_len, fmt, a, b);
    return false;
}

static uint32_t rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t rd64le(const uint8_t *p) {
    return (uint64_t)rd32le(p) | (uint64_t)rd32le(p + 4) << 32;
}
static uint32_t rd32be(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

/* ---------------- Image header ---------------- */

bool boot_parse_image_header(const uint8_t *buf, size_t len,
                             boot_image_header *out,
                             char *err, size_t err_len) {
    if (!buf || len < 64)
        return fail(err, err_len, "kernel Image too short for boot header");
    if (memcmp(buf + 56, "ARM\x64", 4) != 0)
        return fail(err, err_len,
                    "kernel is not an arm64 Image (magic at +56); "
                    "extract the raw Image from vmlinuz first "
                    "(sys/extract_image.py)");
    memset(out, 0, sizeof *out);
    out->text_offset = rd64le(buf + 8);
    out->image_size = rd64le(buf + 16);
    out->flags = rd64le(buf + 24);
    out->big_endian = out->flags & 1;
    switch ((out->flags >> 1) & 3) {
    case 1: out->page_size = 4096; break;
    case 2: out->page_size = 16384; break;
    case 3: out->page_size = 65536; break;
    default: out->page_size = 0; break;
    }
    if (out->big_endian)
        return fail(err, err_len, "big-endian kernel Image not supported");
    if (out->text_offset > (1ULL << 30))
        return failf(err, err_len, "implausible text_offset 0x%llx",
                     (unsigned long long)out->text_offset, 0);
    if (out->image_size && out->image_size < len)
        return failf(err, err_len,
                     "image_size 0x%llx smaller than file size 0x%llx",
                     (unsigned long long)out->image_size,
                     (unsigned long long)len);
    return true;
}

/* ---------------- FDT ---------------- */

#define FDT_MAGIC 0xd00dfeedU
#define FDT_BEGIN_NODE 1U
#define FDT_END_NODE 2U
#define FDT_PROP 3U
#define FDT_NOP 4U
#define FDT_END 9U

bool boot_parse_fdt(const uint8_t *buf, size_t len, boot_fdt_info *out,
                    char *err, size_t err_len) {
    if (!buf || len < 40)
        return fail(err, err_len, "DTB too short for FDT header");
    if (rd32be(buf) != FDT_MAGIC)
        return fail(err, err_len, "DTB magic mismatch (want 0xd00dfeed)");
    memset(out, 0, sizeof *out);
    out->totalsize = rd32be(buf + 4);
    uint32_t off_struct = rd32be(buf + 8);
    uint32_t off_strings = rd32be(buf + 12);
    out->version = rd32be(buf + 20);
    uint32_t size_strings = rd32be(buf + 32);
    uint32_t size_struct = rd32be(buf + 36);
    if (out->totalsize > len || out->totalsize < 40)
        return failf(err, err_len, "DTB totalsize %llu exceeds buffer %llu",
                     out->totalsize, (unsigned long long)len);
    if ((uint64_t)off_struct + size_struct > out->totalsize ||
        (uint64_t)off_strings + size_strings > out->totalsize)
        return fail(err, err_len, "DTB struct/strings block out of bounds");

    /* Walk the structure block tracking node depth; depth 1 nodes are
     * children of root, so /chosen is the depth-1 node named "chosen"
     * and its properties are seen at depth 2. */
    const uint8_t *p = buf + off_struct;
    const uint8_t *end = p + size_struct;
    const char *strings = (const char *)buf + off_strings;
    int depth = 0;
    bool in_chosen = false;
    while (p + 4 <= end) {
        uint32_t tok = rd32be(p);
        p += 4;
        if (tok == FDT_BEGIN_NODE) {
            const char *name = (const char *)p;
            size_t maxlen = (size_t)(end - p);
            size_t nlen = 0;
            while (nlen < maxlen && name[nlen]) nlen++;
            if (nlen == maxlen)
                return fail(err, err_len, "DTB node name not NUL-terminated");
            depth++;
            if (depth == 2 && strcmp(name, "chosen") == 0) in_chosen = true;
            p += (nlen + 4) & ~(size_t)3;
        } else if (tok == FDT_END_NODE) {
            if (depth == 2) in_chosen = false;
            depth--;
            if (depth < 0)
                return fail(err, err_len, "DTB structure unbalanced");
        } else if (tok == FDT_PROP) {
            if (p + 8 > end)
                return fail(err, err_len, "DTB property header truncated");
            uint32_t plen = rd32be(p);
            uint32_t nameoff = rd32be(p + 4);
            p += 8;
            if (p + plen > end || nameoff >= size_strings)
                return fail(err, err_len, "DTB property out of bounds");
            const char *pname = strings + nameoff;
            if (in_chosen && depth == 2) {
                bool is_start = strcmp(pname, "linux,initrd-start") == 0;
                bool is_end = strcmp(pname, "linux,initrd-end") == 0;
                if (is_start || is_end) {
                    uint64_t v;
                    if (plen == 4) v = rd32be(p);
                    else if (plen == 8)
                        v = (uint64_t)rd32be(p) << 32 | rd32be(p + 4);
                    else
                        return fail(err, err_len,
                                    "chosen initrd property not 4/8 bytes");
                    if (is_start) out->initrd_start = v;
                    else out->initrd_end = v;
                    out->has_initrd = true;
                } else if (strcmp(pname, "bootargs") == 0) {
                    size_t n = plen < sizeof out->bootargs - 1
                                   ? plen : sizeof out->bootargs - 1;
                    memcpy(out->bootargs, p, n);
                    out->bootargs[n] = 0;
                }
            }
            p += (plen + 3) & ~(size_t)3;
        } else if (tok == FDT_NOP) {
            continue;
        } else if (tok == FDT_END) {
            return true;
        } else {
            return failf(err, err_len, "DTB unknown token %llu",
                         tok, 0);
        }
    }
    return fail(err, err_len, "DTB structure block has no FDT_END");
}

/* ---------------- Plan ---------------- */

static bool overlaps(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) {
    return a0 < b1 && b0 < a1;
}

bool boot_plan_compute(const boot_image_header *hdr, size_t kernel_len,
                       size_t dtb_len, size_t initrd_len,
                       const boot_fdt_info *dtb_info,
                       uint64_t ram_size,
                       boot_plan *out, char *err, size_t err_len) {
    if (ram_size == 0) ram_size = BOOT_RAM_SIZE;
    if (hdr->page_size && hdr->page_size != 4096)
        return failf(err, err_len,
                     "kernel page size %llu not supported yet "
                     "(Phase 4 walker is 4K-first)", hdr->page_size, 0);
    memset(out, 0, sizeof *out);
    out->ram_base = SYS_RAM_BASE;
    out->ram_size = ram_size;
    out->kernel_addr = BOOT_KERNEL_BASE + hdr->text_offset;
    /* Span from load base, not from kernel_addr: image_size counts
     * from the base the text_offset is relative to. */
    uint64_t span = hdr->image_size ? hdr->image_size
                                    : hdr->text_offset + kernel_len;
    out->kernel_end = BOOT_KERNEL_BASE + span;
    if (out->kernel_end < out->kernel_addr + kernel_len)
        out->kernel_end = out->kernel_addr + kernel_len;
    out->dtb_addr = BOOT_DTB_ADDR;
    out->dtb_end = BOOT_DTB_ADDR + dtb_len;
    out->initrd_addr = BOOT_INITRD_ADDR;
    out->initrd_end = BOOT_INITRD_ADDR + initrd_len;
    out->entry_pc = out->kernel_addr;
    out->x0_dtb = out->dtb_addr;

    uint64_t ram_end = SYS_RAM_BASE + ram_size;
    struct { const char *name; uint64_t lo, hi; } regions[3] = {
        {"kernel", out->kernel_addr, out->kernel_end},
        {"dtb", out->dtb_addr, out->dtb_end},
        {"initrd", out->initrd_addr, out->initrd_end},
    };
    for (int i = 0; i < 3; i++) {
        if (regions[i].hi > ram_end)
            return failf(err, err_len,
                         "region exceeds RAM end 0x%llx (hi 0x%llx); "
                         "increase ram_size / DTB memory node together",
                         (unsigned long long)ram_end,
                         (unsigned long long)regions[i].hi);
    }
    if (overlaps(out->kernel_addr, out->kernel_end,
                 out->dtb_addr, out->dtb_end))
        return fail(err, err_len, "kernel image overlaps DTB placement");
    if (initrd_len && overlaps(out->kernel_addr, out->kernel_end,
                               out->initrd_addr, out->initrd_end))
        return fail(err, err_len, "kernel image overlaps initrd placement");
    if (initrd_len && overlaps(out->dtb_addr, out->dtb_end,
                               out->initrd_addr, out->initrd_end))
        return fail(err, err_len, "DTB overlaps initrd placement");
    if (out->dtb_addr & 7)
        return fail(err, err_len, "DTB address not 8-byte aligned");
    if (dtb_info && dtb_info->has_initrd) {
        if (!initrd_len)
            return fail(err, err_len,
                        "DTB chosen declares an initrd but none was loaded");
        if (dtb_info->initrd_start != out->initrd_addr ||
            dtb_info->initrd_end != out->initrd_end)
            return failf(err, err_len,
                         "DTB chosen initrd range does not match loaded "
                         "initrd (dtb end 0x%llx, loaded end 0x%llx); "
                         "update virt.dts linux,initrd-end",
                         (unsigned long long)dtb_info->initrd_end,
                         (unsigned long long)out->initrd_end);
    }
    return true;
}

void boot_plan_reset_state(const boot_plan *plan, boot_cpu_reset *out) {
    memset(out, 0, sizeof *out);
    out->pc = plan->entry_pc;
    out->x[0] = plan->x0_dtb;
    out->el = 1;
    out->sp_sel = true;
    out->daif = 0xf;
    out->mmu_on = false;
}

/* ---------------- Harness ---------------- */

struct boot_harness {
    sys_machine *machine;
    boot_plan plan;
    bool loaded;
    FILE *uart_out;
    void (*uart_tx)(void *user, uint8_t byte);
    void *uart_tx_user;
    uint64_t epoch_ns; /* host monotonic at creation */
};

static uint64_t host_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void harness_uart_tx(void *user, uint8_t byte) {
    boot_harness *h = user;
    if (h->uart_out) {
        fputc(byte, h->uart_out);
        if (byte == '\n') fflush(h->uart_out);
    }
    if (h->uart_tx) h->uart_tx(h->uart_tx_user, byte);
}

boot_harness *boot_harness_create(const boot_harness_config *cfg) {
    boot_harness *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    if (cfg) {
        h->uart_out = cfg->uart_out;
        h->uart_tx = cfg->uart_tx;
        h->uart_tx_user = cfg->uart_tx_user;
    }
    sys_config sc;
    memset(&sc, 0, sizeof sc);
    sc.ram_size = (cfg && cfg->ram_size) ? cfg->ram_size : BOOT_RAM_SIZE;
    sc.virtio_device_id = cfg ? cfg->virtio_device_id : 0;
    sc.ncpus = cfg ? cfg->ncpus : 0;
    sc.virtio_blk_path = cfg ? cfg->virtio_blk_path : NULL;
    sc.virtio_blk_readonly = cfg ? cfg->virtio_blk_readonly : false;
    /* Forwarded as-is (no trampoline): the embedder's user pointer
     * and lock contract are machine.h's; see boot_harness.h. */
    sc.virtio_notify = cfg ? cfg->virtio_notify : NULL;
    sc.virtio_notify_user = cfg ? cfg->virtio_notify_user : NULL;
    sc.uart_tx = harness_uart_tx;
    sc.uart_tx_user = h;
    h->machine = sys_create(&sc);
    if (!h->machine) { free(h); return NULL; }
    h->epoch_ns = host_now_ns();
    return h;
}

void boot_harness_destroy(boot_harness *h) {
    if (!h) return;
    sys_destroy(h->machine);
    free(h);
}

sys_machine *boot_harness_machine(boot_harness *h) { return h->machine; }
const boot_plan *boot_harness_plan(const boot_harness *h) {
    return h->loaded ? &h->plan : NULL;
}

bool boot_harness_load(boot_harness *h,
                       const uint8_t *kernel, size_t kernel_len,
                       const uint8_t *dtb, size_t dtb_len,
                       const uint8_t *initrd, size_t initrd_len,
                       char *err, size_t err_len) {
    boot_image_header hdr;
    boot_fdt_info fdt;
    if (!boot_parse_image_header(kernel, kernel_len, &hdr, err, err_len))
        return false;
    if (!boot_parse_fdt(dtb, dtb_len, &fdt, err, err_len))
        return false;
    boot_plan plan;
    if (!boot_plan_compute(&hdr, kernel_len, dtb_len, initrd_len, &fdt,
                           sys_ram_size(h->machine), &plan, err, err_len))
        return false;
    /* Plan validated; only now copy. Zero the kernel span first so
     * BSS beyond the file is clean even on a reused machine. */
    uint8_t *kptr = sys_ram_ptr(h->machine, BOOT_KERNEL_BASE,
                                plan.kernel_end - BOOT_KERNEL_BASE);
    if (!kptr) return fail(err, err_len, "kernel span outside machine RAM");
    memset(kptr, 0, plan.kernel_end - BOOT_KERNEL_BASE);
    if (!sys_load_image(h->machine, plan.kernel_addr, kernel, kernel_len) ||
        !sys_load_image(h->machine, plan.dtb_addr, dtb, dtb_len) ||
        (initrd_len &&
         !sys_load_image(h->machine, plan.initrd_addr, initrd, initrd_len)))
        return fail(err, err_len, "sys_load_image failed (placement bug)");
    sys_reset(h->machine);
    h->plan = plan;
    h->loaded = true;
    h->epoch_ns = host_now_ns();
    return true;
}

static uint8_t *read_file(const char *path, size_t *len_out,
                          char *err, size_t err_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (err && err_len)
            snprintf(err, err_len, "cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); fail(err, err_len, "empty file"); return NULL; }
    uint8_t *buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f); free(buf);
        fail(err, err_len, "short read");
        return NULL;
    }
    fclose(f);
    *len_out = (size_t)n;
    return buf;
}

bool boot_harness_load_files(boot_harness *h,
                             const char *kernel_path,
                             const char *dtb_path,
                             const char *initrd_path,
                             char *err, size_t err_len) {
    size_t klen = 0, dlen = 0, ilen = 0;
    uint8_t *k = read_file(kernel_path, &klen, err, err_len);
    uint8_t *d = k ? read_file(dtb_path, &dlen, err, err_len) : NULL;
    uint8_t *i = NULL;
    if (d && initrd_path) i = read_file(initrd_path, &ilen, err, err_len);
    bool ok = k && d && (!initrd_path || i) &&
              boot_harness_load(h, k, klen, d, dlen, i, ilen, err, err_len);
    free(k); free(d); free(i);
    return ok;
}

/* ---------------- Core callbacks ---------------- */

static bool cb_bus_read(void *op, uint64_t pa, unsigned size, uint64_t *v) {
    return sys_bus_read(((boot_harness *)op)->machine, pa, size, v);
}
static bool cb_bus_write(void *op, uint64_t pa, unsigned size, uint64_t v) {
    return sys_bus_write(((boot_harness *)op)->machine, pa, size, v);
}
static bool cb_irq(void *op, unsigned cpu) {
    return sys_irq_pending(((boot_harness *)op)->machine, cpu);
}
static bool cb_fiq(void *op, unsigned cpu) {
    return sys_fiq_pending(((boot_harness *)op)->machine, cpu);
}
static void cb_tick(void *op, uint64_t now_ns) {
    sys_tick(((boot_harness *)op)->machine, now_ns);
}
static uint64_t cb_deadline(void *op) {
    return sys_next_deadline_ns(((boot_harness *)op)->machine);
}
static bool cb_wfi_wait(void *op, unsigned cap_ms) {
    boot_harness *h = op;
    if (sys_irq_pending(h->machine, 0)) return true;
    uint64_t deadline = sys_next_deadline_ns(h->machine);
    uint64_t now = host_now_ns() - h->epoch_ns;
    uint64_t sleep_ns;
    if (deadline == UINT64_MAX)
        sleep_ns = cap_ms ? (uint64_t)cap_ms * 1000000ULL
                          : 100ULL * 1000000ULL; /* poll host input */
    else if (deadline <= now)
        sleep_ns = 0;
    else
        sleep_ns = deadline - now;
    if (cap_ms && sleep_ns > (uint64_t)cap_ms * 1000000ULL)
        sleep_ns = (uint64_t)cap_ms * 1000000ULL;
    if (sleep_ns) {
        struct timespec ts = { (time_t)(sleep_ns / 1000000000ULL),
                               (long)(sleep_ns % 1000000000ULL) };
        nanosleep(&ts, NULL);
    }
    boot_harness_tick_now(h);
    return sys_irq_pending(h->machine, 0);
}
static uint64_t cb_tctl_r(void *op, bool v) {
    return sys_timer_read_ctl(((boot_harness *)op)->machine, v);
}
static void cb_tctl_w(void *op, bool v, uint64_t x) {
    sys_timer_write_ctl(((boot_harness *)op)->machine, v, x);
}
static uint64_t cb_tcval_r(void *op, bool v) {
    return sys_timer_read_cval(((boot_harness *)op)->machine, v);
}
static void cb_tcval_w(void *op, bool v, uint64_t x) {
    sys_timer_write_cval(((boot_harness *)op)->machine, v, x);
}
static void cb_ttval_w(void *op, bool v, uint64_t x) {
    sys_timer_write_tval(((boot_harness *)op)->machine, v, x);
}
static int64_t cb_ttval_r(void *op, bool v) {
    return sys_timer_read_tval(((boot_harness *)op)->machine, v);
}
static uint64_t cb_cntfrq(void *op) {
    return sys_cntfrq(((boot_harness *)op)->machine);
}
static uint64_t cb_cntvct(void *op) {
    return sys_cntvct(((boot_harness *)op)->machine);
}

void boot_harness_core_callbacks(boot_harness *h, boot_core_callbacks *out) {
    memset(out, 0, sizeof *out);
    out->opaque = h;
    out->bus_read = cb_bus_read;
    out->bus_write = cb_bus_write;
    out->irq_pending = cb_irq;
    out->fiq_pending = cb_fiq;
    out->tick = cb_tick;
    out->next_deadline_ns = cb_deadline;
    out->wfi_wait = cb_wfi_wait;
    out->timer_read_ctl = cb_tctl_r;
    out->timer_write_ctl = cb_tctl_w;
    out->timer_read_cval = cb_tcval_r;
    out->timer_write_cval = cb_tcval_w;
    out->timer_write_tval = cb_ttval_w;
    out->timer_read_tval = cb_ttval_r;
    out->cntfrq = cb_cntfrq;
    out->cntvct = cb_cntvct;
}

void boot_harness_reset_state(const boot_harness *h, boot_cpu_reset *out) {
    boot_plan_reset_state(&h->plan, out);
}

void boot_harness_tick_now(boot_harness *h) {
    sys_tick(h->machine, host_now_ns() - h->epoch_ns);
}

void boot_harness_uart_rx(boot_harness *h, const uint8_t *data, size_t len) {
    sys_uart_rx_inject(h->machine, data, len);
}
