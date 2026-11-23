/* virtio_check.c - M2 virtio-mmio + virtio-blk polling gate.
 *
 * The test builds a split virtqueue in the SoC's RAM, programs the
 * transport through the same MMIO path the CPU uses, and checks a read
 * and a write request.  It is deliberately a host-side driver: the
 * point is the device model, not a Linux driver yet.
 */

#include "lit.h"
#include "lit_mmio.h"
#include "lit_soc.h"

#include <stdio.h>
#include <string.h>

#define DESC   0x8000u
#define AVAIL  0x8200u
#define USED   0x8300u
#define HDR    0x9000u
#define DATA   0x9100u
#define ST     0x9400u

static LitSoc soc;
static uint8_t host_disk[512u * 16u];
static int checks;
static int failures;

static void ck(int cond, const char *what) {
    ++checks;
    if (!cond) {
        ++failures;
        printf("FAIL: %s\n", what);
    }
}

static void wr32(uint64_t addr, uint32_t value) {
    ck(m_mem_write(&soc.cpu, addr, 4, value) == 1, "MMIO 32-bit write");
}

static void wr64(uint64_t addr, uint64_t value) {
    wr32(addr, (uint32_t)value);
    wr32(addr + 4, (uint32_t)(value >> 32));
}

static uint32_t rd32(uint64_t addr) {
    uint64_t v = 0;

    ck(m_mem_read(&soc.cpu, addr, 4, &v) == 1, "MMIO 32-bit read");
    return (uint32_t)v;
}

static void ram32(uint64_t addr, uint32_t value) {
    ck(m_mem_write(&soc.cpu, addr, 4, value) == 1, "RAM 32-bit write");
}

static void ram16(uint64_t addr, uint16_t value) {
    ck(m_mem_write(&soc.cpu, addr, 2, value) == 1, "RAM 16-bit write");
}

static void ram64(uint64_t addr, uint64_t value) {
    ck(m_mem_write(&soc.cpu, addr, 8, value) == 1, "RAM 64-bit write");
}

static void setup_queue(void) {
    uint8_t *ram = lit_soc_ram(&soc);

    /* Descriptor 0: request header.  Descriptor 1: data.  Descriptor 2:
     * status byte.  The chain is 0 -> 1 -> 2. */
    ram64(DESC + 0, HDR);
    ram32(DESC + 8, 16);
    ram16(DESC + 12, 1);                 /* NEXT */
    ram16(DESC + 14, 1);

    ram64(DESC + 16, DATA);
    ram32(DESC + 24, 512);
    ram16(DESC + 28, 1);                 /* NEXT */
    ram16(DESC + 30, 2);

    ram64(DESC + 32, ST);
    ram32(DESC + 40, 1);
    ram16(DESC + 44, 0);
    ram16(DESC + 46, 0);

    ram16(AVAIL + 0, 0);                 /* flags */
    ram16(AVAIL + 2, 0);                 /* idx */
    ram16(USED + 0, 0);                  /* flags */
    ram16(USED + 2, 0);                  /* idx */

    /* Driver features: VERSION_1 is in the high word. */
    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DRV_FEAT_SEL, 0);
    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DRV_FEAT, 0);
    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DRV_FEAT_SEL, 1);
    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DRV_FEAT, 1);

    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_QUEUE_SEL, 0);
    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_QUEUE_NUM, 8);
    wr64(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DESC_LO, DESC);
    wr64(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DRIVER_LO, AVAIL);
    wr64(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DEVICE_LO, USED);
    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_QUEUE_READY, 1);
    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_STATUS, 0xFu);

    memset(ram + HDR, 0, 16);
    memset(ram + DATA, 0, 512);
    ram[ST] = 0xFF;
}

static void test_identity(void) {
    lit_soc_init(&soc);
    ck(rd32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_MAGIC) == 0x74726976u,
       "virtio magic");
    ck(rd32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_VERSION) == 2u,
       "virtio version 2");
    ck(rd32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DEVICE_ID) == 2u,
       "virtio-blk device id");
    ck(rd32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_QUEUE_NUM_MAX) == 8u,
       "queue num max");

    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DEV_FEAT_SEL, 0);
    ck((rd32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DEV_FEAT) & 0x46u) == 0x46u,
       "low feature bits");
    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DEV_FEAT_SEL, 1);
    ck(rd32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_DEV_FEAT) == 1u,
       "VERSION_1 feature bit");

    ck(rd32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_CONFIG) == 8u,
       "capacity in sectors");
    ck(rd32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_CONFIG + 12u) == 1u,
       "seg_max");
    ck(rd32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_CONFIG + 16u) == 0u,
       "geometry is zero");
    ck(rd32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_CONFIG + 20u) == 512u,
       "blk_size");
    ck(rd32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_CONFIG + 34u) == 4u,
       "num_queues");
}

static void test_read(void) {
    uint8_t *ram = lit_soc_ram(&soc);

    lit_soc_init(&soc);
    for (uint32_t i = 0; i < LIT_SOC_VIRTIO_DISK_SIZE; ++i)
        soc.vio_disk[i] = (uint8_t)(i * 7u + 3u);
    setup_queue();

    ram32(HDR + 0, 0);                   /* VIRTIO_BLK_T_IN */
    ram32(HDR + 4, 0);
    ram64(HDR + 8, 0);                   /* sector 0 */
    ram16(AVAIL + 2, 1);
    ram16(AVAIL + 4, 0);                 /* head descriptor 0 */

    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_QUEUE_NOTIFY, 0);

    ck(ram[ST] == 0, "read status ok");
    ck(memcmp(ram + DATA, soc.vio_disk, 512) == 0, "read data matches disk");
    ck(*(uint16_t *)(void *)(ram + USED + 2) == 1, "read used idx");
    ck(*(uint32_t *)(void *)(ram + USED + 4) == 0, "read used id");
    ck((soc.vio_int_status & 1u) != 0, "read sets used interrupt");
    ck((soc.gic_pending[0] & (1u << LIT_SOC_GIC_IRQ_VIRTIO)) != 0,
       "virtio IRQ pending in GIC");
}

static void test_write(void) {
    uint8_t *ram = lit_soc_ram(&soc);

    lit_soc_init(&soc);
    setup_queue();
    memset(ram + DATA, 0xA5, 512);
    ram32(HDR + 0, 1);                   /* VIRTIO_BLK_T_OUT */
    ram32(HDR + 4, 0);
    ram64(HDR + 8, 1);                   /* sector 1 */
    ram16(AVAIL + 2, 1);
    ram16(AVAIL + 4, 0);

    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_QUEUE_NOTIFY, 0);

    ck(ram[ST] == 0, "write status ok");
    for (int i = 0; i < 512; ++i) {
        if (soc.vio_disk[512 + i] != 0xA5) {
            ck(0, "write data reaches disk");
            return;
        }
    }
    ck(1, "write data reaches disk");
    ck(*(uint16_t *)(void *)(ram + USED + 2) == 1, "write used idx");
}

static void test_bad_request_and_ack(void) {
    uint8_t *ram = lit_soc_ram(&soc);

    lit_soc_init(&soc);
    setup_queue();
    ram32(HDR + 0, 99);                  /* unsupported */
    ram16(AVAIL + 2, 1);
    ram16(AVAIL + 4, 0);
    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_QUEUE_NOTIFY, 0);
    ck(ram[ST] == 2, "unsupported request status");

    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_INT_ACK, 1);
    ck(soc.vio_int_status == 0, "interrupt acknowledged");
    ck((soc.gic_pending[0] & (1u << LIT_SOC_GIC_IRQ_VIRTIO)) == 0,
       "virtio IRQ deasserted");
}

static void test_host_disk(void) {
    uint8_t *ram = lit_soc_ram(&soc);
    uint64_t cap = 0;

    lit_soc_init(&soc);
    for (uint32_t i = 0; i < sizeof host_disk; ++i)
        host_disk[i] = (uint8_t)(i * 11u + 5u);

    ck(lit_soc_attach_disk(&soc, host_disk, sizeof host_disk) == 1,
       "attach host disk");
    ck(lit_soc_attach_disk(&soc, host_disk, 511) == 0,
       "reject undersized disk");
    ck(lit_soc_attach_disk(&soc, host_disk, 513) == 0,
       "reject unaligned disk");
    ck(m_mem_read(&soc.cpu, LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_CONFIG,
                  8, &cap) == 1, "read config capacity");
    ck(cap == 16u, "host disk capacity follows image");
    setup_queue();

    ram32(HDR + 0, 0);
    ram64(HDR + 8, 3);
    ram16(AVAIL + 2, 1);
    ram16(AVAIL + 4, 0);
    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_QUEUE_NOTIFY, 0);
    ck(ram[ST] == 0, "host read status ok");
    ck(memcmp(ram + DATA, host_disk + 3u * 512u, 512) == 0,
       "host read returns image data");

    memset(ram + DATA, 0x5A, 512);
    ram32(HDR + 0, 1);
    ram64(HDR + 8, 4);
    ram16(AVAIL + 2, 2);
    ram16(AVAIL + 6, 0);
    wr32(LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_QUEUE_NOTIFY, 0);
    ck(ram[ST] == 0, "host write status ok");
    ck(memcmp(host_disk + 4u * 512u, ram + DATA, 512) == 0,
       "host write reaches image");

    lit_soc_detach_disk(&soc);
    ck(m_mem_read(&soc.cpu, LIT_SOC_VIRTIO_BASE + LIT_SOC_VIRTIO_CONFIG,
                  8, &cap) == 1, "read config after detach");
    ck(cap == LIT_SOC_VIRTIO_DISK_SIZE / 512u,
       "detach restores inline capacity");
}

int main(void) {
    printf("virtio_check: M2 virtio-mmio/virtio-blk polling acceptance\n");

    test_identity();
    test_read();
    test_write();
    test_bad_request_and_ack();
    test_host_disk();

    printf("%d checks, %d failures\n", checks, failures);
    printf("M2 status: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
