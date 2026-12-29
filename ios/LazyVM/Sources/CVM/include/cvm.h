/* C bridge between SwiftUI and the LazyVM guest runner.
 *
 * LazyVM v0.3 (build 3): 1 vCPU by default (2 vCPU experimental,
 * slower boot), WFI wake generation counter (no lost wake on peer
 * SGI / virtio completion), guest init phase timestamps + noatime
 * mount. v0.2 added 1-or-2 vCPUs, 256 MiB guest RAM, Alpine Image +
 * initramfs + DTB booted in LazyDBT system mode on the sys/ machine
 * model, PL011 UART as the console, optional virtio-blk disk.
 * DBT only — no interpreter fallback; the VM starts only after the
 * JIT code-cache region has been claimed (built-in helper / StikDebug
 * brk protocol, MAP_JIT, or plain dual-map, in that order). With
 * 2 vCPUs the claimed region is split equally, one slice per vCPU;
 * cpu0 starts immediately, cpu1 starts only when the guest issues
 * PSCI CPU_ON (so the DTB must describe 2 CPUs for SMP to engage). */
#ifndef CVM_H
#define CVM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* JIT claim, same protocol as DBTBench's cbench (vm_jit.c), except the
 * code cache is claimed as large as the route allows: 64 MiB first,
 * then 32 MiB, then the DBTBench-proven 16 MiB. A size only counts if
 * generated code executes at BOTH ends of the region. The claimed size
 * is reported in the message and in vm_stats.code_cache_size. */
int vm_jit_available(char *msg, int msglen);
int vm_jit_reprobe(char *msg, int msglen);
int vm_jit_claim_region(char *msg, int msglen);

/* "real DBT core + sys machine ..." — shown in-app so a stub or
 * mis-synced build can never masquerade as a VM proof. */
const char *vm_core_status(void);

enum {
    VM_STATE_IDLE = 0,    /* never started (or stopped and cleaned up) */
    VM_STATE_RUNNING = 1,
    VM_STATE_STOPPED = 2, /* guest trapped out / powered off / user stop */
    VM_STATE_FAILED = 3   /* start failed; see console + err */
};

typedef struct {
    int state;              /* VM_STATE_* */
    int trap;               /* dbt_trap_kind of final exit, -1 if none */
    uint64_t pc;            /* cpu0 guest PC at last budget slice */
    uint64_t blocks;        /* blocks_translated, summed over vCPUs */
    uint64_t dispatcher;    /* dispatcher_entries, summed over vCPUs */
    uint64_t indirect;      /* indirect_exits, summed over vCPUs */
    uint64_t code_used;     /* code_cache_used bytes, summed over vCPUs */
    uint64_t code_cache_size; /* total claimed region, 0 before claim */
    uint64_t flushes;       /* code_cache_flushes, summed over vCPUs */
    uint64_t uart_bytes;    /* total UART TX bytes from the guest */
    double elapsed_s;       /* wall time since guest start */
    /* v0.2 (appended; existing field offsets unchanged) */
    int ncpus;              /* configured vCPUs of current/last start
                               attempt (1 or 2); 0 before first start.
                               cpu1 runs only after guest PSCI CPU_ON */
    int disk_attached;      /* 1 if a virtio-blk disk is attached to the
                               current/last machine, else 0 */
    double boot_ready_s;    /* seconds from guest start (same epoch as
                               elapsed_s) until the guest UART output
                               first contained "LAZYVM_READY"; -1 until
                               seen. Reset on every start, retained
                               after stop */
    uint64_t virtio_reqs;   /* completed virtio-blk requests (0 with no
                               disk); snapshotted each budget slice */
    /* v0.3 boot-stall counters (appended) */
    uint64_t virtio_flush_reqs; /* FLUSH requests completed */
    double virtio_flush_ms;     /* host ms inside fsync() for FLUSH */
    uint64_t virtio_suppressed; /* completions with NO_INTERRUPT set */
    uint64_t bcast_sent;        /* cross-vCPU invalidation rendezvous,
                                   summed over vCPUs (DSB-deferred) */
    uint64_t bcast_coalesced;   /* deferred entries absorbed/coalesced */
} vm_stats;

/* Load kernel (gzip-compressed arm64 Image), DTB and initrd from the
 * given bundle paths and start the vCPU thread(s).
 *
 * disk_path: NULL or "" for no disk; otherwise a writable file
 * (>= 512 bytes) attached read-write as virtio-blk (DeviceID=2).
 * With no disk the virtio slot probes empty (DeviceID=0).
 * initrd_path: NULL or "" for no initrd (the DTB must then not
 * declare one, or the load fails with a clear error).
 * ncpus: 1 or 2; anything else returns -1 and leaves any running
 * VM untouched (same for a missing/unwritable disk or unclaimed JIT:
 * cheap validation happens before the old VM is torn down).
 *
 * Requires JIT already claimed (vm_jit_claim_region /
 * vm_jit_available == 1); returns 0 on success, -1 with a
 * human-readable err otherwise. If a previous VM is still running it
 * is stopped and joined first, so Start-after-Stop is a clean reboot
 * (fresh machine + fresh DBT ctxs over the same claimed code-cache
 * region, split equally between the vCPUs). Call from a background
 * thread: file IO + inflate + 256 MiB RAM setup happen here. */
int vm_start2(const char *kernel_gz_path, const char *dtb_path,
              const char *initrd_path, const char *disk_path,
              int ncpus, char *err, int errlen);

/* v0.1 entry point: vm_start2 with no disk, 1 vCPU. */
int vm_start(const char *kernel_gz_path, const char *dtb_path,
             const char *initrd_path, char *err, int errlen);

/* Ask all vCPU threads to stop at the next budget slice / WFI wait
 * and join them. Safe to call when idle. Blocks until every started
 * vCPU thread exits (bounded by one dbt_run budget slice). */
void vm_stop(void);

int vm_is_running(void);

/* Queue host bytes into the PL011 RX FIFO (guest tty echoes). */
void vm_send_input(const uint8_t *data, int len);

/* Drain pending UART TX bytes (plus [LazyVM] status lines) into buf.
 * Returns bytes copied. Poll from the UI timer. */
int vm_poll_output(char *buf, int cap);

/* Snapshot stats (written by each vCPU thread into its own slot each
 * budget slice and summed there, so this never races a DBT ctx). */
void vm_get_stats(vm_stats *out);

#ifdef __cplusplus
}
#endif
#endif
