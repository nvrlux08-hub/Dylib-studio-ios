/* m_virtio: virtio-mmio v2 + virtio-blk bare-metal test (Phase 5).
 * Probe, feature negotiation (VERSION_1 + FLUSH), one virtqueue,
 * descriptor chains: read superblock sector (ext2 magic), write +
 * read-back last sector, flush, get-id, out-of-range error status.
 * Completion via used ring + SPI48 IRQ through the GIC.
 * Run: sysrun --virtio-blk img (DeviceID=2) or qemu-system
 * -device virtio-blk-device. Image: ext2, >= 4 MiB. */
#include "common.h"
#include <stdbool.h>
#include <stddef.h>

#define VIRTIO 0x0A000000ULL
#define VR(off) (*(volatile uint32_t *)(VIRTIO + (off)))
#define DR(off) (*(volatile uint32_t *)(GICD + (off)))
#define CR(off) (*(volatile uint32_t *)(GICC + (off)))

static volatile int irq_count;
static volatile uint32_t irq_id;
void exc_handler(uint64_t vec, frame_t *f){ (void)f;
    if (vec != 5) { puts_("unexpected vec\nFAIL\n"); kexit(); }
    uint32_t iar = CR(0x0C);
    irq_id = iar & 0x3FF;
    irq_count++;
    VR(0x64) = VR(0x60); /* InterruptACK */
    CR(0x10) = iar;      /* EOIR */
}

/* Queue memory in BSS (identity PA == VA, MMU off). */
static uint8_t desc[16 * 16] __attribute__((aligned(16)));
static uint8_t avail[6 + 2 * 16] __attribute__((aligned(2)));
static uint8_t used[6 + 8 * 16] __attribute__((aligned(4)));
static uint8_t hdr[16] __attribute__((aligned(8)));
static uint8_t data[512] __attribute__((aligned(8)));
static uint8_t data2[512] __attribute__((aligned(8)));
static volatile uint8_t status_byte;
static uint16_t avail_idx, used_seen;

static void set_desc(int i, uint64_t addr, uint32_t len, uint16_t flags,
                     uint16_t next){
    uint64_t *d = (uint64_t *)(desc + i * 16);
    d[0] = addr;
    uint32_t *w = (uint32_t *)(desc + i * 16 + 8);
    w[0] = len;
    w[1] = flags | ((uint32_t)next << 16);
}
#define F_NEXT 1
#define F_WRITE 2

/* Submit one blk request: header + optional data + status chain. */
static int blk_req(uint32_t type, uint64_t sector, void *buf,
                   uint32_t len, bool write_data){
    uint32_t *h = (uint32_t *)hdr;
    h[0] = type; h[1] = 0;
    *(uint64_t *)(hdr + 8) = sector;
    status_byte = 0xFF;
    int n = 0;
    set_desc(n, (uint64_t)hdr, 16, F_NEXT, 1); n++;
    if (buf){
        set_desc(n, (uint64_t)buf, len,
                 F_NEXT | (write_data ? 0 : F_WRITE), 2);
        n++;
    }
    set_desc(n, (uint64_t)&status_byte, 1, F_WRITE, 0);
    uint16_t *av = (uint16_t *)avail;
    av[2 + (avail_idx % 16)] = 0; /* head descriptor 0 */
    __asm__ volatile("dsb ish" ::: "memory");
    avail_idx++;
    av[1] = avail_idx;
    __asm__ volatile("dsb ish" ::: "memory");
    int irq_before = irq_count;
    VR(0x50) = 0; /* QueueNotify */
    /* Wait for used ring (IRQ should also fire). */
    uint64_t deadline = mrs_cntvct() + mrs_cntfrq() * 2;
    uint16_t *us = (uint16_t *)used;
    while (us[1] == used_seen){
        if (mrs_cntvct() > deadline){ puts_("virtio: timeout\n"); return -1; }
    }
    used_seen = us[1];
    while (irq_count == irq_before && mrs_cntvct() <= deadline)
        __asm__ volatile("wfi");
    uint32_t *elem = (uint32_t *)(used + 4 + 8 * ((used_seen - 1) % 16));
    uint32_t used_len = elem[1];
    puts_("virtio: req type="); putdec(type);
    puts_(" status="); putdec(status_byte);
    puts_(" used_len="); putdec(used_len);
    puts_(" irq_delta="); putdec((uint64_t)(irq_count - irq_before));
    puts_("\n");
    return status_byte;
}

void kmain(void){
    uart_init();
    puts_("m_virtio start\n");
    puts_("magic="); puthex(VR(0x00));
    puts_(" version="); putdec(VR(0x04));
    puts_(" deviceid="); putdec(VR(0x08));
    puts_(" vendor="); puthex(VR(0x0C)); puts_("\n");
    if (VR(0x00) != 0x74726976 || VR(0x04) != 2 || VR(0x08) != 2){
        puts_("FAIL probe\n"); return;
    }
    /* GIC: SPI48 enable, priority, target cpu0; CPU interface on. */
    DR(0x000) = 1;
    DR(0x104) = 1u << 16;              /* ISENABLER1 bit16=SPI48 */
    *(volatile uint8_t *)(GICD + 0x400 + 48) = 0x80;
    *(volatile uint8_t *)(GICD + 0x800 + 48) = 0x01;
    CR(0x04) = 0xFF;                       /* PMR */
    CR(0x00) = 1;                          /* GICC enable */
    __asm__ volatile("msr daifclr,#2");

    VR(0x70) = 0;                          /* Status reset */
    VR(0x70) = 1;                          /* ACKNOWLEDGE */
    VR(0x70) = 1 | 2;                      /* + DRIVER */
    VR(0x14) = 0;                          /* DeviceFeaturesSel=0 */
    uint32_t feat0 = VR(0x10);
    VR(0x14) = 1;
    uint32_t feat1 = VR(0x10);
    puts_("features0="); puthex(feat0);
    puts_(" features1="); puthex(feat1); puts_("\n");
    if (!(feat0 & (1u << 9)) || !(feat1 & 1u)){ /* FLUSH + VERSION_1 */
        puts_("FAIL features\n"); return;
    }
    VR(0x24) = 0;                          /* DriverFeaturesSel=0 */
    VR(0x20) = (1u << 9);                  /* accept FLUSH */
    VR(0x24) = 1;
    VR(0x20) = 1;                          /* accept VERSION_1 */
    VR(0x70) = 1 | 2 | 8;                  /* + FEATURES_OK */
    if (!(VR(0x70) & 8)){ puts_("FAIL features_ok\n"); return; }

    uint64_t cap = VR(0x100) | ((uint64_t)VR(0x104) << 32);
    puts_("capacity_sectors="); putdec(cap); puts_("\n");
    if (cap < 8192){ puts_("FAIL capacity\n"); return; }

    VR(0x30) = 0;                          /* QueueSel=0 */
    uint32_t qmax = VR(0x34);
    puts_("queue_num_max="); putdec(qmax); puts_("\n");
    if (qmax < 16){ puts_("FAIL qmax\n"); return; }
    VR(0x38) = 16;                         /* QueueNum */
    VR(0x80) = (uint32_t)(uint64_t)desc;   /* QueueDescLow */
    VR(0x84) = (uint32_t)((uint64_t)desc >> 32);
    VR(0x90) = (uint32_t)(uint64_t)avail;
    VR(0x94) = (uint32_t)((uint64_t)avail >> 32);
    VR(0xA0) = (uint32_t)(uint64_t)used;
    VR(0xA4) = (uint32_t)((uint64_t)used >> 32);
    VR(0x44) = 1;                          /* QueueReady */
    VR(0x70) = 1 | 2 | 8 | 4;              /* + DRIVER_OK */
    puts_("driver_ok status="); putdec(VR(0x70)); puts_("\n");

    /* Read sector 2: ext2 superblock magic 0xEF53 at +56. */
    for (int i = 0; i < 512; i++) data[i] = 0;
    if (blk_req(0, 2, data, 512, false) != 0){ puts_("FAIL read sb\n"); return; }
    uint16_t magic = data[56] | (data[57] << 8);
    puts_("ext2_magic="); puthex(magic); puts_("\n");
    if (magic != 0xEF53){ puts_("FAIL ext2 magic\n"); return; }

    /* Write pattern to last sector, flush, read back, compare. */
    for (int i = 0; i < 512; i++) data[i] = (uint8_t)(i * 7 + 3);
    if (blk_req(1, cap - 1, data, 512, true) != 0){ puts_("FAIL write\n"); return; }
    if (blk_req(4, 0, NULL, 0, false) != 0){ puts_("FAIL flush\n"); return; }
    for (int i = 0; i < 512; i++) data2[i] = 0;
    if (blk_req(0, cap - 1, data2, 512, false) != 0){ puts_("FAIL readback\n"); return; }
    for (int i = 0; i < 512; i++)
        if (data2[i] != (uint8_t)(i * 7 + 3)){ puts_("FAIL pattern\n"); return; }
    puts_("pattern_ok\n");

    /* GET_ID */
    for (int i = 0; i < 64; i++) data2[i] = 0;
    if (blk_req(8, 0, data2, 64, false) != 0){ puts_("FAIL get_id\n"); return; }
    puts_("get_id="); puts_((const char *)data2); puts_("\n");

    /* Out-of-range read must return IOERR status=1, not hang. */
    int st = blk_req(0, cap + 100, data2, 512, false);
    if (st != 1){ puts_("FAIL oob status\n"); return; }
    puts_("oob_ioerr_ok\n");

    puts_("irq_count="); putdec((uint64_t)irq_count);
    puts_(" last_irq_id="); putdec(irq_id); puts_("\n");
    if (irq_count < 5 || irq_id != 48){ puts_("FAIL irq\n"); return; }
    puts_("m_virtio PASS\n");
}
