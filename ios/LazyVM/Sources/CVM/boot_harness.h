/* LazyDBT Phase 4 boot harness: loads a Linux arm64 Image + DTB +
 * initrd into the sys/ machine model per the arm64 boot protocol, and
 * exposes the machine to the DBT core through the callback table
 * SYS_DESIGN.md section 7 asks for. No DBT code is linked here: when
 * system mode lands in src/, the embedder creates a harness, loads,
 * hands boot_core_callbacks + boot_cpu_reset to the core
 * (dbt_sys_reset(ctx, pc, x0_dtb) equivalent), and runs. Until then
 * this file is the loader contract, unit-tested on the host.
 *
 * Placement (must agree with sys/virt.dts; the loader verifies):
 *   kernel Image  RAM base + text_offset   (entry PC = same address)
 *   DTB           0x47000000               (8-byte aligned, x0)
 *   initrd        0x49000000               (chosen linux,initrd-*)
 *   RAM           0x40000000 + 256 MiB     (memory node in virt.dts)
 *
 * Boot protocol state produced (Documentation/arch/arm64/booting.rst):
 * EL1h, DAIF masked, MMU off (SCTLR_EL1.M=0), x0=DTB, x1=x2=x3=0,
 * PC = Image load address. The core owns actually entering that
 * state; boot_cpu_reset is the plain-data handoff.
 *
 * Host-portable C11 (x86_64 + aarch64). File loading and the WFI
 * sleep use POSIX (fopen/clock_gettime/nanosleep); everything else
 * is pure computation over caller buffers so tests need no files.
 */
#ifndef LAZYDBT_SYS_BOOT_HARNESS_H
#define LAZYDBT_SYS_BOOT_HARNESS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include "machine.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BOOT_RAM_SIZE     (256ULL << 20)
#define BOOT_DTB_ADDR     0x47000000ULL
#define BOOT_INITRD_ADDR  0x49000000ULL
/* Kernel load base must be 2 MiB aligned (boot protocol); RAM base is. */
#define BOOT_KERNEL_BASE  SYS_RAM_BASE

/* ---- arm64 Image header ---------------------------------------------
 * Layout: u32 code0, u32 code1, u64 text_offset, u64 image_size,
 * u64 flags, u64 res2, u64 res3, u64 res4, u32 magic "ARM\x64",
 * u32 res5. flags bit0: 0=LE/1=BE; bits1-2 page size:
 * 0=unspecified, 1=4K, 2=16K, 3=64K; bit3: kernel in RAM anywhere. */
typedef struct boot_image_header {
    uint64_t text_offset;
    uint64_t image_size;   /* 0 in old kernels: caller uses file size */
    uint64_t flags;
    unsigned page_size;    /* 4096/16384/65536, or 0 if unspecified */
    bool     big_endian;
} boot_image_header;

/* Parse + validate. Returns false with a message in err (if given).
 * Rejects: short buffer, bad magic, big-endian (machine is LE-only),
 * text_offset not 2 MiB-granular sane (> RAM), image_size < file
 * size when nonzero. Page size is reported, not rejected here;
 * boot_plan_compute rejects non-4K because the Phase 4 walker is
 * 4K-first (SYS_DESIGN.md section 2). */
bool boot_parse_image_header(const uint8_t *buf, size_t len,
                             boot_image_header *out,
                             char *err, size_t err_len);

/* ---- Flattened Device Tree ------------------------------------------
 * Minimal read-only FDT walker: header validation + /chosen lookup.
 * Enough to prove the DTB we hand the kernel describes the initrd
 * we actually loaded; not a general libfdt. */
typedef struct boot_fdt_info {
    uint32_t totalsize;
    uint32_t version;
    bool     has_initrd;        /* chosen linux,initrd-start/end */
    uint64_t initrd_start;
    uint64_t initrd_end;
    char     bootargs[256];     /* chosen bootargs, "" if absent */
} boot_fdt_info;

bool boot_parse_fdt(const uint8_t *buf, size_t len, boot_fdt_info *out,
                    char *err, size_t err_len);

/* ---- Load plan -------------------------------------------------------
 * Pure placement computation, separated from the machine so it is
 * testable without allocating 256 MiB. */
typedef struct boot_plan {
    uint64_t ram_base, ram_size;
    uint64_t kernel_addr;       /* load address == entry PC */
    uint64_t kernel_end;        /* kernel_addr + max(file, image_size span) */
    uint64_t dtb_addr, dtb_end;
    uint64_t initrd_addr, initrd_end; /* end==addr when no initrd */
    uint64_t entry_pc;
    uint64_t x0_dtb;            /* == dtb_addr */
} boot_plan;

/* Compute + validate placement: overlaps (kernel span uses
 * image_size when present, so BSS is protected), RAM bounds,
 * DTB alignment, DTB-chosen vs initrd agreement (when the DTB
 * declares an initrd, its start/end must equal the planned
 * placement exactly — a stale DTB is a boot failure we can catch
 * here instead of in the guest). dtb_info may be NULL to skip the
 * chosen check; initrd_len 0 means no initrd. */
bool boot_plan_compute(const boot_image_header *hdr, size_t kernel_len,
                       size_t dtb_len, size_t initrd_len,
                       const boot_fdt_info *dtb_info,
                       uint64_t ram_size,
                       boot_plan *out, char *err, size_t err_len);

/* CPU reset state for the core (SYS_DESIGN.md sections 1+7). */
typedef struct boot_cpu_reset {
    uint64_t pc;            /* entry */
    uint64_t x[4];          /* x0=DTB, x1=x2=x3=0 */
    uint64_t sp_el1;        /* 0: kernel sets its own stack early */
    unsigned el;            /* 1 */
    bool     sp_sel;        /* true: EL1h */
    unsigned daif;          /* 0b1111 masked */
    bool     mmu_on;        /* false: SCTLR_EL1.M=0 */
} boot_cpu_reset;

void boot_plan_reset_state(const boot_plan *plan, boot_cpu_reset *out);

/* ---- Core callback table (SYS_DESIGN.md section 7) -------------------
 * The shape src/ will consume: bus access for the MMU walker / MMIO
 * slow path, IRQ/FIQ polling at block boundaries, time injection,
 * WFI sleep. sys/ does not depend on src/ and src/ must not depend
 * on sys/machine.h — this table is the seam. */
typedef struct boot_core_callbacks {
    void *opaque;           /* boot_harness* */
    bool (*bus_read)(void *opaque, uint64_t pa, unsigned size, uint64_t *val);
    bool (*bus_write)(void *opaque, uint64_t pa, unsigned size, uint64_t val);
    bool (*irq_pending)(void *opaque, unsigned cpu);
    bool (*fiq_pending)(void *opaque, unsigned cpu);
    void (*tick)(void *opaque, uint64_t now_ns);
    uint64_t (*next_deadline_ns)(void *opaque);
    /* WFI: sleep until an interrupt is pending or the timer
     * deadline arrives; cap_ms bounds the sleep for embedders that
     * must service host input (0 = no cap beyond deadline).
     * Returns true if an interrupt is pending on return. Never
     * busy-spins. Input arriving on the UART is the embedder's job:
     * inject RX bytes, then the IRQ line wakes the guest. */
    bool (*wfi_wait)(void *opaque, unsigned cap_ms);
    /* Timer sysreg backing (CNTV/CNTP), section 4/5 of the design. */
    uint64_t (*timer_read_ctl)(void *opaque, bool virt);
    void (*timer_write_ctl)(void *opaque, bool virt, uint64_t v);
    uint64_t (*timer_read_cval)(void *opaque, bool virt);
    void (*timer_write_cval)(void *opaque, bool virt, uint64_t v);
    void (*timer_write_tval)(void *opaque, bool virt, uint64_t v);
    int64_t (*timer_read_tval)(void *opaque, bool virt);
    uint64_t (*cntfrq)(void *opaque);
    uint64_t (*cntvct)(void *opaque);
} boot_core_callbacks;

/* ---- Harness --------------------------------------------------------- */
typedef struct boot_harness boot_harness;

typedef struct boot_harness_config {
    uint64_t ram_size;          /* 0 => BOOT_RAM_SIZE (256 MiB) */
    FILE *uart_out;             /* PL011 TX sink; NULL => capture only
                                   (machine capture buffer always kept).
                                   Pass stdout for a console, or an
                                   fopen'd file for a boot log. Not owned. */
    void (*uart_tx)(void *user, uint8_t byte); /* extra TX tap, may be NULL */
    void *uart_tx_user;
    /* Virtio DeviceID presented by the stub. Default (cfg NULL or
     * field left 0) is 0 = no device: virt.dts advertises the slot,
     * so a nonzero ID without a data path makes Linux bind a driver
     * that times out (SYS_DESIGN.md section 8). Set 2 only when
     * testing the stub itself. */
    uint32_t virtio_device_id;
    unsigned ncpus;             /* 0 => 1 (Phase 5 multicore) */
    const char *virtio_blk_path; /* Phase 5: attach virtio-blk image;
                                    forces DeviceID=2 */
    bool virtio_blk_readonly;
    /* Virtio QueueNotify tap, forwarded to sys_config.virtio_notify:
     * called on every QueueNotify write (queue index), after the
     * queue has been processed and the IRQ line updated, on the
     * notifying vCPU's thread WITH THE MACHINE LOCK HELD. Must be
     * short and must not call lock-taking machine/harness APIs
     * (bus device access, irq_pending, tick, uart_rx, reset) —
     * deadlock. Safe: record/wake another thread, and the lock-free
     * sys_virtio_blk_stats2() via boot_harness_machine(). Full
     * contract in machine.h sys_config. May be NULL. */
    void (*virtio_notify)(void *user, uint32_t queue);
    void *virtio_notify_user;
} boot_harness_config;

boot_harness *boot_harness_create(const boot_harness_config *cfg);
void boot_harness_destroy(boot_harness *h);
sys_machine *boot_harness_machine(boot_harness *h);
const boot_plan *boot_harness_plan(const boot_harness *h); /* after load */

/* Load kernel+DTB(+initrd) buffers into machine RAM and record the
 * plan. initrd may be NULL/0. On failure nothing is half-loaded
 * (plan is computed and validated before any byte is copied). */
bool boot_harness_load(boot_harness *h,
                       const uint8_t *kernel, size_t kernel_len,
                       const uint8_t *dtb, size_t dtb_len,
                       const uint8_t *initrd, size_t initrd_len,
                       char *err, size_t err_len);

/* File variant: reads whole files (kernel ~34 MB, fine on host). */
bool boot_harness_load_files(boot_harness *h,
                             const char *kernel_path,
                             const char *dtb_path,
                             const char *initrd_path, /* may be NULL */
                             char *err, size_t err_len);

/* Fill the core callback table + reset state for the DBT embedder. */
void boot_harness_core_callbacks(boot_harness *h, boot_core_callbacks *out);
void boot_harness_reset_state(const boot_harness *h, boot_cpu_reset *out);

/* Advance machine time from the host monotonic clock (epoch = harness
 * creation). The embedder calls this at dispatcher entries / WFI;
 * tests inject explicit times through callbacks.tick instead. */
void boot_harness_tick_now(boot_harness *h);

/* Host console input -> PL011 RX FIFO (raises UART IRQ via machine). */
void boot_harness_uart_rx(boot_harness *h, const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
#endif
