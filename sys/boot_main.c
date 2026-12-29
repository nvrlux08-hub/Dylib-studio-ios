/* boot_main: load Image+DTB+initrd into the machine model and print
 * the boot plan + reset state. This is the loader half of a Linux
 * boot; executing the kernel needs LazyDBT system mode in src/
 * (SYS_DESIGN.md section 7), which does not exist yet — this program
 * deliberately does not pretend otherwise. Proof that the same
 * DTB/Image/initrd boot is logs/qemu-dtb-boot.log (qemu-system).
 *
 * Usage: boot_main [Image] [virt.dtb] [initramfs]
 * Defaults: artifacts/Image virt.dtb artifacts/initramfs-virt
 * PL011 TX is wired to stdout; --uart-smoke writes one line through
 * the guest PL011 data register to prove the TX path end to end. */
#include "boot_harness.h"
#include <string.h>

int main(int argc, char **argv) {
    const char *kernel = "artifacts/Image";
    const char *dtb = "virt.dtb";
    const char *initrd = "artifacts/initramfs-virt";
    bool smoke = false;
    int pos = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--uart-smoke") == 0) smoke = true;
        else if (pos == 0) kernel = argv[i], pos++;
        else if (pos == 1) dtb = argv[i], pos++;
        else if (pos == 2) initrd = argv[i], pos++;
        else { fprintf(stderr, "usage: boot_main [--uart-smoke] "
                               "[Image] [dtb] [initrd]\n"); return 2; }
    }
    boot_harness_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.uart_out = stdout; /* PL011 TX -> stdout */
    boot_harness *h = boot_harness_create(&cfg);
    if (!h) { fprintf(stderr, "harness create failed\n"); return 1; }
    char err[256];
    if (!boot_harness_load_files(h, kernel, dtb, initrd, err, sizeof err)) {
        fprintf(stderr, "load failed: %s\n", err);
        boot_harness_destroy(h);
        return 1;
    }
    const boot_plan *p = boot_harness_plan(h);
    boot_cpu_reset r;
    boot_harness_reset_state(h, &r);
    printf("loaded: kernel 0x%llx..0x%llx  dtb 0x%llx..0x%llx  "
           "initrd 0x%llx..0x%llx  RAM 0x%llx+%lluMiB\n",
           (unsigned long long)p->kernel_addr,
           (unsigned long long)p->kernel_end,
           (unsigned long long)p->dtb_addr,
           (unsigned long long)p->dtb_end,
           (unsigned long long)p->initrd_addr,
           (unsigned long long)p->initrd_end,
           (unsigned long long)p->ram_base,
           (unsigned long long)(p->ram_size >> 20));
    printf("reset: EL%u%c DAIF=%x MMU=%s PC=0x%llx x0=0x%llx x1=x2=x3=0\n",
           r.el, r.sp_sel ? 'h' : 't', r.daif, r.mmu_on ? "on" : "off",
           (unsigned long long)r.pc, (unsigned long long)r.x[0]);
    if (smoke) {
        boot_core_callbacks cb;
        boot_harness_core_callbacks(h, &cb);
        const char *msg = "boot_harness: PL011 TX path OK\n";
        for (const char *s = msg; *s; s++)
            cb.bus_write(cb.opaque, SYS_UART_BASE, 4, (uint8_t)*s);
        fflush(stdout);
    }
    printf("next: hand callbacks+reset to DBT system mode when src/ "
           "implements SYS_DESIGN.md section 7; no guest code run here.\n");
    boot_harness_destroy(h);
    return 0;
}
