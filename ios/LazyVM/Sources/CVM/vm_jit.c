/* LazyVM JIT code-cache claim.
 *
 * Adapted from DBTBench's cbench.c claim machinery (which see for the
 * full protocol notes; behavior adapted from SiliconShift/Henge,
 * GPL-2.0-or-later, license text in bundle legal/): on iOS 26/TXM only
 * a debugger/trap servicer grants executable memory, via the
 * brk #0xf00d prepare command serviced by dbt-jit.js in the helper.
 * MAP_JIT needs the dynamic-codesigning entitlement, which SideStore
 * free signing strips (EPERM), so it is only a fallback route; plain
 * dual-map needs CS_DEBUGGED.
 *
 * Difference from DBTBench: size. A Linux boot translates far more
 * code than a benchmark (sysrun uses 256 MiB/vCPU on the host; the
 * kernel+init working set blew through 64 MiB there with systemd).
 * The brk prepare route allocates the region through debugserver, so
 * the claimable size on-device is unproven above DBTBench's 16 MiB.
 * Claim tries 64 MiB, then 32 MiB, then 16 MiB; a size only counts
 * if generated code executes at both the first and last page of the
 * region (a partially-prepared region must not pass). Flush-all on
 * code-cache exhaustion keeps a smaller cache correct, just slower.
 */
#include "cvm.h"
#include "vm_internal.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <setjmp.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <mach/mach.h>
#include <mach/vm_map.h>
/* MAP_JIT write-protect toggle: header-gated as macOS-only in the iOS
 * SDK but present in iOS libSystem; resolve via dlsym (as cbench.c). */
#include <dlfcn.h>
static void jit_write_protect(int enabled) {
    static void (*fn)(int) = NULL;
    static int tried = 0;
    if (!tried) {
        tried = 1;
        fn = (void (*)(int))dlsym(RTLD_DEFAULT, "pthread_jit_write_protect_np");
    }
    if (fn) fn(enabled);
}
#include <mach/mach_time.h>
#include <libkern/OSCacheControl.h>

#ifndef MAP_JIT
#define MAP_JIT 0x0800
#endif

/* Largest first; 16 MiB is the DBTBench-proven floor. */
static const size_t kClaimSizes[] = { 64u << 20, 32u << 20, 16u << 20 };

enum jit_route { ROUTE_NONE = 0, ROUTE_BRK, ROUTE_MAPJIT, ROUTE_PLAIN };

static uint8_t *g_code_rx = NULL; /* execute view (core code_cache) */
static uint8_t *g_code_rw = NULL; /* writable alias (== rx for MAP_JIT) */
static size_t g_code_size = 0;
static enum jit_route g_route = ROUTE_NONE;
static int g_jit_state = -1; /* -1 unknown, 0 no, 1 yes */
static char g_jit_msg[512] = "JIT not probed yet";

uint8_t *vm_code_rx(void) { return g_code_rx; }
uint8_t *vm_code_rw(void) { return g_code_rw; }
size_t vm_code_size(void) { return g_code_size; }
const char *vm_code_route_name(void) {
    switch (g_route) {
    case ROUTE_BRK: return "brk-prepared dual-map";
    case ROUTE_MAPJIT: return "MAP_JIT";
    case ROUTE_PLAIN: return "plain dual-map";
    default: return "none";
    }
}

const char *vm_core_status(void) {
    return "real DBT core + sys machine (1-2 vCPU, 256 MiB RAM, Alpine init+sh, virtio disk)";
}

/* ---- guarded execute self-test ---- */
static sigjmp_buf g_probe_jmp;
static volatile sig_atomic_t g_probe_running;
static void probe_handler(int sig) {
    if (g_probe_running) siglongjmp(g_probe_jmp, 1);
    signal(sig, SIG_DFL);
    raise(sig);
}

/* Write movz w0,#42; ret through rw+off, execute through rx+off. For
 * the MAP_JIT single mapping (rw==rx) the write-protect toggle
 * brackets the write. Returns 1 only if generated code really ran. */
static int jit_selftest_at(uint8_t *rx, uint8_t *rw, size_t off,
                           int mapjit_toggle) {
    static const uint32_t code[2] = { 0x52800540u, 0xD65F03C0u };
    if (!rx || !rw) return 0;
    struct sigaction sa, old_bus, old_segv, old_ill;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = probe_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, &old_bus);
    sigaction(SIGSEGV, &sa, &old_segv);
    sigaction(SIGILL, &sa, &old_ill);
    volatile int ok = 0;
    g_probe_running = 1;
    if (sigsetjmp(g_probe_jmp, 1) == 0) {
        if (mapjit_toggle) jit_write_protect(0);
        memcpy(rw + off, code, sizeof(code));
        if (mapjit_toggle) jit_write_protect(1);
        sys_icache_invalidate(rx + off, sizeof(code));
        uint32_t readback[2];
        memcpy(readback, rx + off, sizeof(readback));
        if (readback[0] == code[0] && readback[1] == code[1])
            ok = (((int (*)(void))(void *)(rx + off))() == 42);
    }
    g_probe_running = 0;
    sigaction(SIGBUS, &old_bus, NULL);
    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGILL, &old_ill, NULL);
    return ok;
}

/* Both ends: the last page must be prepared/executable too, or the
 * DBT would fault the first time the cache fills past the prepared
 * prefix — exactly the failure a 64 MiB claim must rule out. */
static int jit_selftest(uint8_t *rx, uint8_t *rw, size_t size,
                        int mapjit_toggle) {
    return jit_selftest_at(rx, rw, 0, mapjit_toggle) &&
           jit_selftest_at(rx, rw, size - 16, mapjit_toggle);
}

static int page_is_executable(void *p) {
    vm_address_t addr = (vm_address_t)p;
    vm_size_t size = 0;
    natural_t depth = 0;
    vm_region_submap_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
    kern_return_t kr = vm_region_recurse_64(mach_task_self(), &addr, &size,
                                            &depth,
                                            (vm_region_recurse_info_t)&info,
                                            &count);
    if (kr != KERN_SUCCESS) return 0;
    return (info.protection & VM_PROT_EXECUTE) != 0;
}

/* Writable alias of [rx, rx+size): right after it if free, else
 * anywhere. vm_protect to RW. NULL on failure (err in *errbuf). */
static uint8_t *rw_alias(uint8_t *rx, size_t size, char *errbuf, size_t errlen) {
    vm_address_t alias = (vm_address_t)(rx + size);
    vm_prot_t cur, max;
    kern_return_t kr = vm_remap(mach_task_self(), &alias, size, 0,
                                VM_FLAGS_FIXED, mach_task_self(),
                                (vm_address_t)rx, FALSE, &cur, &max,
                                VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        alias = 0;
        kr = vm_remap(mach_task_self(), &alias, size, 0, VM_FLAGS_ANYWHERE,
                      mach_task_self(), (vm_address_t)rx, FALSE, &cur, &max,
                      VM_INHERIT_NONE);
    }
    if (kr != KERN_SUCCESS) {
        snprintf(errbuf, errlen, "vm_remap alias failed: %d (%s)",
                 (int)kr, mach_error_string(kr));
        return NULL;
    }
    kr = vm_protect(mach_task_self(), alias, size, FALSE,
                    VM_PROT_READ | VM_PROT_WRITE);
    if (kr != KERN_SUCCESS) {
        snprintf(errbuf, errlen, "vm_protect alias RW failed: %d (%s)",
                 (int)kr, mach_error_string(kr));
        vm_deallocate(mach_task_self(), alias, size);
        return NULL;
    }
    return (uint8_t *)alias;
}

static int cs_debugged(void) {
    uint32_t flags = 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    long rc = syscall(169 /* SYS_csops */, getpid(), 0 /* CS_OPS_STATUS */,
                      &flags, sizeof(flags));
#pragma clang diagnostic pop
    return rc == 0 && (flags & 0x10000000u /* CS_DEBUGGED */);
}

/* ---- brk trap protocol (dbt-jit.js in the helper) ---- */
static volatile sig_atomic_t g_expecting_brk;
static void brk_guard_handler(int sig, siginfo_t *info, void *ctx) {
    (void)sig; (void)info;
    if (g_expecting_brk && ctx) {
        ucontext_t *uc = (ucontext_t *)ctx;
        uc->uc_mcontext->__ss.__pc += 4; /* step over brk */
        uc->uc_mcontext->__ss.__x[0] = 0; /* unserviced */
        return;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigaction(SIGTRAP, &sa, NULL);
    raise(SIGTRAP);
}

/* x16=1 prepare region (x0=addr or NULL for fresh, x1=size) ->
 * x0=executable addr if serviced; x16=0 detach. */
static uint64_t brk_jit_cmd(uint64_t cmd, uint64_t a0, uint64_t a1) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x16 __asm__("x16") = cmd;
    __asm__ volatile("brk #0xf00d"
                     : "+r"(x0)
                     : "r"(x1), "r"(x16)
                     : "memory");
    return x0;
}

/* brk #0x69 probe: script writes 0xE0000069 into x0. Unserviced:
 * guard sets x0=0. */
static uint64_t brk_probe(void) {
    register uint64_t x0 __asm__("x0") = 0;
    __asm__ volatile("brk #0x69" : "+r"(x0) : : "memory");
    return x0;
}

struct brk_guard { struct sigaction old_trap; };
static void brk_guard_install(struct brk_guard *g) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = brk_guard_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTRAP, &sa, &g->old_trap);
}
static void brk_guard_remove(struct brk_guard *g) {
    sigaction(SIGTRAP, &g->old_trap, NULL);
}

/* Route A: debugger-prepared region of `size` bytes. Request a FRESH
 * region (x0=NULL): the script allocates it RX via debugserver _M and
 * prepares every page. Then dual-map a writable alias locally; the RX
 * mapping persists after detach. On failure the caller may retry a
 * smaller size — but only while the servicer is still attached, so
 * the size ladder for this route runs inside one attach (detach once
 * at the end, either way, so the helper request completes). */
static int claim_brk(char *diag, size_t diaglen) {
    struct brk_guard guard;
    brk_guard_install(&guard);
    g_expecting_brk = 1;
    uint64_t probe = brk_probe();
    g_expecting_brk = 0;
    if ((uint32_t)probe == 0) {
        brk_guard_remove(&guard);
        snprintf(diag, diaglen, "brk: no trap servicer (probe unanswered)");
        return 0;
    }
    char last[192] = "brk: no size tried";
    int ok = 0;
    for (size_t si = 0; si < sizeof(kClaimSizes) / sizeof(kClaimSizes[0]) && !ok; si++) {
        size_t size = kClaimSizes[si];
        uint8_t *rx = NULL;
        for (int attempt = 0; attempt < 3 && !rx; attempt++) {
            g_expecting_brk = 1;
            uint64_t r = brk_jit_cmd(1, 0, size);
            g_expecting_brk = 0;
            if (r && (r & 0x3FFF) == 0) rx = (uint8_t *)(uintptr_t)r;
            else if (attempt < 2) usleep(50 * 1000);
        }
        char alias_err[128] = "";
        uint8_t *rw = rx ? rw_alias(rx, size, alias_err, sizeof(alias_err))
                         : NULL;
        ok = rw && jit_selftest(rx, rw, size, 0);
        if (ok) {
            g_code_rx = rx;
            g_code_rw = rw;
            g_code_size = size;
            g_route = ROUTE_BRK;
            snprintf(diag, diaglen,
                     "brk-prepared dual-map %zu MiB rx=%p rw=%p",
                     size >> 20, (void *)rx, (void *)rw);
        } else {
            if (!rx)
                snprintf(last, sizeof(last),
                         "brk %zu MiB: prepare returned no region (probe=0x%llx)",
                         size >> 20, (unsigned long long)probe);
            else if (!rw)
                snprintf(last, sizeof(last), "brk %zu MiB: rx=%p but %s",
                         size >> 20, (void *)rx, alias_err);
            else
                snprintf(last, sizeof(last),
                         "brk %zu MiB: rx=%p rw=%p but execute self-test "
                         "(first/last page) failed",
                         size >> 20, (void *)rx, (void *)rw);
            if (rw) vm_deallocate(mach_task_self(), (vm_address_t)rw, size);
            if (rx) vm_deallocate(mach_task_self(), (vm_address_t)rx, size);
        }
    }
    /* Detach either way so the helper request completes. */
    g_expecting_brk = 1;
    (void)brk_jit_cmd(0, 0, 0);
    g_expecting_brk = 0;
    brk_guard_remove(&guard);
    if (!ok) snprintf(diag, diaglen, "%s", last);
    return ok;
}

/* Route B: MAP_JIT (needs dynamic-codesigning entitlement). */
static int claim_mapjit(char *diag, size_t diaglen) {
    char last[192] = "MAP_JIT: no size tried";
    for (size_t si = 0; si < sizeof(kClaimSizes) / sizeof(kClaimSizes[0]); si++) {
        size_t size = kClaimSizes[si];
        errno = 0;
        void *p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED) {
            snprintf(last, sizeof(last), "MAP_JIT %zu MiB mmap failed: errno %d (%s)",
                     size >> 20, errno, strerror(errno));
            continue;
        }
        if (!page_is_executable(p) || !page_is_executable((uint8_t *)p + size - 16384)) {
            snprintf(last, sizeof(last),
                     "MAP_JIT %zu MiB region granted without execute permission",
                     size >> 20);
            munmap(p, size);
            continue;
        }
        if (!jit_selftest((uint8_t *)p, (uint8_t *)p, size, 1)) {
            snprintf(last, sizeof(last),
                     "MAP_JIT %zu MiB execute self-test failed", size >> 20);
            munmap(p, size);
            continue;
        }
        g_code_rx = g_code_rw = (uint8_t *)p;
        g_code_size = size;
        g_route = ROUTE_MAPJIT;
        snprintf(diag, diaglen, "MAP_JIT %zu MiB rx=rw=%p", size >> 20, p);
        return 1;
    }
    snprintf(diag, diaglen, "%s", last);
    return 0;
}

/* Route C: plain memory made executable, only when CS_DEBUGGED
 * (pre-iOS 26 debugger/TrollStore layouts from Henge). */
static int claim_plain(char *diag, size_t diaglen) {
    if (!cs_debugged()) {
        snprintf(diag, diaglen, "plain: CS_DEBUGGED not set");
        return 0;
    }
    char last[192] = "plain: no layout tried";
    for (size_t si = 0; si < sizeof(kClaimSizes) / sizeof(kClaimSizes[0]); si++) {
        size_t size = kClaimSizes[si];
        uint8_t *base = mmap(NULL, size * 2, PROT_NONE,
                             MAP_PRIVATE | MAP_ANON, -1, 0);
        if (base == MAP_FAILED) {
            snprintf(last, sizeof(last), "plain %zu MiB reserve failed: errno %d (%s)",
                     size >> 20, errno, strerror(errno));
            continue;
        }
        static const int first_prot[2] = { PROT_READ | PROT_WRITE | PROT_EXEC,
                                           PROT_READ | PROT_EXEC };
        static const char *const layout[2] = { "rwx-then-rx", "rx" };
        int done = 0;
        for (int i = 0; i < 2 && !done; i++) {
            errno = 0;
            uint8_t *rx = mmap(base, size, first_prot[i],
                               MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
            if (rx == MAP_FAILED) {
                snprintf(last, sizeof(last), "plain %zu MiB (%s) mmap errno %d (%s)",
                         size >> 20, layout[i], errno, strerror(errno));
                continue;
            }
            vm_address_t alias = (vm_address_t)(base + size);
            vm_prot_t cur, max;
            kern_return_t kr = vm_remap(mach_task_self(), &alias, size, 0,
                                        VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                        mach_task_self(), (vm_address_t)rx,
                                        FALSE, &cur, &max, VM_INHERIT_NONE);
            if (kr != KERN_SUCCESS) {
                snprintf(last, sizeof(last), "plain %zu MiB (%s) vm_remap %d (%s)",
                         size >> 20, layout[i], (int)kr, mach_error_string(kr));
                continue;
            }
            uint8_t *rw = (uint8_t *)alias;
            kr = vm_protect(mach_task_self(), alias, size, FALSE,
                            VM_PROT_READ | VM_PROT_WRITE);
            if (kr == KERN_SUCCESS)
                kr = vm_protect(mach_task_self(), (vm_address_t)rx, size, FALSE,
                                VM_PROT_READ | VM_PROT_EXECUTE);
            if (kr != KERN_SUCCESS) {
                snprintf(last, sizeof(last), "plain %zu MiB (%s) vm_protect %d (%s)",
                         size >> 20, layout[i], (int)kr, mach_error_string(kr));
                continue;
            }
            if (!page_is_executable(rx)) {
                snprintf(last, sizeof(last),
                         "plain %zu MiB (%s) kernel dropped execute permission",
                         size >> 20, layout[i]);
                continue;
            }
            if (jit_selftest(rx, rw, size, 0)) {
                g_code_rx = rx;
                g_code_rw = rw;
                g_code_size = size;
                g_route = ROUTE_PLAIN;
                snprintf(diag, diaglen, "plain dual-map (%s) %zu MiB rx=%p rw=%p",
                         layout[i], size >> 20, (void *)rx, (void *)rw);
                done = 1;
                break;
            }
            snprintf(last, sizeof(last),
                     "plain %zu MiB (%s) execute self-test failed",
                     size >> 20, layout[i]);
        }
        if (done) return 1;
        munmap(base, size * 2);
    }
    snprintf(diag, diaglen, "%s", last);
    return 0;
}

/* Claim once, routes in order: brk-prepared, MAP_JIT, plain.
 * Never fails solely because MAP_JIT mmap failed. */
static int claim_region(void) {
    if (g_code_rx && g_jit_state == 1) return 1;
    char d_brk[256], d_mapjit[256], d_plain[256];
    if (claim_brk(d_brk, sizeof(d_brk)) ||
        claim_mapjit(d_mapjit, sizeof(d_mapjit)) ||
        claim_plain(d_plain, sizeof(d_plain))) {
        const char *d = g_route == ROUTE_BRK ? d_brk :
                        g_route == ROUTE_MAPJIT ? d_mapjit : d_plain;
        g_jit_state = 1;
        snprintf(g_jit_msg, sizeof(g_jit_msg), "JIT enabled (%s)", d);
        return 1;
    }
    g_jit_state = 0;
    snprintf(g_jit_msg, sizeof(g_jit_msg),
             "JIT claim failed [%s] [%s] [%s]", d_brk, d_mapjit, d_plain);
    return 0;
}

int vm_jit_claim_region(char *msg, int msglen) {
    int ok = claim_region();
    if (msg && msglen > 0) snprintf(msg, (size_t)msglen, "%s", g_jit_msg);
    return ok;
}

int vm_jit_available(char *msg, int msglen) {
    if (g_jit_state < 0) claim_region();
    if (msg && msglen > 0) snprintf(msg, (size_t)msglen, "%s", g_jit_msg);
    return g_jit_state == 1;
}

int vm_jit_reprobe(char *msg, int msglen) {
    if (!(g_code_rx && g_jit_state == 1)) claim_region();
    if (msg && msglen > 0) snprintf(msg, (size_t)msglen, "%s", g_jit_msg);
    return g_jit_state == 1;
}

/* ---- dbt_config callbacks for the claimed route ---- */
void vm_icache_flush(void *p, size_t n) { sys_icache_invalidate(p, n); }

void vm_code_writable(bool writable) {
    /* Only the MAP_JIT single mapping toggles; dual-mapped routes
     * write through the RW alias and need no toggle. NOTE:
     * pthread_jit_write_protect_np is per-thread — the core calls
     * this on the vCPU thread that emits, which is the thread that
     * executes, so the toggle is correctly scoped. */
    if (g_route == ROUTE_MAPJIT) jit_write_protect(writable ? 0 : 1);
}

uint64_t vm_now_ns(void *opaque) {
    (void)opaque;
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}

/* __builtin___clear_cache lowers to __clear_cache, which iOS
 * compiler-rt doesn't provide. The DBT core's default icache flush
 * references it; route to sys_icache_invalidate. */
void __clear_cache(void *start, void *end) {
    sys_icache_invalidate(start, (size_t)((char *)end - (char *)start));
}
