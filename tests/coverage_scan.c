/* Coverage scan helper: classify instruction words with the real
 * decoder. Reads hex words (one per line) on stdin, prints
 * "<word> <kind>" per line. kind 0 = K_UNIMPL (precise trap),
 * 1 = K_SYSTEM. Used by coverage_scan.py to audit real guest
 * binaries for encodings LazyDBT would trap on. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "../src/dbt_internal.h"

int main(void) {
    char line[64];
    while (fgets(line, sizeof line, stdin)) {
        uint32_t w = (uint32_t)strtoul(line, NULL, 16);
        dbt_decoded d;
        dbt_decode(w, 0x10000, &d);
        printf("%08x %d\n", w, (int)d.kind);
    }
    return 0;
}
