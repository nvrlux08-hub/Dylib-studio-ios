/* Host unit tests for shared system-mode semantics (src/dbt_sys.c):
 * walker, exception entry/ERET, sysreg dispatch, TLBI operand,
 * PSCI, FP trap classifier. Fake bus over a RAM array. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../../src/dbt_sys.h"

static int pass, fail;
#define CHECK(cond, name) do { \
    if (cond) { pass++; } else { fail++; \
        printf("FAIL %s (line %d)\n", name, __LINE__); } } while (0)

#define RAM_BASE 0x40000000ull
#define RAM_SIZE (16ull << 20)
static uint8_t ram[16 << 20];
static bool bus_read(void *op, uint64_t pa, unsigned size, uint64_t *out) {
    (void)op;
    if (pa < RAM_BASE || pa - RAM_BASE + size > RAM_SIZE) return false;
    memcpy(out, ram + (pa - RAM_BASE), size);
    return true;
}
static bool bus_write(void *op, uint64_t pa, unsigned size, uint64_t v) {
    (void)op;
    if (pa < RAM_BASE || pa - RAM_BASE + size > RAM_SIZE) return false;
    memcpy(ram + (pa - RAM_BASE), &v, size);
    return true;
}
static dbt_sys_callbacks cb = {
    .bus_read = bus_read, .bus_write = bus_write,
    .ram_base = RAM_BASE, .ram_size = RAM_SIZE,
};
static dbt_state st;
static void wr64(uint64_t pa, uint64_t v) { memcpy(ram + (pa - RAM_BASE), &v, 8); }
static uint64_t rd64(uint64_t pa) { uint64_t v; memcpy(&v, ram + (pa - RAM_BASE), 8); return v; }

/* Identity tables: L0@0x40001000 L1@0x40002000 L2@0x40003000,
 * 2MiB blocks attr0 normal / attr1 device. */
#define BLK(pa, attr, ap) ((pa) | ((uint64_t)(attr) << 2) | \
    ((uint64_t)(ap) << 6) | (1ull << 10) | (3ull << 8) | 1ull)
static void setup_mmu(void) {
    memset(ram, 0, sizeof ram);
    memset(&st, 0, sizeof st);
    dbt_sys_reset_state(&st, RAM_BASE, 0x47000000);
    wr64(0x40001000, 0x40002000 | 3);
    wr64(0x40002000, 0x40003000 | 3);            /* L1[0]: VA 0..1G */
    wr64(0x40002008, 0x40004000 | 3);            /* L1[1]: VA 1..2G */
    for (int i = 0; i < 512; i++) {
        wr64(0x40003000 + i * 8, BLK((uint64_t)i << 21, 1, 0));
        wr64(0x40004000 + i * 8, BLK(RAM_BASE + ((uint64_t)i << 21), 0, 0));
    }
    st.sys.mair_el1 = 0x04ff;
    st.sys.tcr_el1 = 16 | (1ull<<8) | (1ull<<10) | (3ull<<12) |
                     (16ull<<16) | (1ull<<24) | (1ull<<26) |
                     (3ull<<28) | (2ull<<30) | (2ull<<32);
    st.sys.ttbr0_el1 = 0x40001000;
    st.sys.sctlr_el1 |= 1;
}
static dbt_sys_walk_result walk(uint64_t va, int acc, unsigned el) {
    return dbt_sys_walk(&st, &cb, va, acc, el);
}
/* Run one SYS insn at el; return 1 if it took a synchronous
 * exception (sysreg trap EC 0x18 expected by callers), else 0.
 * Caller sets SCTLR bits / x0 first; EL is restored per call
 * because exception entry switches to EL1. */
static int sys_op_traps(unsigned el, uint32_t insn, uint64_t pc) {
    uint64_t before = st.sys.exc_count;
    st.sys.el = el; st.sys.spsel = el ? 1 : 0;
    dbt_sys_handle_insn(&st, &cb, NULL, insn, pc);
    if (st.sys.exc_count == before) {
        if (st.pc != pc + 4) return -1; /* allowed but pc wrong */
        return 0;
    }
    if ((st.sys.esr_el1 >> 26) != 0x18) return -2;
    if (st.sys.elr_el1 != pc) return -3;
    return 1;
}

int main(void) {
    /* reset state */
    memset(&st, 0, sizeof st);
    dbt_sys_reset_state(&st, 0x40000000, 0x47000000);
    CHECK(st.sys.el == 1 && st.sys.spsel == 1, "reset EL1h");
    CHECK(st.sys.daif == 0xF, "reset DAIF masked");
    CHECK(st.pc == 0x40000000 && st.x[0] == 0x47000000, "reset pc/x0");
    CHECK((st.sys.sctlr_el1 & 1) == 0, "reset MMU off");

    /* MMU-off walk: PA=VA, device outside RAM */
    dbt_sys_walk_result w = walk(0x40000123, DBT_SYS_ACC_READ, 1);
    CHECK(w.ok && w.pa == 0x40000123 && !(w.flags & DBT_SYS_PF_DEVICE),
          "mmu-off ram");
    w = walk(0x09000000, DBT_SYS_ACC_WRITE, 1);
    CHECK(w.ok && (w.flags & DBT_SYS_PF_DEVICE), "mmu-off device");

    setup_mmu();
    w = walk(0x40012345, DBT_SYS_ACC_WRITE, 1);
    CHECK(w.ok && w.pa == 0x40012345 &&
          (w.flags & DBT_SYS_PF_WRITABLE), "identity block write");
    w = walk(0x09000000, DBT_SYS_ACC_WRITE, 1);
    CHECK(w.ok && (w.flags & DBT_SYS_PF_DEVICE), "device block");
    w = walk(0x40012345, DBT_SYS_ACC_READ, 0);
    CHECK(!w.ok && w.dfsc == 0x0E, "el0 AP=00 permission L2");
    w = walk(0x1000000000ull, DBT_SYS_ACC_READ, 1);
    CHECK(!w.ok && (w.dfsc & 0x3C) == 0x04, "translation fault class");
    w = walk(0x0000800000000000ull, DBT_SYS_ACC_READ, 1);
    CHECK(!w.ok, "non-canonical VA faults");

    /* AP=01: EL0 RW; AP=11: EL0 RO */
    wr64(0x40004000, BLK(RAM_BASE, 0, 1));
    w = walk(0x40000100, DBT_SYS_ACC_READ, 0);
    CHECK(w.ok && (w.flags & DBT_SYS_PF_USER), "AP01 el0 read");
    w = walk(0x40000100, DBT_SYS_ACC_WRITE, 0);
    CHECK(w.ok, "AP01 el0 write ok");
    wr64(0x40004000, BLK(RAM_BASE, 0, 3));
    w = walk(0x40000100, DBT_SYS_ACC_WRITE, 0);
    CHECK(!w.ok && w.dfsc == 0x0E, "AP11 el0 write fault");
    w = walk(0x40000100, DBT_SYS_ACC_WRITE, 1);
    CHECK(!w.ok, "AP11 el1 write fault");
    /* PXN: EL1 exec fault, EL0 exec ok (UXN=0) */
    wr64(0x40004000, BLK(RAM_BASE, 0, 1) | (1ull << 53));
    w = walk(0x40000100, DBT_SYS_ACC_EXEC, 1);
    CHECK(!w.ok, "PXN el1 exec fault");
    w = walk(0x40000100, DBT_SYS_ACC_EXEC, 0);
    CHECK(w.ok, "PXN el0 exec ok");
    /* AF=0 without HA: access-flag fault */
    wr64(0x40004000, BLK(RAM_BASE, 0, 0) & ~(1ull << 10));
    w = walk(0x40000100, DBT_SYS_ACC_READ, 1);
    CHECK(!w.ok && w.dfsc == 0x0A, "AF fault L2");
    /* HA (TCR.HA=1): sets AF in descriptor */
    st.sys.tcr_el1 |= 1ull << 39;
    w = walk(0x40000100, DBT_SYS_ACC_READ, 1);
    CHECK(w.ok && (rd64(0x40004000) & (1ull << 10)), "HA sets AF");
    st.sys.tcr_el1 &= ~(1ull << 39);
    /* EPD0: TTBR0 walks disabled */
    setup_mmu();
    st.sys.tcr_el1 |= 1ull << 7;
    w = walk(0x40000100, DBT_SYS_ACC_READ, 1);
    CHECK(!w.ok, "EPD0 faults");
    /* ASID from TTBR0 */
    setup_mmu();
    st.sys.ttbr0_el1 |= 0x1234ull << 48;
    CHECK(dbt_sys_current_asid(&st) == 0x1234, "ASID TTBR0");
    CHECK(dbt_sys_tlb_class(&st) == (0x1234 << 1 | 1), "tlb class");
    CHECK(dbt_sys_block_class(&st, 0xffff800040000000ull) ==
          (0x10000 << 1 | 1), "block class global TTBR1");

    /* exception entry / ERET round trip (EL0 -> EL1 -> EL0) */
    setup_mmu();
    st.sys.vbar_el1 = 0xffff800080010800ull;
    st.sys.el = 0; st.sys.spsel = 0; st.sys.daif = 0;
    st.sp = 0x1000; st.sys.sp_el1 = 0x2000; st.nzcv = 0x60000000;
    dbt_sys_exception_entry(&st, DBT_SYS_EXC_SYNC, 0x15, 66, 0, 0x5000);
    CHECK(st.pc == 0xffff800080010800ull + 0x400, "EL0 sync vector");
    CHECK(st.sys.el == 1 && st.sys.spsel == 1 && st.sp == 0x2000,
          "entry EL1h + SP bank");
    CHECK(st.sys.elr_el1 == 0x5000 &&
          st.sys.esr_el1 == (0x15ull << 26 | 1ull << 25 | 66), "ELR/ESR");
    CHECK((st.sys.spsr_el1 & 0xF0000000ull) == 0x60000000, "SPSR NZCV");
    CHECK(dbt_sys_eret(&st), "eret ok");
    CHECK(st.pc == 0x5000 && st.sys.el == 0 && st.sp == 0x1000 &&
          st.sys.daif == 0, "eret restores EL0");
    /* EL1 SPx IRQ vector */
    st.sys.el = 1; st.sys.spsel = 1;
    dbt_sys_exception_entry(&st, DBT_SYS_EXC_IRQ, 0, 0, 0, 0x6000);
    CHECK(st.pc == 0xffff800080010800ull + 0x280, "EL1 SPx IRQ vector");

    /* sysreg dispatch: DAIF, TPIDRRO write EL1, ID regs, undef */
    setup_mmu();
    st.x[0] = 0xC0; /* DAIF I+F masked value in bits 9:6 form: 0xC0>>6=3 */
    dbt_trap_kind t = dbt_sys_handle_insn(&st, &cb, NULL,
                                          0xd51b4220, 0x4000); /* msr daif,x0 */
    CHECK(t == DBT_TRAP_NONE && st.sys.daif == 3, "msr DAIF");
    t = dbt_sys_handle_insn(&st, &cb, NULL, 0xd53b4221, 0x4004);
    CHECK(st.x[1] == 0xC0, "mrs DAIF");
    st.x[0] = 0xdead;
    dbt_sys_handle_insn(&st, &cb, NULL, 0xd51bd060, 0x4008);
    CHECK(st.sys.tpidrro_el0 == 0xdead, "msr TPIDRRO_EL0 from EL1");
    dbt_sys_handle_insn(&st, &cb, NULL, 0xd5380700, 0x400c);
    CHECK(((st.x[0] >> 28) & 0xF) == 0, "ID_MMFR0 TGran4 supported");
    CHECK(((st.x[0] >> 24) & 0xF) == 0xF, "ID_MMFR0 TGran64 unsupported");
    /* TGran16 encoding is inverted vs TGran4/64 (ARM ARM
     * ID_AA64MMFR0_EL1; qemu max=2, n1=1 supported, a72/a53=0
     * absent): 0 = 16K granule NOT supported. 0xF is reserved.
     * Stage-2 granule fields are 0 with EL2 absent. */
    CHECK(((st.x[0] >> 20) & 0xF) == 0,
          "ID_MMFR0 TGran16=0 means unsupported");
    CHECK(((st.x[0] >> 32) & 0xFFF) == 0,
          "ID_MMFR0 TGran*_2 zero (no EL2)");
    dbt_sys_handle_insn(&st, &cb, NULL, 0xd5380740, 0x400c);
    /* MMFR2: LSM[11:8]=1 (LSMAOE/nTLSMD), AT[35:32]=0 (no
     * FEAT_LSE2 unaligned-atomic advertisement), rest 0. */
    CHECK(((st.x[0] >> 8) & 0xF) == 1, "ID_MMFR2 LSM=1");
    CHECK(((st.x[0] >> 32) & 0xF) == 0, "ID_MMFR2 AT=0 no LSE2");
    CHECK(st.x[0] == (1ull << 8), "ID_MMFR2 only LSM set");
    uint64_t exc_before = st.sys.exc_count;
    dbt_sys_handle_insn(&st, &cb, NULL, 0xd51000a0, 0x4010); /* DBGBCR0 */
    CHECK(st.sys.exc_count == exc_before, "debug reg WI no undef");
    dbt_sys_handle_insn(&st, &cb, NULL, 0xd518ffff, 0x4014);
    CHECK(st.sys.last_undef_pc == 0x4014, "unknown sysreg undef recorded");


    /* EL0 cache maintenance: DC CVAC/CVAU/CVAP/CIVAC + IC IVAU
     * gated on SCTLR_EL1.UCI (bit 26); DC CVADP traps always
     * (DPB=1, not DPB2); DC ZVA gated on DZE (bit 14) only. */
    setup_mmu();
    st.sys.vbar_el1 = 0x40008000;
    st.x[0] = 0x40000100;
    wr64(0x40004000, BLK(RAM_BASE, 0, 1)); /* EL0 RW for ZVA */
    {
        static const struct { uint32_t insn; const char *name; }
        uci_set[] = {
            {0xd50b7a20, "dc cvac"}, {0xd50b7b20, "dc cvau"},
            {0xd50b7c20, "dc cvap"}, {0xd50b7e20, "dc civac"},
            {0xd50b7520, "ic ivau"},
        };
        char nm[64];
        for (size_t i = 0; i < sizeof uci_set / sizeof uci_set[0]; i++) {
            st.sys.sctlr_el1 |= 1ull << 26; /* UCI=1 */
            snprintf(nm, sizeof nm, "EL0 %s UCI=1 allowed",
                     uci_set[i].name);
            CHECK(sys_op_traps(0, uci_set[i].insn, 0x6000) == 0, nm);
            st.sys.sctlr_el1 &= ~(1ull << 26); /* UCI=0 */
            snprintf(nm, sizeof nm, "EL0 %s UCI=0 traps EC18",
                     uci_set[i].name);
            CHECK(sys_op_traps(0, uci_set[i].insn, 0x6004) == 1, nm);
            snprintf(nm, sizeof nm, "EL1 %s UCI=0 allowed",
                     uci_set[i].name);
            CHECK(sys_op_traps(1, uci_set[i].insn, 0x6008) == 0, nm);
        }
    }
    st.sys.sctlr_el1 |= 1ull << 26;
    CHECK(sys_op_traps(0, 0xd50b7d20, 0x6010) == 1,
          "EL0 dc cvadp traps even UCI=1 (no DPB2)");
    CHECK(sys_op_traps(1, 0xd50b7d20, 0x6014) == 0,
          "EL1 dc cvadp allowed");
    /* ZVA: DZE gates, UCI does not. */
    wr64(0x40000100, 0xAAAAAAAAAAAAAAAAull);
    st.sys.sctlr_el1 &= ~(1ull << 26);
    st.sys.sctlr_el1 |= 1ull << 14; /* DZE=1, UCI=0 */
    CHECK(sys_op_traps(0, 0xd50b7420, 0x6018) == 0 &&
          rd64(0x40000100) == 0, "EL0 dc zva DZE=1 UCI=0 zeroes");
    st.sys.sctlr_el1 &= ~(1ull << 14);
    st.sys.sctlr_el1 |= 1ull << 26; /* DZE=0, UCI=1 */
    CHECK(sys_op_traps(0, 0xd50b7420, 0x601c) == 1,
          "EL0 dc zva DZE=0 traps even UCI=1");

    /* Unaligned span handling at the sys layer (the access shape
     * unaligned LSE atomics take in the interpreter: align=size,
     * SCTLR.A decides; AT=0 means guests must not rely on it). */
    setup_mmu();
    st.sys.vbar_el1 = 0x40008000;
    {
        uint64_t v = 0x1122334455667788ull, back = 0;
        /* A=0: unaligned 8B crossing a 16B boundary, exact. */
        st.sys.sctlr_el1 &= ~(1ull << 1);
        CHECK(dbt_sys_mem_access(&st, &cb, 0x4000000c, 8, true,
                                 (uint8_t *)&v, 8, 0x7000, false),
              "unaligned 8B write A=0");
        CHECK(dbt_sys_mem_access(&st, &cb, 0x4000000c, 8, false,
                                 (uint8_t *)&back, 8, 0x7004, false) &&
              back == v, "unaligned 8B readback A=0");
        /* A=1: alignment fault DFSC 0x21, nothing written. */
        st.sys.sctlr_el1 |= 1ull << 1;
        wr64(0x40000008, 0xDEADBEEFDEADBEEFull);
        wr64(0x40000010, 0xDEADBEEFDEADBEEFull);
        CHECK(!dbt_sys_mem_access(&st, &cb, 0x4000000c, 8, true,
                                  (uint8_t *)&v, 8, 0x7008, false) &&
              (st.sys.esr_el1 & 0x3F) == 0x21 &&
              rd64(0x40000008) == 0xDEADBEEFDEADBEEFull &&
              rd64(0x40000010) == 0xDEADBEEFDEADBEEFull,
              "unaligned 8B A=1 alignment fault, no write");
        st.sys.sctlr_el1 &= ~(1ull << 1);
        /* Crossing into an unmapped page: first chunk lands,
         * second faults (translation L3) -- span is walked
         * whole, not just the first page. L3 table replaces the
         * first RAM 2MiB block; page 1 invalid. */
        wr64(0x40004000, 0x40005000 | 3);
        wr64(0x40005000, RAM_BASE | (1ull << 10) | (3ull << 8) | 3);
        wr64(0x40005008, 0);
        wr64(0x40000ff8, 0);
        CHECK(!dbt_sys_mem_access(&st, &cb, 0x40000ffc, 8, true,
                                  (uint8_t *)&v, 8, 0x700c, false) &&
              (st.sys.esr_el1 & 0x3F) == 0x07 &&
              (rd64(0x40000ff8) >> 32) == (uint32_t)v,
              "unaligned 8B page-cross fault, first chunk written");
    }

    /* PSCI */
    setup_mmu();
    st.x[0] = 0x84000000; /* VERSION */
    t = dbt_sys_handle_insn(&st, &cb, NULL, 0xd4000002, 0x5000); /* hvc #0 */
    CHECK(t == DBT_TRAP_NONE && st.x[0] == 0x10001, "PSCI VERSION 1.1");
    st.x[0] = 0x84000008; /* SYSTEM_OFF */
    t = dbt_sys_handle_insn(&st, &cb, NULL, 0xd4000002, 0x5004);
    CHECK(t == DBT_TRAP_SYS_OFF, "PSCI SYSTEM_OFF trap");
    st.x[0] = 0xC4000003; /* CPU_ON: single-core NOT_SUPPORTED */
    t = dbt_sys_handle_insn(&st, &cb, NULL, 0xd4000002, 0x5008);
    CHECK(t == DBT_TRAP_NONE && (int64_t)st.x[0] == -1, "PSCI CPU_ON stub");

    /* FP trap classifier */
    CHECK(dbt_sys_is_fp_insn(0x1e6f1000), "fp fmov classified");
    CHECK(dbt_sys_is_fp_insn(0xfd400000), "fp ldr d classified");
    CHECK(!dbt_sys_is_fp_insn(0x91000000), "add not fp");
    setup_mmu();
    st.sys.cpacr_el1 = 0;
    CHECK(dbt_sys_fp_trapped(&st), "FPEN=0 traps EL1");
    st.sys.cpacr_el1 = 3ull << 20;
    CHECK(!dbt_sys_fp_trapped(&st), "FPEN=3 no trap");
    st.sys.cpacr_el1 = 1ull << 20; st.sys.el = 0;
    CHECK(dbt_sys_fp_trapped(&st), "FPEN=1 traps EL0");

    /* SVC tracing: count/histogram clamp/ring/last, EL recorded */
    setup_mmu();
    st.sys.el = 0; st.sys.spsel = 0;
    st.x[8] = 64; st.x[0] = 1; /* write */
    t = dbt_sys_handle_insn(&st, &cb, NULL, 0xd4000001, 0x7000);
    CHECK(t == DBT_TRAP_NONE && st.sys.svc_count == 1 &&
          st.sys.svc_last_nr == 64 && st.sys.svc_last_pc == 0x7000 &&
          st.sys.svc_hist[64] == 1, "svc trace basic");
    CHECK(st.sys.svc_ring[0].nr == 64 && st.sys.svc_ring[0].pc == 0x7000 &&
          st.sys.svc_ring[0].x0 == 1 && st.sys.svc_ring[0].el == 0 &&
          st.sys.svc_ring_head == 1, "svc ring entry");
    st.sys.el = 0; st.x[8] = 9999; st.x[0] = 7; /* clamps to hist[511] */
    dbt_sys_handle_insn(&st, &cb, NULL, 0xd4000001, 0x7004);
    CHECK(st.sys.svc_count == 2 && st.sys.svc_hist[511] == 1 &&
          st.sys.svc_last_nr == 9999, "svc hist clamp >=511");
    for (int i = 0; i < 20; i++) { /* ring wraps, head = 22 & 15 */
        st.sys.el = 0; st.x[8] = 98; st.x[0] = (uint64_t)i;
        dbt_sys_handle_insn(&st, &cb, NULL, 0xd4000001, 0x7100 + 4 * i);
    }
    CHECK(st.sys.svc_count == 22 && st.sys.svc_hist[98] == 20 &&
          st.sys.svc_ring_head == (22 & 15) &&
          st.sys.svc_ring[(st.sys.svc_ring_head + 15) & 15].x0 == 19,
          "svc ring wrap");

    printf("test_dbt_sys: %d pass, %d fail\n", pass, fail);
    return fail != 0;
}
