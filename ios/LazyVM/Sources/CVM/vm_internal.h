/* Shared between vm_jit.c (region claim) and vm_runner.c (guest). */
#ifndef VM_INTERNAL_H
#define VM_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Claimed code-cache views; NULL/0 until vm_jit_claim_region succeeds.
 * rw == rx only on the MAP_JIT single-mapping route. */
uint8_t *vm_code_rx(void);
uint8_t *vm_code_rw(void);
size_t vm_code_size(void);
const char *vm_code_route_name(void);

/* dbt_config callbacks matching the claimed route. */
void vm_icache_flush(void *p, size_t n);
void vm_code_writable(bool writable);
uint64_t vm_now_ns(void *opaque);

#endif
