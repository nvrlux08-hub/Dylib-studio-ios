/* C bridge between SwiftUI and the benchmark/DBT code. */
#ifndef CBENCH_H
#define CBENCH_H

#include <stdint.h>

typedef struct {
    char name[32];
    char title[64];
    char work[64];
    uint64_t expected;
    int suite;            /* 0 synthetic (geomean-8 + coremark),
                             1 realistic (own geomean, build 14) */
} cbench_info;

typedef struct {
    double ms;            /* headline: 2nd fresh-ctx run (build-4
                             comparable), translation included */
    double ms_cold;       /* DBT: first run, fresh ctx */
    double ms_warm;       /* DBT: cached blocks, execution only */
    double translation_ms;/* core-measured emission time (cold) */
    double reopt_ms;      /* tier-2 retranslation time (cold) */
    uint64_t checksum;
    int ok;               /* completed + checksum matches expected */
    int trap;             /* dbt_trap_kind for guest modes, -1 native */
    uint64_t trap_pc;
    uint32_t trap_insn;
    uint64_t blocks;          /* DBT stats (0 otherwise) */
    uint64_t dispatcher_entries;
    uint64_t chain_patches;
    uint64_t indirect_exits;
    uint64_t host_insns_emitted;
    uint64_t guest_insns_translated;
    uint64_t host_insns_live;
    uint64_t guest_insns_live;
    uint64_t mem_slow_exits;
    uint64_t mem_checks_emitted;
    uint64_t mem_proven_emitted;
    uint64_t smc_checks_emitted;
    uint64_t spill_loads_emitted;
    uint64_t spill_stores_emitted;
    uint64_t reopt_blocks;
    uint64_t code_cache_flushes;
    uint64_t invalidations;
    uint64_t pic_installs;
    uint64_t pic_demotions;
    uint64_t pic_misses;
    uint64_t idiom_blocks;
    uint64_t leaf_blocks;
} cbench_result;

enum { CBENCH_NATIVE = 0, CBENCH_DBT = 1, CBENCH_INTERP = 2 };

int cbench_count(void);
void cbench_info_at(int idx, cbench_info *out);

/* Probe JIT: MAP_JIT alloc + write + execute a `ret` stub, guarded by
 * a signal handler so failure reports instead of crashing (where the
 * kernel lets us). Returns 1 if JIT execution works. Fills msg with a
 * human-readable status either way. Result is cached. */
int cbench_jit_available(char *msg, int msglen);

/* Force a fresh JIT probe (e.g. after returning from StikDebug).
 * A previously claimed region stays claimed. */
int cbench_jit_reprobe(char *msg, int msglen);

/* Claim the DBT code-cache region while a debugger script services
 * brk traps (built-in helper or StikDebug): mmap MAP_JIT, ask the
 * script to prepare the region (brk #0xf00d, x16=1), verify execute,
 * detach (x16=0). Trap-guarded: unserviced brk reports, not crashes.
 * On success the region is the code cache for DBT runs and JIT is
 * marked available without relaunch. */
int cbench_jit_claim_region(char *msg, int msglen);

/* "real DBT core" or "STUB core (not linked)" — shown in-app so a
 * stub build can never masquerade as a speed proof. */
const char *cbench_core_status(void);

/* Run one benchmark in one mode. Must be called from a single serial
 * thread (pthread_jit_write_protect_np is per-thread). Returns 0 if
 * the run executed (check out->ok), -1 on setup failure. */
int cbench_run(int idx, int mode, cbench_result *out);

#endif
