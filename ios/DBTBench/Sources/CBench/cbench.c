/* iOS benchmark bridge: JIT allocation/probe, timing, mode dispatch.
 * Bench sources, runner, registry, guest blobs and the DBT core are
 * synced into this target by ios/build_ipa.sh (see that script).
 *
 * JIT region claim protocol behavior adapted from SiliconShift/Henge
 * (GPL-2.0-or-later; license text in bundle legal/): on iOS 26/TXM
 * only a debugger/trap servicer grants executable memory, via the
 * brk #0xf00d prepare command serviced by dbt-jit.js in the helper.
 * MAP_JIT needs the dynamic-codesigning entitlement, which SideStore
 * free signing strips (EPERM), so it is only a fallback route.
 */
#include "cbench.h"
#include "bench_common.h"
#include "realistic_common.h"
#include "bench_runner.h"
#include "guest_blobs.h"
#include "core_flag.h"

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
/* The MAP_JIT write-protect toggle is header-gated as macOS-only in
 * the iOS SDK, but the symbol exists in iOS libSystem and is the
 * standard toggle used by JIT apps. Resolve it via dlsym so the
 * unavailable declaration never enters this translation unit. */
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

#define CODE_CACHE_SIZE (16u << 20)

enum jit_route { ROUTE_NONE = 0, ROUTE_BRK, ROUTE_MAPJIT, ROUTE_PLAIN };

static uint8_t *g_guest_mem = NULL;
static uint8_t *g_code_rx = NULL; /* execute view (core code_cache) */
static uint8_t *g_code_rw = NULL; /* writable alias (== rx for MAP_JIT) */
static enum jit_route g_route = ROUTE_NONE;
static uint8_t *g_scratch = NULL;
static int g_jit_state = -1; /* -1 unknown, 0 no, 1 yes */
static char g_jit_msg[512] = "JIT not probed yet";

const char *cbench_core_status(void) {
#ifdef DBT_STUB_CORE
    return "STUB core — DBT/interpreter NOT linked (build-time fallback)";
#else
    return "real DBT core linked";
#endif
}

/* Suite order: synthetic nine first (frozen geomean-8 + coremark,
 * indices unchanged from build 13), then realistic six with their
 * own geomean -- never folded into geomean-8. */
static const bench_desc *desc_at(int idx) {
    if (idx < 0) return NULL;
    if (idx < bench_count) return &bench_registry[idx];
    if (idx < bench_count + realistic_count)
        return &realistic_registry[idx - bench_count];
    return NULL;
}

int cbench_count(void) { return bench_count + realistic_count; }

void cbench_info_at(int idx, cbench_info *out) {
    memset(out, 0, sizeof(*out));
    const bench_desc *b = desc_at(idx);
    if (!b) return;
    snprintf(out->name, sizeof(out->name), "%s", b->name);
    snprintf(out->title, sizeof(out->title), "%s", b->title);
    snprintf(out->work, sizeof(out->work), "%s", b->work);
    out->expected = b->expected;
    out->suite = idx >= bench_count ? 1 : 0;
}

/* ---- guarded execute self-test ---- */
static sigjmp_buf g_probe_jmp;
static volatile sig_atomic_t g_probe_running;
static void probe_handler(int sig) {
    if (g_probe_running) siglongjmp(g_probe_jmp, 1);
    signal(sig, SIG_DFL);
    raise(sig);
}

/* Write movz w0,#42; ret through rw, execute through rx. For the
 * MAP_JIT single mapping (rw==rx) the write-protect toggle brackets
 * the write. Returns 1 only if generated code really ran. */
static int jit_selftest(uint8_t *rx, uint8_t *rw, int mapjit_toggle) {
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
        memcpy(rw, code, sizeof(code));
        if (mapjit_toggle) jit_write_protect(1);
        sys_icache_invalidate(rx, sizeof(code));
        uint32_t readback[2];
        memcpy(readback, rx, sizeof(readback));
        if (readback[0] == code[0] && readback[1] == code[1])
            ok = (((int (*)(void))(void *)rx)() == 42);
    }
    g_probe_running = 0;
    sigaction(SIGBUS, &old_bus, NULL);
    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGILL, &old_ill, NULL);
    return ok;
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

/* brk #0x69 probe: script writes 0xE0000069 into x0 (either byte
 * order, upper half may be garbage). Unserviced: guard sets x0=0. */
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

/* Route A: debugger-prepared region. Request a FRESH region
 * (x0=NULL): the script allocates it RX via debugserver _M and
 * prepares every page; handing in our own plain RW address does not
 * get pages prepared (Henge/SiliconShift evidence). Then dual-map a
 * writable alias locally; RX mapping persists after detach. */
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
    uint8_t *rx = NULL;
    for (int attempt = 0; attempt < 3 && !rx; attempt++) {
        g_expecting_brk = 1;
        uint64_t r = brk_jit_cmd(1, 0, CODE_CACHE_SIZE);
        g_expecting_brk = 0;
        if (r && (r & 0x3FFF) == 0) rx = (uint8_t *)(uintptr_t)r;
        else if (attempt < 2) usleep(50 * 1000);
    }
    char alias_err[128] = "";
    uint8_t *rw = rx ? rw_alias(rx, CODE_CACHE_SIZE,
                                alias_err, sizeof(alias_err)) : NULL;
    int ok = rw && jit_selftest(rx, rw, 0);
    /* Detach either way so the helper request completes. */
    g_expecting_brk = 1;
    (void)brk_jit_cmd(0, 0, 0);
    g_expecting_brk = 0;
    brk_guard_remove(&guard);
    if (!ok) {
        if (!rx)
            snprintf(diag, diaglen,
                     "brk: prepare returned no region (probe=0x%llx)",
                     (unsigned long long)probe);
        else if (!rw)
            snprintf(diag, diaglen, "brk: rx=%p but %s", (void *)rx, alias_err);
        else
            snprintf(diag, diaglen,
                     "brk: rx=%p rw=%p but execute self-test failed",
                     (void *)rx, (void *)rw);
        if (rw) vm_deallocate(mach_task_self(), (vm_address_t)rw, CODE_CACHE_SIZE);
        if (rx) vm_deallocate(mach_task_self(), (vm_address_t)rx, CODE_CACHE_SIZE);
        return 0;
    }
    g_code_rx = rx;
    g_code_rw = rw;
    g_route = ROUTE_BRK;
    snprintf(diag, diaglen, "brk-prepared dual-map rx=%p rw=%p",
             (void *)rx, (void *)rw);
    return 1;
}

/* Route B: MAP_JIT (needs dynamic-codesigning entitlement). */
static int claim_mapjit(char *diag, size_t diaglen) {
    errno = 0;
    void *p = mmap(NULL, CODE_CACHE_SIZE,
                   PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) {
        snprintf(diag, diaglen, "MAP_JIT mmap failed: errno %d (%s)",
                 errno, strerror(errno));
        return 0;
    }
    if (!page_is_executable(p)) {
        snprintf(diag, diaglen, "MAP_JIT region granted without execute permission");
        munmap(p, CODE_CACHE_SIZE);
        return 0;
    }
    if (!jit_selftest((uint8_t *)p, (uint8_t *)p, 1)) {
        snprintf(diag, diaglen, "MAP_JIT execute self-test failed");
        munmap(p, CODE_CACHE_SIZE);
        return 0;
    }
    g_code_rx = g_code_rw = (uint8_t *)p;
    g_route = ROUTE_MAPJIT;
    snprintf(diag, diaglen, "MAP_JIT rx=rw=%p", p);
    return 1;
}

/* Route C: plain memory made executable, only when CS_DEBUGGED
 * (pre-iOS 26 debugger/TrollStore layouts from Henge). */
static int claim_plain(char *diag, size_t diaglen) {
    if (!cs_debugged()) {
        snprintf(diag, diaglen, "plain: CS_DEBUGGED not set");
        return 0;
    }
    size_t size = CODE_CACHE_SIZE;
    uint8_t *base = mmap(NULL, size * 2, PROT_NONE,
                         MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) {
        snprintf(diag, diaglen, "plain reserve failed: errno %d (%s)",
                 errno, strerror(errno));
        return 0;
    }
    static const int first_prot[2] = { PROT_READ | PROT_WRITE | PROT_EXEC,
                                       PROT_READ | PROT_EXEC };
    static const char *const layout[2] = { "rwx-then-rx", "rx" };
    char last[160] = "plain: no layout tried";
    for (int i = 0; i < 2; i++) {
        errno = 0;
        uint8_t *rx = mmap(base, size, first_prot[i],
                           MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
        if (rx == MAP_FAILED) {
            snprintf(last, sizeof(last), "plain (%s) mmap errno %d (%s)",
                     layout[i], errno, strerror(errno));
            continue;
        }
        /* Writable alias fixed in the reserved second half. */
        vm_address_t alias = (vm_address_t)(base + size);
        vm_prot_t cur, max;
        kern_return_t kr = vm_remap(mach_task_self(), &alias, size, 0,
                                    VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                    mach_task_self(), (vm_address_t)rx,
                                    FALSE, &cur, &max, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS) {
            snprintf(last, sizeof(last), "plain (%s) vm_remap %d (%s)",
                     layout[i], (int)kr, mach_error_string(kr));
            continue;
        }
        uint8_t *rw = (uint8_t *)alias;
        kr = vm_protect(mach_task_self(), alias, size, FALSE,
                        VM_PROT_READ | VM_PROT_WRITE);
        if (kr == KERN_SUCCESS)
            kr = vm_protect(mach_task_self(), (vm_address_t)rx, size, FALSE,
                            VM_PROT_READ | VM_PROT_EXECUTE);
        if (kr != KERN_SUCCESS) {
            snprintf(last, sizeof(last), "plain (%s) vm_protect %d (%s)",
                     layout[i], (int)kr, mach_error_string(kr));
            continue;
        }
        if (!page_is_executable(rx)) {
            snprintf(last, sizeof(last),
                     "plain (%s) kernel dropped execute permission", layout[i]);
            continue;
        }
        if (jit_selftest(rx, rw, 0)) {
            g_code_rx = rx;
            g_code_rw = rw;
            g_route = ROUTE_PLAIN;
            snprintf(diag, diaglen, "plain dual-map (%s) rx=%p rw=%p",
                     layout[i], (void *)rx, (void *)rw);
            return 1;
        }
        snprintf(last, sizeof(last), "plain (%s) execute self-test failed",
                 layout[i]);
    }
    snprintf(diag, diaglen, "%s", last);
    munmap(base, size * 2);
    return 0;
}

/* Claim once, routes in order: brk-prepared, MAP_JIT, plain.
 * Never fails solely because MAP_JIT mmap failed. */
static int claim_region(void) {
    if (g_code_rx && g_jit_state == 1) return 1;
    char d_brk[192], d_mapjit[192], d_plain[192];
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

int cbench_jit_claim_region(char *msg, int msglen) {
    int ok = claim_region();
    if (msg && msglen > 0) snprintf(msg, (size_t)msglen, "%s", g_jit_msg);
    return ok;
}

int cbench_jit_available(char *msg, int msglen) {
    if (g_jit_state < 0) claim_region();
    if (msg && msglen > 0) snprintf(msg, (size_t)msglen, "%s", g_jit_msg);
    return g_jit_state == 1;
}

int cbench_jit_reprobe(char *msg, int msglen) {
    if (!(g_code_rx && g_jit_state == 1)) claim_region();
    if (msg && msglen > 0) snprintf(msg, (size_t)msglen, "%s", g_jit_msg);
    return g_jit_state == 1;
}

/* ---- DBT callbacks ---- */
static void cb_icache_flush(void *p, size_t n) { sys_icache_invalidate(p, n); }
static void cb_code_writable(bool writable) {
    /* Only the MAP_JIT single mapping toggles; dual-mapped routes
     * write through the RW alias and need no toggle. */
    if (g_route == ROUTE_MAPJIT) jit_write_protect(writable ? 0 : 1);
}

static int ensure_buffers(int need_jit) {
    if (!g_guest_mem) {
        g_guest_mem = mmap(NULL, BENCH_GUEST_SIZE, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON, -1, 0);
        if (g_guest_mem == MAP_FAILED) { g_guest_mem = NULL; return -1; }
    }
    if (!g_scratch) {
        g_scratch = malloc(BENCH_SCRATCH_SIZE);
        if (!g_scratch) return -1;
    }
    if (need_jit && !claim_region()) return -1;
    return 0;
}

static double ticks_to_ms(uint64_t ticks) {
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)ticks * (double)tb.numer / (double)tb.denom / 1e6;
}

static uint64_t cb_now_ns(void *opaque) {
    (void)opaque;
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}

static void fill_dbt_stats(cbench_result *out, const bench_guest_result *r,
                           const bench_desc *b) {
    out->checksum = r->checksum;
    out->trap = r->trap;
    out->trap_pc = r->trap_pc;
    out->trap_insn = r->trap_insn;
    out->ok = r->ok && (r->checksum == b->expected);
    out->blocks = r->stats.blocks_translated;
    out->dispatcher_entries = r->stats.dispatcher_entries;
    out->chain_patches = r->stats.chain_patches;
    out->indirect_exits = r->stats.indirect_exits;
    out->host_insns_emitted = r->stats.host_insns_emitted;
    out->guest_insns_translated = r->stats.guest_insns_translated;
    out->host_insns_live = r->stats.host_insns_live;
    out->guest_insns_live = r->stats.guest_insns_live;
    out->mem_slow_exits = r->stats.mem_slow_exits;
    out->mem_checks_emitted = r->stats.mem_checks_emitted;
    out->mem_proven_emitted = r->stats.mem_proven_emitted;
    out->smc_checks_emitted = r->stats.smc_checks_emitted;
    out->spill_loads_emitted = r->stats.spill_loads_emitted;
    out->spill_stores_emitted = r->stats.spill_stores_emitted;
    out->reopt_blocks = r->stats.reopt_blocks;
    out->code_cache_flushes = r->stats.code_cache_flushes;
    out->invalidations = r->stats.invalidations;
    out->pic_installs = r->stats.pic_installs;
    out->pic_demotions = r->stats.pic_demotions;
    out->pic_misses = r->stats.pic_misses;
    out->idiom_blocks = r->stats.idiom_blocks;
    out->leaf_blocks = r->stats.leaf_blocks;
    out->translation_ms = (double)r->stats.translate_ns / 1e6;
    out->reopt_ms = (double)r->stats.reopt_ns / 1e6;
}

int cbench_run(int idx, int mode, cbench_result *out) {
    memset(out, 0, sizeof(*out));
    out->trap = -1;
    const bench_desc *b = desc_at(idx);
    if (!b) return -1;

    if (mode == CBENCH_NATIVE) {
        if (ensure_buffers(0) != 0) return -1;
        memset(g_scratch, 0, BENCH_SCRATCH_SIZE);
        uint64_t t0 = mach_absolute_time();
        out->checksum = b->native_fn(g_scratch, BENCH_SCRATCH_SIZE);
        out->ms = ticks_to_ms(mach_absolute_time() - t0);
        out->ok = (out->checksum == b->expected);
        return 0;
    }

    /* guest modes */
    const guest_blob_desc *blob = NULL;
    for (int i = 0; i < guest_blob_count; i++)
        if (strcmp(guest_blobs[i].name, b->name) == 0) blob = &guest_blobs[i];
    if (!blob) return -1;

    int use_interp = (mode == CBENCH_INTERP);
    if (!use_interp && !cbench_jit_available(NULL, 0)) {
        out->trap = -2; /* JIT unavailable */
        return -1;
    }
    if (ensure_buffers(!use_interp) != 0) return -1;

    /* Interpreter still gets a (dummy) code-cache pointer: dbt_create
     * may require non-NULL. Reuse guest mem tail if no JIT cache. */
    uint8_t *cache = g_code_rx ? g_code_rx : g_guest_mem;
    uint8_t *cache_rw = (g_code_rx && g_code_rw != g_code_rx)
                            ? g_code_rw : NULL;
    size_t cache_size = g_code_rx ? CODE_CACHE_SIZE : 4096;

    if (use_interp) {
        bench_guest_result r;
        uint64_t t0 = mach_absolute_time();
        int rc = bench_run_guest(blob->data, blob->len, 1,
                                 g_guest_mem, cache, cache_rw, cache_size,
                                 cb_icache_flush, NULL, &r);
        out->ms = ticks_to_ms(mach_absolute_time() - t0);
        if (rc != 0) return -1;
        fill_dbt_stats(out, &r, b);
        return 0;
    }
    /* DBT cold/warm/headline: session 1 cold (fresh ctx, translation
     * incl.) then warm (same ctx, cached blocks); session 2 fresh
     * ctx = headline 2nd-run number comparable with build 4. */
    bench_dbt_session session;
    if (bench_dbt_session_create(blob->data, blob->len, g_guest_mem,
                                 cache, cache_rw, cache_size,
                                 cb_icache_flush, cb_code_writable,
                                 cb_now_ns, NULL, &session) != 0)
        return -1;
    bench_guest_result r;
    uint64_t t0 = mach_absolute_time();
    bench_dbt_session_run(&session, &r);
    out->ms_cold = ticks_to_ms(mach_absolute_time() - t0);
    fill_dbt_stats(out, &r, b);
    if (!out->ok) { bench_dbt_session_destroy(&session); return 0; }
    t0 = mach_absolute_time();
    bench_dbt_session_run(&session, &r);
    out->ms_warm = ticks_to_ms(mach_absolute_time() - t0);
    bench_dbt_session_destroy(&session);
    if (bench_dbt_session_create(blob->data, blob->len, g_guest_mem,
                                 cache, cache_rw, cache_size,
                                 cb_icache_flush, cb_code_writable,
                                 cb_now_ns, NULL, &session) != 0)
        return -1;
    t0 = mach_absolute_time();
    bench_dbt_session_run(&session, &r);
    out->ms = ticks_to_ms(mach_absolute_time() - t0);
    bench_dbt_session_destroy(&session);
    return 0;
}

/* __builtin___clear_cache lowers to __clear_cache, which iOS
 * compiler-rt doesn't provide. The DBT core's default icache flush
 * references it; route to sys_icache_invalidate. */
void __clear_cache(void *start, void *end) {
    sys_icache_invalidate(start, (size_t)((char *)end - (char *)start));
}
