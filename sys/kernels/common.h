/* Shared bare-metal kernel support. Memory map = sys/machine.h =
 * QEMU -machine virt,gic-version=2. Linked at 0x40000000 (RAM base). */
#ifndef KCOMMON_H
#define KCOMMON_H
#include <stdint.h>
#define UART0 0x09000000ULL
#define GICD  0x08000000ULL
#define GICC  0x08010000ULL
static inline uint32_t rd32(uint64_t a){ return *(volatile uint32_t*)a; }
static inline void wr32(uint64_t a,uint32_t v){ *(volatile uint32_t*)a=v; }
void uart_init(void);
void putc_(char c);
void puts_(const char *s);
void puthex(uint64_t v);          /* 0x + 16 digits */
void putdec(uint64_t v);
void kexit(void) __attribute__((noreturn)); /* semihosting exit / HLT trap */
static inline uint64_t mrs_currentel(void){ uint64_t v; __asm__ volatile("mrs %0,CurrentEL":"=r"(v)); return (v>>2)&3; }
static inline uint64_t mrs_cntfrq(void){ uint64_t v; __asm__ volatile("mrs %0,CNTFRQ_EL0":"=r"(v)); return v; }
static inline uint64_t mrs_cntvct(void){ uint64_t v; __asm__ volatile("mrs %0,CNTVCT_EL0":"=r"(v)); return v; }
/* Saved frame built by vectors in boot.S; handler may edit elr/x0. */
typedef struct { uint64_t x[31]; uint64_t elr, spsr; } frame_t;
/* vector index: 0-3 currEL SP0, 4-7 currEL SPx, 8-11 lowerEL A64,
 * 12-15 lowerEL A32; within group +0 sync +1 IRQ +2 FIQ +3 SError */
void exc_handler(uint64_t vec, frame_t *f);
void kmain(void);
void kmain_secondary(uint64_t ctx); /* weak default: park in WFI */
#endif
