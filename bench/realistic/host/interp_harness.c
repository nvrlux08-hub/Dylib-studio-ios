/* Interpreter checksum verification on the x86 dev host: the
 * reference interpreter is portable C, so guest blobs can be verified
 * against pinned checksums natively instead of emulating an
 * interpreter under qemu-aarch64 (orders of magnitude slower).
 * Same guest ABI setup as bench_run_guest's interpreter path.
 * Usage: interp_harness [bench_name] */
#include "realistic_common.h"
#include "dbt_interp.h"
#include "guest_blobs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
    const char *only = argc > 1 ? argv[1] : NULL;
    uint8_t *guest = aligned_alloc(4096, BENCH_GUEST_SIZE);
    if (!guest) { printf("alloc failed\n"); return 1; }
    int fail = 0;
    for (int i = 0; i < realistic_count; i++) {
        const bench_desc *b = &realistic_registry[i];
        if (only && strcmp(only, b->name)) continue;
        const guest_blob_desc *blob = NULL;
        for (int j = 0; j < guest_blob_count; j++)
            if (!strcmp(guest_blobs[j].name, b->name)) blob = &guest_blobs[j];
        if (!blob) { printf("%-10s no blob\n", b->name); fail = 1; continue; }
        memset(guest, 0, BENCH_GUEST_SIZE);
        memcpy(guest, blob->data, blob->len);
        interp_ctx ic;
        interp_init(&ic, guest, BENCH_GUEST_BASE, BENCH_GUEST_SIZE);
        ic.st.pc = BENCH_GUEST_BASE;
        ic.st.sp = BENCH_GUEST_BASE + BENCH_GUEST_SIZE - 16;
        ic.st.x[0] = BENCH_GUEST_BASE + BENCH_SCRATCH_OFF;
        ic.st.x[1] = BENCH_SCRATCH_SIZE;
        double t0 = now_ms();
        dbt_trap_kind trap = DBT_TRAP_BUDGET;
        for (int k = 0; k < 64 && trap == DBT_TRAP_BUDGET; k++)
            trap = interp_run(&ic, 1ull << 32);
        double dt = now_ms() - t0;
        const uint64_t *result =
            (const uint64_t *)(guest + BENCH_SCRATCH_OFF);
        int ok = trap == DBT_TRAP_SVC && result[1] == 0 &&
                 result[0] == b->expected;
        if (!ok) fail = 1;
        printf("%-10s interp checksum=%016llx %s trap=%d pc=0x%llx "
               "insns=%llu host_interp=%8.1f ms (sanity only)\n",
               b->name, (unsigned long long)result[0],
               ok ? "OK" : "MISMATCH", (int)trap,
               (unsigned long long)ic.st.pc,
               (unsigned long long)ic.insns_executed, dt);
        fflush(stdout);
    }
    free(guest);
    printf(fail ? "RESULT: FAIL\n" : "RESULT: PASS\n");
    return fail;
}
