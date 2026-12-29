/* LazyDBT system-mode machine model.
 *
 * A minimal "virt"-class machine, deliberately memory-map-compatible with
 * QEMU `-machine virt,gic-version=2` so the bare-metal kernels in
 * sys/kernels/ run unchanged under qemu-system-aarch64 (proof of the
 * kernels) and under LazyDBT system mode (proof of the DBT).
 *
 *   0x08000000  GICv2 distributor        (64 KiB window)
 *   0x08010000  GICv2 CPU interface      (64 KiB window, per-CPU banked)
 *   0x09000000  PL011 UART0              SPI 1  -> INTID 33
 *   0x0a000000  virtio-mmio slot 0       SPI 16 -> INTID 48 (virtio-blk)
 *   0x40000000  RAM (default 128 MiB, configurable)
 *
 * Generic timer is not MMIO: it is reached through sysregs
 * (CNTFRQ/CNTVCT/CNTV_CTL/CNTV_CVAL/CNTP_*), so the core calls
 * sys_timer_* here and this model drives PPI 27 (virtual) / 30 (physical).
 *
 * Phase 5: multicore (up to SYS_MAX_CPUS vCPUs: banked SGI/PPI +
 * GICC + timer per CPU, SPI target masks, SGIR target lists) and a
 * real virtio-blk data path (virtio-mmio v2 transport, one queue,
 * descriptor chains, read/write/flush/get-id, IRQ). The machine is
 * thread-safe: device registers, GIC, UART, timer and virtio queue
 * processing are serialised by an internal mutex; RAM bus accesses
 * are atomic per access size. Guest RAM fast-path accesses from
 * translated code bypass the bus entirely (host pointers) and rely
 * on host coherence, exactly like hardware DMA vs CPU caches here.
 * Time is injected (sys_tick) so tests are deterministic; the
 * embedder feeds host monotonic time.
 */
#ifndef LAZYDBT_SYS_MACHINE_H
#define LAZYDBT_SYS_MACHINE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SYS_RAM_BASE      0x40000000ULL
#define SYS_RAM_DEFAULT   (128ULL << 20)
#define SYS_GICD_BASE     0x08000000ULL
#define SYS_GICC_BASE     0x08010000ULL
#define SYS_UART_BASE     0x09000000ULL
#define SYS_VIRTIO_BASE   0x0a000000ULL
#define SYS_UART_INTID    33   /* SPI 1  */
#define SYS_VIRTIO_INTID  48   /* SPI 16 */
#define SYS_TIMER_V_INTID 27   /* PPI: virtual timer  */
#define SYS_TIMER_P_INTID 30   /* PPI: physical timer */
#define SYS_CNTFRQ        62500000ULL /* QEMU virt: 62.5 MHz */
#define SYS_MAX_CPUS      4
#define SYS_GIC_INTIDS    128  /* 32 SGI/PPI + 96 SPI */

typedef struct sys_machine sys_machine;

typedef struct sys_config {
    uint64_t ram_size;          /* 0 => SYS_RAM_DEFAULT */
    unsigned ncpus;             /* 0 => 1; max SYS_MAX_CPUS */
    uint32_t virtio_device_id;  /* 0 => no device (probe returns 0);
                                   2 => block (default if cfg NULL).
                                   Attaching a blk image forces 2. */
    /* Virtio-blk backing file (Phase 5). NULL = no media: the slot
     * still probes per virtio_device_id but capacity is 0 and every
     * request completes with IOERR. */
    const char *virtio_blk_path;
    bool virtio_blk_readonly;
    /* UART TX sink; if NULL, bytes accumulate in the capture buffer
     * (sys_uart_capture) which is what tests/embedder console use.
     * Called with the machine lock held: must not re-enter the
     * machine API. */
    void (*uart_tx)(void *user, uint8_t byte);
    void *uart_tx_user;
    /* Called on every virtio QueueNotify write (queue index, 0..3 as
     * written & 3), synchronously on the notifying vCPU's thread,
     * after the queue has been processed and the completion IRQ line
     * updated. May be NULL.
     * LOCK CONTEXT: called with the machine lock HELD (sys_bus_write
     * serialises device windows; QueueNotify processing runs under
     * it). The callback must be short (it blocks every other vCPU's
     * device access) and must NOT call any machine API that takes
     * the lock — sys_bus_read/write (device windows), sys_irq_pending,
     * sys_tick, sys_uart_rx_inject, sys_reset, sys_attach_* — the
     * mutex is non-recursive and that deadlocks. Safe from the
     * callback: recording state, waking another thread
     * (condvar/futex/eventfd), and the lock-free getters
     * sys_virtio_blk_stats / sys_virtio_blk_stats2 /
     * sys_virtio_blk_capacity_sectors / sys_ram_ptr / sys_ram_size.
     * Same contract as uart_tx above. */
    void (*virtio_notify)(void *user, uint32_t queue);
    void *virtio_notify_user;
} sys_config;

sys_machine *sys_create(const sys_config *cfg);
void sys_destroy(sys_machine *m);
void sys_reset(sys_machine *m);
unsigned sys_ncpus(const sys_machine *m);

/* --- virtio-blk backing --------------------------------------------------
 * Attach a file (pread/pwrite; FLUSH = fsync) or a caller-owned memory
 * buffer as the block device. Capacity is size/512 sectors. Attaching
 * sets DeviceID=2. Returns false on open/stat failure (machine left
 * with no media). Detach with path NULL / len 0 via sys_reset keeping
 * the attachment; sys_destroy closes the file. */
bool sys_attach_virtio_blk(sys_machine *m, const char *path, bool readonly);
bool sys_attach_virtio_blk_mem(sys_machine *m, void *buf, size_t len,
                               bool readonly);
uint64_t sys_virtio_blk_capacity_sectors(const sys_machine *m);
void sys_virtio_blk_stats(const sys_machine *m, uint64_t *reqs,
                          uint64_t *errors);
/* Extended virtio-blk counters (v0.3 diagnostics: where boot time
 * goes and whether completions are being IRQ-suppressed). All
 * counters are cumulative since sys_create / last sys_reset (the
 * virtio Status=0 device reset does not clear them, matching reqs).
 * reqs counts descriptor chains with a well-formed header+status
 * that reached dispatch; malformed chains complete in the used ring
 * without counting. Type counters split reqs by virtio-blk type
 * (IN/OUT/FLUSH/GET_ID; anything else is other_reqs, completed
 * UNSUPP). flush_fsync_ns is host time inside fsync() for FLUSH
 * requests on a file backing (0 for memory-backed: no fsync call).
 * suppressed_completions counts completed requests whose completion
 * IRQ was withheld because avail NO_INTERRUPT was still set when
 * re-read after the used-ring update. notify_count counts
 * QueueNotify writes (all queue indices). irq_raised counts queue
 * processings that asserted InterruptStatus bit0 + the SPI line. */
typedef struct sys_virtio_blk_counters {
    uint64_t reqs, errors;
    uint64_t read_reqs, write_reqs, flush_reqs, get_id_reqs, other_reqs;
    uint64_t flush_fsync_ns;
    uint64_t suppressed_completions;
    uint64_t notify_count;
    uint64_t irq_raised;
} sys_virtio_blk_counters;
/* Lock-free snapshot (fields read individually; a concurrent
 * QueueNotify may make the set span two instants). Safe to call
 * from the virtio_notify callback, unlike most of this API. */
void sys_virtio_blk_stats2(const sys_machine *m,
                           sys_virtio_blk_counters *out);
/* Debug snapshot: UART + GIC SPI33 state as text (for sysrun). */
void sys_debug_uart_gic(sys_machine *m, char *buf, size_t len);

/* --- bus ---------------------------------------------------------------
 * Physical-address access, as the DBT slow path / MMU walker sees it
 * after translation. Returns false on unmapped (caller raises external
 * abort / SError per its policy); reads of unmapped return 0 in *val.
 * size is 1,2,4,8. Device registers are naturally sized: sub-word
 * accesses to PL011/GIC/virtio are handled by byte-lane extraction.
 * The _cpu forms select the accessing vCPU (banked GICD SGI/PPI
 * registers and the GICC window are per-CPU); the plain forms are
 * cpu 0. */
bool sys_bus_read(sys_machine *m, uint64_t pa, unsigned size, uint64_t *val);
bool sys_bus_write(sys_machine *m, uint64_t pa, unsigned size, uint64_t val);
bool sys_bus_read_cpu(sys_machine *m, unsigned cpu, uint64_t pa,
                      unsigned size, uint64_t *val);
bool sys_bus_write_cpu(sys_machine *m, unsigned cpu, uint64_t pa,
                       unsigned size, uint64_t val);

/* RAM helpers for loaders/tests (PA must be inside RAM). */
uint8_t *sys_ram_ptr(sys_machine *m, uint64_t pa, uint64_t len);
uint64_t sys_ram_size(const sys_machine *m);
bool sys_load_image(sys_machine *m, uint64_t pa, const void *data, size_t len);

/* --- interrupts ---------------------------------------------------------
 * The core polls (or is woken by) these after each block / on WFI.
 * DAIF masking is the core's job; this reports the GIC output line
 * for that CPU. */
bool sys_irq_pending(sys_machine *m, unsigned cpu);
bool sys_fiq_pending(sys_machine *m, unsigned cpu); /* always false: no FIQ routing in v1 */
/* Drive an SPI line from a device outside the model (level=true) or
 * pulse it (edge-configured SPIs latch). intid must be >= 32. */
void sys_set_spi(sys_machine *m, unsigned intid, bool level);

/* --- time / generic timer ----------------------------------------------
 * Advance virtual time to now_ns (host monotonic, embedder-chosen epoch;
 * must be non-decreasing). Updates CNTVCT and timer PPI lines. */
void sys_tick(sys_machine *m, uint64_t now_ns);
uint64_t sys_cntfrq(const sys_machine *m);
uint64_t sys_cntvct(sys_machine *m);              /* virtual count */
uint64_t sys_cntpct(sys_machine *m);              /* physical count (= virtual in v1, CNTVOFF=0) */
/* Sysreg backing store for CNTV_CTL/CVAL/TVAL and CNTP_*. Writing TVAL
 * is CVAL = CNTVCT + (int32)tval. CTL: bit0 ENABLE, bit1 IMASK,
 * bit2 ISTATUS (read-only, computed). Per-CPU forms for multicore;
 * plain forms are cpu 0. */
uint64_t sys_timer_read_ctl(sys_machine *m, bool virt);
void sys_timer_write_ctl(sys_machine *m, bool virt, uint64_t v);
uint64_t sys_timer_read_cval(sys_machine *m, bool virt);
void sys_timer_write_cval(sys_machine *m, bool virt, uint64_t v);
void sys_timer_write_tval(sys_machine *m, bool virt, uint64_t v);
int64_t sys_timer_read_tval(sys_machine *m, bool virt);
uint64_t sys_timer_read_ctl_cpu(sys_machine *m, unsigned cpu, bool virt);
void sys_timer_write_ctl_cpu(sys_machine *m, unsigned cpu, bool virt, uint64_t v);
uint64_t sys_timer_read_cval_cpu(sys_machine *m, unsigned cpu, bool virt);
void sys_timer_write_cval_cpu(sys_machine *m, unsigned cpu, bool virt, uint64_t v);
void sys_timer_write_tval_cpu(sys_machine *m, unsigned cpu, bool virt, uint64_t v);
int64_t sys_timer_read_tval_cpu(sys_machine *m, unsigned cpu, bool virt);
/* Next timer deadline in ns (for WFI sleep / host timer arming),
 * or UINT64_MAX if no timer will fire. */
uint64_t sys_next_deadline_ns(sys_machine *m);
uint64_t sys_next_deadline_ns_cpu(sys_machine *m, unsigned cpu);

/* --- UART host side ------------------------------------------------------
 * RX: host bytes queue in an 8 KiB host ring and refill the 16-byte
 * PL011 FIFO as the guest drains it, so a typed command line longer
 * than the FIFO is not truncated (Phase 5). */
void sys_uart_rx_inject(sys_machine *m, const uint8_t *data, size_t len);
size_t sys_uart_capture(sys_machine *m, const uint8_t **ptr); /* TX log */
void sys_uart_capture_clear(sys_machine *m);
/* Test hook: hold TX FIFO draining (models a slow line) to exercise
 * TXFF/TX interrupt thresholds. Default false = instant drain. */
void sys_uart_set_tx_hold(sys_machine *m, bool hold);

#ifdef __cplusplus
}
#endif
#endif
