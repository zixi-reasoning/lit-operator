/*
 * virtio_mq_check — multi-queue, indirect descriptors, feature negotiation.
 *
 * QEMU supplies the product VirtIO stack; this gate keeps the native
 * virtio-mmio model honest for the LIT runner as well.
 */

#include "lit.h"
#include "lit_mmio.h"
#include "lit_soc.h"

#include <stdio.h>
#include <string.h>

#define Q0_DESC  0x7000u
#define Q0_AVAIL 0x7200u
#define Q0_USED  0x7300u
#define Q1_DESC  0x8000u
#define Q1_AVAIL 0x8200u
#define Q1_USED  0x8300u
#define IND      0x8600u
#define HDR      0x9000u
#define DATA     0x9100u
#define ST       0x9400u

static LitSoc soc;
static int checks;
static int failures;

static void ck(int cond, const char *what) {
    ++checks;
    if (!cond) {
        ++failures;
        printf("FAIL: %s\n", what);
    }
}

static void wr32(uint64_t off, uint32_t v) {
    ck(m_mem_write(&soc.cpu, LIT_SOC_VIRTIO_BASE + off, 4, v) == 1,
       "virtio write");
}

static uint32_t rd32(uint64_t off) {
    uint64_t v = 0;

    ck(m_mem_read(&soc.cpu, LIT_SOC_VIRTIO_BASE + off, 4, &v) == 1,
       "virtio read");
    return (uint32_t)v;
}

static void ram16(uint64_t a, uint16_t v) {
    ck(m_mem_write(&soc.cpu, a, 2, v) == 1, "ram16");
}

static void ram32(uint64_t a, uint32_t v) {
    ck(m_mem_write(&soc.cpu, a, 4, v) == 1, "ram32");
}

static void ram64(uint64_t a, uint64_t v) {
    ck(m_mem_write(&soc.cpu, a, 8, v) == 1, "ram64");
}

static void desc(uint64_t base, int i, uint64_t addr, uint32_t len,
                 uint16_t flags, uint16_t next) {
    ram64(base + (uint64_t)i * 16u, addr);
    ram32(base + (uint64_t)i * 16u + 8u, len);
    ram16(base + (uint64_t)i * 16u + 12u, flags);
    ram16(base + (uint64_t)i * 16u + 14u, next);
}

static void queue(unsigned qi, uint64_t d, uint64_t a, uint64_t u) {
    wr32(LIT_SOC_VIRTIO_QUEUE_SEL, qi);
    wr32(LIT_SOC_VIRTIO_QUEUE_NUM, 8);
    wr32(LIT_SOC_VIRTIO_DESC_LO, (uint32_t)d);
    wr32(LIT_SOC_VIRTIO_DESC_HI, (uint32_t)(d >> 32));
    wr32(LIT_SOC_VIRTIO_DRIVER_LO, (uint32_t)a);
    wr32(LIT_SOC_VIRTIO_DRIVER_HI, (uint32_t)(a >> 32));
    wr32(LIT_SOC_VIRTIO_DEVICE_LO, (uint32_t)u);
    wr32(LIT_SOC_VIRTIO_DEVICE_HI, (uint32_t)(u >> 32));
    wr32(LIT_SOC_VIRTIO_QUEUE_READY, 1);
}

int main(void) {
    uint8_t *ram;
    uint8_t host_disk[4096];

    printf("virtio_mq_check: features + queues + indirect\n");
    lit_soc_init(&soc);
    ram = lit_soc_ram(&soc);
    for (uint32_t i = 0; i < sizeof host_disk; ++i)
        host_disk[i] = (uint8_t)(i * 13u + 7u);
    ck(lit_soc_attach_disk(&soc, host_disk, sizeof host_disk) == 1,
       "host disk");

    /* Invalid driver feature: FEATURES_OK must be refused. */
    wr32(LIT_SOC_VIRTIO_DRV_FEAT_SEL, 0);
    wr32(LIT_SOC_VIRTIO_DRV_FEAT, 0);
    wr32(LIT_SOC_VIRTIO_DRV_FEAT_SEL, 1);
    wr32(LIT_SOC_VIRTIO_DRV_FEAT, 0x80000000u);
    wr32(LIT_SOC_VIRTIO_STATUS, 0x8);
    ck((rd32(LIT_SOC_VIRTIO_STATUS) & 0x8u) == 0,
       "invalid features refused");

    /* Valid: VERSION_1 + INDIRECT_DESC. */
    wr32(LIT_SOC_VIRTIO_STATUS, 0);
    wr32(LIT_SOC_VIRTIO_DRV_FEAT_SEL, 0);
    wr32(LIT_SOC_VIRTIO_DRV_FEAT, (uint32_t)LIT_SOC_VIRTIO_F_INDIRECT_DESC);
    wr32(LIT_SOC_VIRTIO_DRV_FEAT_SEL, 1);
    wr32(LIT_SOC_VIRTIO_DRV_FEAT, 1);
    wr32(LIT_SOC_VIRTIO_STATUS, 0xF);
    ck((rd32(LIT_SOC_VIRTIO_STATUS) & 0x8u) != 0, "features accepted");

    /* Queue 1 uses an indirect table. */
    desc(Q1_DESC, 0, IND, 3u * 16u, 0x4, 0);
    desc(IND, 0, HDR, 16, 0x1, 1);
    desc(IND, 1, DATA, 512, 0x1, 2);
    desc(IND, 2, ST, 1, 0, 0);
    ram16(Q1_AVAIL + 0, 0);
    ram16(Q1_AVAIL + 2, 0);
    ram16(Q1_USED + 0, 0);
    ram16(Q1_USED + 2, 0);
    queue(1, Q1_DESC, Q1_AVAIL, Q1_USED);
    ram32(HDR + 0, 0);                   /* read */
    ram64(HDR + 8, 2);                   /* sector 2 */
    ram16(Q1_AVAIL + 2, 1);
    ram16(Q1_AVAIL + 4, 0);
    wr32(LIT_SOC_VIRTIO_QUEUE_NOTIFY, 1);
    ck(ram[ST] == 0, "indirect read status");
    ck(memcmp(ram + DATA, host_disk + 2u * 512u, 512) == 0,
       "indirect read data");
    ck(*(uint16_t *)(void *)(ram + Q1_USED + 2) == 1, "queue 1 used idx");
    ck(*(uint32_t *)(void *)(ram + Q1_USED + 4) == 0, "queue 1 used id");

    /* Queue 0 remains independent. */
    desc(Q0_DESC, 0, HDR, 16, 0x1, 1);
    desc(Q0_DESC, 1, DATA, 512, 0x1, 2);
    desc(Q0_DESC, 2, ST, 1, 0, 0);
    ram16(Q0_AVAIL + 0, 0);
    ram16(Q0_AVAIL + 2, 0);
    ram16(Q0_USED + 0, 0);
    ram16(Q0_USED + 2, 0);
    queue(0, Q0_DESC, Q0_AVAIL, Q0_USED);
    ram32(HDR + 0, 0);
    ram64(HDR + 8, 3);
    ram16(Q0_AVAIL + 2, 1);
    ram16(Q0_AVAIL + 4, 0);
    wr32(LIT_SOC_VIRTIO_QUEUE_NOTIFY, 0);
    ck(ram[ST] == 0, "queue 0 status");
    ck(memcmp(ram + DATA, host_disk + 3u * 512u, 512) == 0,
       "queue 0 data");
    ck(*(uint16_t *)(void *)(ram + Q0_USED + 2) == 1, "queue 0 used idx");
    ck(*(uint16_t *)(void *)(ram + Q1_USED + 2) == 1,
       "queue 1 unchanged");

    printf("%d checks, %d failures\n", checks, failures);
    printf("VirtIO MQ status: %s\n",
           failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
