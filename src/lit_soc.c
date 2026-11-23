/* lit_soc.c - the bare-metal SoC wrapper around a vCPU robot group.
 *
 * The CPU is src/lit.c; one M is one vCPU (128 lanes sharing one PC).
 * This M0b board carries LIT_SOC_VCPUS (128) vCPUs and 16,384 lanes.
 * This file adds what sits outside them on a real board: flat RAM, an
 * MMIO bus, a UART, a cycle timer, vCPU start/stop registers, a poweroff
 * port, GIC/virtio devices, and a read-only identity block.  RAM is a 1 MiB inline fallback by default; a host may
 * bind its own larger buffer with lit_soc_attach_ram(), and every
 * size-dependent path (boot stacks, loads, ELF limits, syscon) follows
 * that binding.  Nothing here allocates memory or performs host I/O:
 * the host loads an image, calls lit_soc_run(), and drains the UART ring
 * itself.
 *
 * The LIT graph is part of the CPU, so there is no graph device.
 * Boot installs the identity map (src=i, gain=1, weight=1); x0..x3 stay
 * reserved and the graph transition runs on every machine cycle. */

#include "lit_soc.h"

#include <string.h>

M *lit_soc_cpu(LitSoc *soc, int vcpu) {
    if (soc == 0 || vcpu < 0 || vcpu >= (int)LIT_SOC_VCPUS)
        return 0;
    return vcpu == 0 ? &soc->cpu : &soc->vcpu_extra[vcpu - 1];
}

const M *lit_soc_cpu_const(const LitSoc *soc, int vcpu) {
    if (soc == 0 || vcpu < 0 || vcpu >= (int)LIT_SOC_VCPUS)
        return 0;
    return vcpu == 0 ? &soc->cpu : &soc->vcpu_extra[vcpu - 1];
}

static uint32_t soc_stack_vcpus(uint64_t size);

#define TX_MASK (LIT_SOC_UART_TX_CAP - 1u)
#define RX_MASK (LIT_SOC_UART_RX_CAP - 1u)
#define UART_WINDOW  ((uint64_t)LIT_SOC_DEVICE_WINDOW)
#define TIMER_WINDOW ((uint64_t)LIT_SOC_DEVICE_WINDOW)
#define HART_WINDOW  ((uint64_t)LIT_SOC_DEVICE_WINDOW)
#define EXIT_WINDOW  ((uint64_t)LIT_SOC_DEVICE_WINDOW)
#define SYSCON_WINDOW ((uint64_t)LIT_SOC_DEVICE_WINDOW)
#define GICD_WINDOW  ((uint64_t)LIT_SOC_DEVICE_WINDOW)
#define GICC_WINDOW  (2ull * LIT_SOC_DEVICE_WINDOW)

static void store_le(uint8_t *p, int size, uint64_t v) {
    for (int i = 0; i < size; ++i)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static uint64_t get_le64(const uint8_t *p) {
    return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

static uint32_t tx_used(const LitSoc *soc) {
    return soc->tx_head - soc->tx_tail;
}

static uint32_t rx_used(const LitSoc *soc) {
    return soc->rx_head - soc->rx_tail;
}

/* A UART with a host-drained transmit ring and a host-fed receive ring.
 * The transmit side never blocks: when the ring is full the byte is
 * dropped and the overflow bit is raised, which is what a real UART
 * does when software ignores the status register. */
static int uart_read(LitSoc *soc, uint64_t off, int size, uint64_t *out) {
    if ((off & (uint64_t)(size - 1)) != 0 && size > 1)
        return 0;
    if (off == LIT_SOC_UART_RBR && size == 1) {
        if (rx_used(soc) == 0) {
            *out = 0;
            return 1;
        }
        *out = soc->rx[soc->rx_tail & RX_MASK];
        soc->rx_tail++;
        return 1;
    }
    if (off == LIT_SOC_UART_LSR && size <= 4) {
        uint32_t v = LIT_SOC_UART_LSR_TX_READY;

        if (rx_used(soc) != 0)
            v |= LIT_SOC_UART_LSR_RX_READY;
        if (soc->tx_overflow)
            v |= LIT_SOC_UART_LSR_TX_OVER;
        if (tx_used(soc) == 0)
            v |= LIT_SOC_UART_LSR_TX_EMPTY;
        *out = (size == 4) ? v : (v & ((1u << (8 * size)) - 1u));
        return 1;
    }
    if (off == LIT_SOC_UART_CR && size <= 4) {
        *out = 0;
        return 1;
    }
    return 0;
}

static int uart_write(LitSoc *soc, uint64_t off, int size, uint64_t value) {
    if ((off & (uint64_t)(size - 1)) != 0 && size > 1)
        return 0;
    if (off == LIT_SOC_UART_THR && size == 1) {
        if (tx_used(soc) == LIT_SOC_UART_TX_CAP) {
            soc->tx_overflow = 1;
        } else {
            soc->tx[soc->tx_head & TX_MASK] = (uint8_t)value;
            soc->tx_head++;
        }
        return 1;
    }
    if (off == LIT_SOC_UART_LSR && size <= 4)
        return 1;
    if (off == LIT_SOC_UART_CR && size <= 4) {
        if ((value & LIT_SOC_UART_CR_CLEAR_RX) != 0)
            soc->rx_tail = soc->rx_head;
        if ((value & LIT_SOC_UART_CR_CLEAR_OVER) != 0)
            soc->tx_overflow = 0;
        return 1;
    }
    return 0;
}

static void timer_update(LitSoc *soc);

static int timer_read(LitSoc *soc, uint64_t off, int size, uint64_t *out) {
    if ((off & (uint64_t)(size - 1)) != 0)
        return 0;
    if (off == LIT_SOC_TIMER_TIME_LO && size == 8) {
        *out = soc->ticks;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_TIMER_TIME_LO) {
        *out = (uint32_t)soc->ticks;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_TIMER_TIME_HI) {
        *out = (uint32_t)(soc->ticks >> 32);
        return 1;
    }
    if (size == 4 && off == LIT_SOC_TIMER_HZ) {
        *out = LIT_SOC_TIMEBASE_HZ;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_TIMER_STEP) {
        *out = soc->ticks_per_step;
        return 1;
    }
    if (size == 8 && off == LIT_SOC_TIMER_CMP_LO) {
        *out = soc->timer_compare;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_TIMER_CMP_LO) {
        *out = (uint32_t)soc->timer_compare;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_TIMER_CMP_HI) {
        *out = (uint32_t)(soc->timer_compare >> 32);
        return 1;
    }
    if (size == 4 && off == LIT_SOC_TIMER_CTRL) {
        *out = soc->timer_ctrl;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_TIMER_ISTATUS) {
        *out = soc->timer_ctrl & LIT_SOC_TIMER_CTRL_ISTATUS;
        return 1;
    }
    return 0;
}

static int timer_write(LitSoc *soc, uint64_t off, int size, uint64_t value) {
    if ((off & (uint64_t)(size - 1)) != 0)
        return 0;
    if (size == 4 && off == LIT_SOC_TIMER_STEP) {
        soc->ticks_per_step = (uint32_t)value;
        return 1;
    }
    if (size == 8 && off == LIT_SOC_TIMER_CMP_LO) {
        soc->timer_compare = value;
        timer_update(soc);
        return 1;
    }
    if (size == 4 && off == LIT_SOC_TIMER_CMP_LO) {
        soc->timer_compare = (soc->timer_compare & 0xFFFFFFFF00000000ull)
                           | (uint32_t)value;
        timer_update(soc);
        return 1;
    }
    if (size == 4 && off == LIT_SOC_TIMER_CMP_HI) {
        soc->timer_compare = (soc->timer_compare & 0xFFFFFFFFull)
                           | ((uint64_t)(uint32_t)value << 32);
        timer_update(soc);
        return 1;
    }
    if (size == 4 && off == LIT_SOC_TIMER_CTRL) {
        soc->timer_ctrl = (uint32_t)value
                        & (LIT_SOC_TIMER_CTRL_ENABLE
                           | LIT_SOC_TIMER_CTRL_IMASK);
        timer_update(soc);
        return 1;
    }
    /* The remaining timer registers are read-only; ignore stray writes. */
    if (off + (uint64_t)size <= TIMER_WINDOW)
        return 1;
    return 0;
}

/* Highest-priority pending, enabled line below PMR, or -1.  Lower
 * priority numbers win; ties go to the lower IRQ number. */
static int gic_best(const LitSoc *soc, uint32_t bank) {
    int best = -1;
    uint32_t best_pri = 0x100u;
    uint32_t live = soc->gic_enabled[bank] & soc->gic_pending[bank];

    for (int irq = 0; irq < 32; ++irq) {
        uint32_t pri;

        if ((live & (1u << irq)) == 0)
            continue;
        if ((soc->gic_active[bank] & (1u << irq)) != 0)
            continue;
        pri = soc->gic_priority[bank][irq];
        if (pri >= soc->gicc_pmr[bank])
            continue;
        if (pri < best_pri) {
            best_pri = pri;
            best = irq;
        }
    }
    return best;
}

static void gic_update_one(LitSoc *soc, uint32_t bank) {
    int irq = -1;

    if (bank >= LIT_SOC_VCPUS)
        return;
    if ((soc->gicd_ctlr & 1u) != 0 && (soc->gicc_ctlr[bank] & 1u) != 0)
        irq = gic_best(soc, bank);
    m_set_irq(lit_soc_cpu(soc, (int)bank), irq >= 0);
}

static void gic_update(LitSoc *soc) {
    for (uint32_t v = 0; v < LIT_SOC_VCPUS; ++v)
        gic_update_one(soc, v);
}

static void gic_set_pending(LitSoc *soc, uint32_t bank, int irq, int level) {
    if (bank >= LIT_SOC_VCPUS || irq < 0 || irq >= 32)
        return;
    if (level)
        soc->gic_pending[bank] |= 1u << irq;
    else
        soc->gic_pending[bank] &= ~(1u << irq);
    gic_update_one(soc, bank);
}

static uint32_t gic_bank(const LitSoc *soc) {
    return soc->bus_vcpu < LIT_SOC_VCPUS ? soc->bus_vcpu : 0u;
}

static uint32_t gic_priority_word(const LitSoc *soc, uint32_t off) {
    uint32_t base = (off - LIT_SOC_GICD_IPRIORITYR) & ~3u;
    uint32_t bank = gic_bank(soc);
    uint32_t word = 0;

    for (uint32_t i = 0; i < 4; ++i) {
        uint32_t irq = base + i;

        if (irq < 32)
            word |= (uint32_t)soc->gic_priority[bank][irq] << (8 * i);
    }
    return word;
}

static int gicd_read(LitSoc *soc, uint64_t off, int size, uint64_t *out) {
    if (size == 4 && off == LIT_SOC_GICD_CTLR) {
        *out = soc->gicd_ctlr;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_GICD_TYPER) {
        *out = 0;                       /* 32 lines, one CPU */
        return 1;
    }
    if (size == 4 && off == LIT_SOC_GICD_IIDR) {
        *out = 0x0000043Bu;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_GICD_IGROUPR0) {
        *out = soc->gic_group[gic_bank(soc)];
        return 1;
    }
    if (size == 4 && (off == LIT_SOC_GICD_ISACTIVER0
                      || off == LIT_SOC_GICD_ICACTIVER0)) {
        *out = soc->gic_active[gic_bank(soc)];
        return 1;
    }
    if (size == 4 && (off == LIT_SOC_GICD_ICFGR0
                      || off == LIT_SOC_GICD_ICFGR0 + 4u)) {
        *out = soc->gic_config[gic_bank(soc)];
        return 1;
    }
    if (size == 4 && (off == LIT_SOC_GICD_ISENABLER0
                      || off == LIT_SOC_GICD_ICENABLER0)) {
        *out = soc->gic_enabled[gic_bank(soc)];
        return 1;
    }
    if (size == 4 && (off == LIT_SOC_GICD_ISPENDR0
                      || off == LIT_SOC_GICD_ICPENDR0)) {
        *out = soc->gic_pending[gic_bank(soc)];
        return 1;
    }
    if (size == 4 && off >= LIT_SOC_GICD_IPRIORITYR
        && off < LIT_SOC_GICD_IPRIORITYR + 32) {
        *out = gic_priority_word(soc, (uint32_t)off);
        return 1;
    }
    if (size == 1 && off >= LIT_SOC_GICD_IPRIORITYR
        && off < LIT_SOC_GICD_IPRIORITYR + 32) {
        *out = soc->gic_priority[gic_bank(soc)]
                               [off - LIT_SOC_GICD_IPRIORITYR];
        return 1;
    }
    if (size == 4 && off >= LIT_SOC_GICD_ITARGETSR
        && off < LIT_SOC_GICD_ITARGETSR + 32) {
        *out = 0x01010101u;
        return 1;
    }
    if (size == 1 && off >= LIT_SOC_GICD_ITARGETSR
        && off < LIT_SOC_GICD_ITARGETSR + 32) {
        *out = 1;
        return 1;
    }
    return 0;
}

static int gicd_write(LitSoc *soc, uint64_t off, int size, uint64_t value) {
    uint32_t bank = gic_bank(soc);

    if (size == 4 && off == LIT_SOC_GICD_CTLR) {
        soc->gicd_ctlr = (uint32_t)value & 1u;
        gic_update(soc);
        return 1;
    }
    if (size == 4 && off == LIT_SOC_GICD_IGROUPR0) {
        soc->gic_group[bank] = (uint32_t)value;
        gic_update_one(soc, bank);
        return 1;
    }
    if (size == 4 && off == LIT_SOC_GICD_ISACTIVER0) {
        soc->gic_active[bank] |= (uint32_t)value;
        gic_update_one(soc, bank);
        return 1;
    }
    if (size == 4 && off == LIT_SOC_GICD_ICACTIVER0) {
        soc->gic_active[bank] &= ~(uint32_t)value;
        gic_update_one(soc, bank);
        return 1;
    }
    if (size == 4 && (off == LIT_SOC_GICD_ICFGR0
                      || off == LIT_SOC_GICD_ICFGR0 + 4u)) {
        soc->gic_config[bank] = (uint32_t)value;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_GICD_SGIR) {
        uint32_t sgi = (uint32_t)value & 0xFu;
        uint32_t targets = ((uint32_t)value >> 16) & 0xFFu;
        uint32_t filter = ((uint32_t)value >> 24) & 3u;

        for (uint32_t v = 0; v < LIT_SOC_VCPUS; ++v) {
            int send = 0;

            if (filter == 0)
                send = v < 8u && (targets & (1u << v)) != 0;
            else if (filter == 1)
                send = v != bank;
            else if (filter == 2)
                send = v == bank;
            if (send)
                gic_set_pending(soc, v, (int)sgi, 1);
        }
        return 1;
    }
    if (size == 4 && off == LIT_SOC_GICD_ISENABLER0) {
        soc->gic_enabled[bank] |= (uint32_t)value;
        gic_update_one(soc, bank);
        return 1;
    }
    if (size == 4 && off == LIT_SOC_GICD_ICENABLER0) {
        soc->gic_enabled[bank] &= ~(uint32_t)value;
        gic_update_one(soc, bank);
        return 1;
    }
    if (size == 4 && off == LIT_SOC_GICD_ISPENDR0) {
        soc->gic_pending[bank] |= (uint32_t)value;
        gic_update_one(soc, bank);
        return 1;
    }
    if (size == 4 && off == LIT_SOC_GICD_ICPENDR0) {
        soc->gic_pending[bank] &= ~(uint32_t)value;
        gic_update_one(soc, bank);
        return 1;
    }
    if (size == 4 && off >= LIT_SOC_GICD_IPRIORITYR
        && off < LIT_SOC_GICD_IPRIORITYR + 32) {
        uint32_t base = (uint32_t)(off - LIT_SOC_GICD_IPRIORITYR) & ~3u;

        for (uint32_t i = 0; i < 4; ++i) {
            uint32_t irq = base + i;

            if (irq < 32)
                soc->gic_priority[bank][irq] =
                    (uint8_t)(value >> (8 * i));
        }
        gic_update_one(soc, bank);
        return 1;
    }
    if (size == 1 && off >= LIT_SOC_GICD_IPRIORITYR
        && off < LIT_SOC_GICD_IPRIORITYR + 32) {
        soc->gic_priority[bank][off - LIT_SOC_GICD_IPRIORITYR] =
            (uint8_t)value;
        gic_update_one(soc, bank);
        return 1;
    }
    if (off >= LIT_SOC_GICD_ITARGETSR
        && off < LIT_SOC_GICD_ITARGETSR + 32)
        return 1;                       /* PPIs are banked to their CPU */
    return 0;
}

static int gicc_read(LitSoc *soc, uint64_t off, int size, uint64_t *out) {
    uint32_t bank = gic_bank(soc);

    if (size != 4)
        return 0;
    if (off == LIT_SOC_GICC_CTLR) {
        *out = soc->gicc_ctlr[bank];
        return 1;
    }
    if (off == LIT_SOC_GICC_IIDR) {
        *out = 0x0000043Bu;
        return 1;
    }
    if (off == LIT_SOC_GICC_APR0) {
        *out = 0;
        return 1;
    }
    if (off == LIT_SOC_GICC_PMR) {
        *out = soc->gicc_pmr[bank];
        return 1;
    }
    if (off == LIT_SOC_GICC_BPR) {
        *out = 0;
        return 1;
    }
    if (off == LIT_SOC_GICC_IAR) {
        int irq = gic_best(soc, bank);

        if (irq < 0) {
            *out = 1023u;
            return 1;
        }
        soc->gic_pending[bank] &= ~(1u << irq);
        soc->gic_active[bank] |= 1u << irq;
        gic_update_one(soc, bank);
        *out = (uint32_t)irq;
        return 1;
    }
    if (off == LIT_SOC_GICC_EOIR) {
        *out = 0;
        return 1;
    }
    if (off == LIT_SOC_GICC_RPR) {
        *out = 0xFFu;
        return 1;
    }
    if (off == LIT_SOC_GICC_HPPIR) {
        int irq = gic_best(soc, bank);

        *out = irq < 0 ? 1023u : (uint32_t)irq;
        return 1;
    }
    return 0;
}

static int gicc_write(LitSoc *soc, uint64_t off, int size, uint64_t value) {
    uint32_t bank = gic_bank(soc);

    if (size != 4)
        return 0;
    if (off == LIT_SOC_GICC_CTLR) {
        soc->gicc_ctlr[bank] = (uint32_t)value & 1u;
        gic_update_one(soc, bank);
        return 1;
    }
    if (off == LIT_SOC_GICC_PMR) {
        soc->gicc_pmr[bank] = (uint32_t)value & 0xFFu;
        gic_update_one(soc, bank);
        return 1;
    }
    if (off == LIT_SOC_GICC_BPR) {
        return 1;
    }
    if (off == LIT_SOC_GICC_EOIR || off == LIT_SOC_GICC_DIR) {
        uint32_t irq = (uint32_t)value & 0x3FFu;

        if (irq < 32)
            soc->gic_active[bank] &= ~(1u << irq);
        gic_update_one(soc, bank);
        return 1;
    }
    if (off == LIT_SOC_GICC_IAR) {
        return 1;                       /* read-only in this model */
    }
    return 0;
}

/* ----- minimal virtio-mmio block device ------------------------------ */

static uint8_t *vio_guest_ptr(LitSoc *soc, uint64_t addr, uint64_t len) {
    uint8_t *ram = lit_soc_ram(soc);
    uint64_t size = lit_soc_ram_size(soc);

    if (ram == 0 || addr > size || len > size - addr)
        return 0;
    return ram + (size_t)addr;
}

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
} VioBuf;

/* Follow one descriptor chain, including one level of the indirect
 * table.  The transport's queue size bounds every index. */
static int vio_collect(LitSoc *soc, uint8_t *table, uint32_t qn,
                       uint16_t head, VioBuf out[3]) {
    uint16_t cur = head;
    int n = 0;
    int indirect = 0;

    for (int depth = 0; depth < 64 && n < 3; ++depth) {
        uint8_t *d;
        uint64_t addr;
        uint32_t len;
        uint16_t flags;
        uint16_t next;

        if (cur >= qn)
            return -1;
        d = table + (uint64_t)cur * 16u;
        addr = get_le64(d);
        len = get_le32(d + 8);
        flags = get_le16(d + 12);
        next = get_le16(d + 14);
        if ((flags & 0x4u) != 0) {           /* INDIRECT */
            uint8_t *it;

            if (indirect != 0 || n != 0 || len < 16u || (len & 15u) != 0)
                return -1;
            it = vio_guest_ptr(soc, addr, len);
            if (it == 0)
                return -1;
            table = it;
            qn = len / 16u;
            cur = 0;
            indirect = 1;
            continue;
        }
        out[n].addr = addr;
        out[n].len = len;
        out[n].flags = flags;
        ++n;
        if ((flags & 0x1u) == 0)
            break;
        cur = next;
    }
    return n;
}

static void vio_used(LitSoc *soc, unsigned qi, uint16_t id, uint32_t len) {
    LitVioQueue *q = &soc->vio_q[qi];
    uint8_t *used = vio_guest_ptr(soc, q->device_addr,
                                  4u + (uint64_t)q->num * 8u);
    uint16_t slot;

    if (used == 0 || q->num == 0)
        return;
    slot = (uint16_t)(q->used_idx % q->num);
    store_le(used + 4u + (uint64_t)slot * 8u, 4, id);
    store_le(used + 4u + (uint64_t)slot * 8u + 4, 4, len);
    store_le(used + 2, 2, (uint64_t)q->used_idx + 1u);
    q->used_idx = (uint16_t)(q->used_idx + 1u);
}

static uint8_t *vio_disk_image(LitSoc *soc) {
    return soc->vio_disk_ptr != 0 ? soc->vio_disk_ptr : soc->vio_disk;
}

static uint64_t vio_disk_bytes(const LitSoc *soc) {
    return soc->vio_disk_ptr != 0 ? soc->vio_disk_size
                                  : LIT_SOC_VIRTIO_DISK_SIZE;
}

/* Process every available chain in the selected split queue.  QueueNotify
 * is the only doorbell; a completed chain raises the used-ring interrupt. */
static void virtio_process(LitSoc *soc, unsigned qi) {
    LitVioQueue *q;
    uint8_t *desc;
    uint8_t *avail;
    uint8_t *used;
    uint16_t avail_idx;
    uint16_t qn;

    if (qi >= LIT_SOC_VIRTIO_QUEUES)
        return;
    q = &soc->vio_q[qi];
    qn = (uint16_t)q->num;
    if ((soc->vio_status & 0x4u) == 0 || q->ready == 0
        || qn == 0 || qn > LIT_SOC_VIRTIO_QUEUE_MAX)
        return;
    desc = vio_guest_ptr(soc, q->desc_addr, (uint64_t)qn * 16u);
    avail = vio_guest_ptr(soc, q->driver_addr, 4u + (uint64_t)qn * 2u);
    used = vio_guest_ptr(soc, q->device_addr, 4u + (uint64_t)qn * 8u);
    if (desc == 0 || avail == 0 || used == 0)
        return;

    avail_idx = get_le16(avail + 2);
    while (q->last_avail != avail_idx) {
        uint16_t ring_slot = (uint16_t)(q->last_avail % qn);
        uint16_t head = get_le16(avail + 4u + (uint64_t)ring_slot * 2u);
        VioBuf b[3];
        int n = vio_collect(soc, desc, qn, head, b);
        uint8_t *hdr = 0;
        uint8_t *data = 0;
        uint8_t *st = 0;
        uint32_t type;
        uint64_t sector;
        uint32_t status = 1;
        uint32_t used_len = 0;
        uint32_t data_len;

        q->last_avail = (uint16_t)(q->last_avail + 1u);
        if (n < 2)
            goto complete;
        hdr = vio_guest_ptr(soc, b[0].addr, b[0].len);
        st = vio_guest_ptr(soc, b[n - 1].addr, b[n - 1].len);
        if (hdr == 0 || st == 0 || b[0].len < 16 || b[n - 1].len < 1)
            goto complete;
        if (n >= 3) {
            data = vio_guest_ptr(soc, b[1].addr, b[1].len);
            data_len = b[1].len;
        } else {
            data_len = 0;
        }

        type = get_le32(hdr);
        sector = get_le64(hdr + 8);
        status = 0;
        if (type == 0 && data != 0) {           /* device -> driver */
            uint64_t off = sector * 512u;

            if (off > vio_disk_bytes(soc)
                || data_len > vio_disk_bytes(soc) - off) {
                status = 1;
            } else {
                memcpy(data, vio_disk_image(soc) + off, data_len);
                used_len = data_len;
            }
        } else if (type == 1 && data != 0) {    /* driver -> device */
            uint64_t off = sector * 512u;

            if (off > vio_disk_bytes(soc)
                || data_len > vio_disk_bytes(soc) - off) {
                status = 1;
            } else {
                memcpy(vio_disk_image(soc) + off, data, data_len);
                used_len = 1;
            }
        } else if (type == 3) {                 /* FLUSH */
            status = 0;
        } else {
            status = 2;                         /* unsupported */
        }
        *st = (uint8_t)status;

complete:
        vio_used(soc, qi, head, used_len);
    }

    soc->vio_int_status |= 1u;
    gic_set_pending(soc, 0u, LIT_SOC_GIC_IRQ_VIRTIO, 1);
}

static int virtio_read(LitSoc *soc, uint64_t off, int size, uint64_t *out) {
    uint64_t feat = LIT_SOC_VIRTIO_F_VERSION_1
                  | LIT_SOC_VIRTIO_F_SIZE_MAX
                  | LIT_SOC_VIRTIO_F_SEG_MAX
                  | LIT_SOC_VIRTIO_F_BLK_SIZE
                  | LIT_SOC_VIRTIO_F_INDIRECT_DESC
                  | LIT_SOC_VIRTIO_F_BLK_MQ;

    if (size == 4 && off == LIT_SOC_VIRTIO_MAGIC) {
        *out = 0x74726976u;                     /* "virt" */
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_VERSION) {
        *out = 2u;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_DEVICE_ID) {
        *out = 2u;                              /* virtio-blk */
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_VENDOR_ID) {
        *out = 0x004C4954u;                     /* "LIT" */
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_DEV_FEAT_SEL) {
        *out = soc->vio_dev_feat_sel;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_DEV_FEAT) {
        *out = soc->vio_dev_feat_sel != 0
             ? (uint32_t)(feat >> 32) : (uint32_t)feat;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_DRV_FEAT_SEL) {
        *out = soc->vio_drv_feat_sel;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_DRV_FEAT) {
        *out = soc->vio_drv_feat_sel != 0
             ? (uint32_t)(soc->vio_driver_features >> 32)
             : (uint32_t)soc->vio_driver_features;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_QUEUE_NUM_MAX) {
        *out = LIT_SOC_VIRTIO_QUEUE_MAX;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_QUEUE_NUM) {
        *out = soc->vio_q[soc->vio_queue_sel < LIT_SOC_VIRTIO_QUEUES
                          ? soc->vio_queue_sel : 0].num;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_QUEUE_READY) {
        *out = soc->vio_q[soc->vio_queue_sel < LIT_SOC_VIRTIO_QUEUES
                          ? soc->vio_queue_sel : 0].ready;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_INT_STATUS) {
        *out = soc->vio_int_status;
        return 1;
    }
    if (size == 4 && off == LIT_SOC_VIRTIO_STATUS) {
        *out = soc->vio_status;
        return 1;
    }
    if (off >= LIT_SOC_VIRTIO_CONFIG
        && off < LIT_SOC_VIRTIO_CONFIG + 0x100u
        && (size == 1 || size == 2 || size == 4 || size == 8)) {
        uint64_t base = off - LIT_SOC_VIRTIO_CONFIG;
        uint64_t v = 0;

        if (base == 0)                       /* capacity in sectors */
            v = vio_disk_bytes(soc) / 512u;
        else if (base == 8)
            v = 0xFFFFFFFFu;                 /* size_max */
        else if (base == 12)
            v = 1;                           /* seg_max */
        else if (base == 20)
            v = 512;                         /* blk_size */
        else if (base == 32)
            v = 0;                           /* writeback not offered */
        else if (base == 34)
            v = LIT_SOC_VIRTIO_QUEUES;       /* num_queues (MQ) */
        *out = (size == 8) ? v : (v & ((1ull << (8u * size)) - 1ull));
        return 1;
    }
    return 0;
}

static int virtio_write(LitSoc *soc, uint64_t off, int size, uint64_t value) {
    if (size != 4)
        return 0;
    if (off == LIT_SOC_VIRTIO_STATUS) {
        if ((value & 0xFFu) == 0) {
            soc->vio_status = 0;
            for (unsigned i = 0; i < LIT_SOC_VIRTIO_QUEUES; ++i) {
                memset(&soc->vio_q[i], 0, sizeof soc->vio_q[i]);
            }
            soc->vio_int_status = 0;
            gic_set_pending(soc, 0u, LIT_SOC_GIC_IRQ_VIRTIO, 0);
        } else {
            soc->vio_status = (uint32_t)value;
            if ((soc->vio_status & 0x8u) != 0) {
                uint64_t feat = LIT_SOC_VIRTIO_F_VERSION_1
                              | LIT_SOC_VIRTIO_F_SIZE_MAX
                              | LIT_SOC_VIRTIO_F_SEG_MAX
                              | LIT_SOC_VIRTIO_F_BLK_SIZE
                              | LIT_SOC_VIRTIO_F_INDIRECT_DESC
                              | LIT_SOC_VIRTIO_F_BLK_MQ;

                if ((soc->vio_driver_features & ~feat) != 0)
                    soc->vio_status &= ~0x8u;   /* FEATURES_OK refused */
            }
        }
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_DEV_FEAT_SEL) {
        soc->vio_dev_feat_sel = (uint32_t)value;
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_DRV_FEAT) {
        if (soc->vio_drv_feat_sel == 0)
            soc->vio_driver_features =
                (soc->vio_driver_features & 0xFFFFFFFF00000000ull)
                | (uint32_t)value;
        else
            soc->vio_driver_features =
                (soc->vio_driver_features & 0xFFFFFFFFull)
                | ((uint64_t)(uint32_t)value << 32);
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_DRV_FEAT_SEL) {
        soc->vio_drv_feat_sel = (uint32_t)value;
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_QUEUE_SEL) {
        soc->vio_queue_sel = (uint32_t)value < LIT_SOC_VIRTIO_QUEUES
                           ? (uint32_t)value : 0u;
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_QUEUE_NUM) {
        LitVioQueue *q = &soc->vio_q[soc->vio_queue_sel];
        if (value <= LIT_SOC_VIRTIO_QUEUE_MAX)
            q->num = (uint32_t)value;
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_QUEUE_READY) {
        soc->vio_q[soc->vio_queue_sel].ready = (uint32_t)value & 1u;
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_DESC_LO) {
        LitVioQueue *q = &soc->vio_q[soc->vio_queue_sel];
        q->desc_addr = (q->desc_addr & 0xFFFFFFFF00000000ull)
                     | (uint32_t)value;
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_DESC_HI) {
        LitVioQueue *q = &soc->vio_q[soc->vio_queue_sel];
        q->desc_addr = (q->desc_addr & 0xFFFFFFFFull)
                     | ((uint64_t)(uint32_t)value << 32);
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_DRIVER_LO) {
        LitVioQueue *q = &soc->vio_q[soc->vio_queue_sel];
        q->driver_addr = (q->driver_addr & 0xFFFFFFFF00000000ull)
                       | (uint32_t)value;
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_DRIVER_HI) {
        LitVioQueue *q = &soc->vio_q[soc->vio_queue_sel];
        q->driver_addr = (q->driver_addr & 0xFFFFFFFFull)
                       | ((uint64_t)(uint32_t)value << 32);
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_DEVICE_LO) {
        LitVioQueue *q = &soc->vio_q[soc->vio_queue_sel];
        q->device_addr = (q->device_addr & 0xFFFFFFFF00000000ull)
                       | (uint32_t)value;
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_DEVICE_HI) {
        LitVioQueue *q = &soc->vio_q[soc->vio_queue_sel];
        q->device_addr = (q->device_addr & 0xFFFFFFFFull)
                       | ((uint64_t)(uint32_t)value << 32);
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_QUEUE_NOTIFY) {
        if (value < LIT_SOC_VIRTIO_QUEUES)
            virtio_process(soc, (unsigned)value);
        return 1;
    }
    if (off == LIT_SOC_VIRTIO_INT_ACK) {
        soc->vio_int_status &= ~(uint32_t)value;
        gic_set_pending(soc, 0u, LIT_SOC_GIC_IRQ_VIRTIO,
                        (soc->vio_int_status & 1u) != 0);
        return 1;
    }
    if (off >= LIT_SOC_VIRTIO_CONFIG)
        return 1;                           /* config is read-only */
    return 0;
}

/* Level-sensitive timer IRQ: the line stays asserted until software
 * disables the timer or moves the compare value past the current tick. */
static void timer_update(LitSoc *soc) {
    uint32_t ctrl = soc->timer_ctrl
                  & (LIT_SOC_TIMER_CTRL_ENABLE | LIT_SOC_TIMER_CTRL_IMASK);
    int hit = (ctrl & LIT_SOC_TIMER_CTRL_ENABLE) != 0
           && soc->ticks >= soc->timer_compare;

    ctrl |= hit ? LIT_SOC_TIMER_CTRL_ISTATUS : 0u;
    soc->timer_ctrl = ctrl;
    soc->timer_line = (uint8_t)hit;
    /* The board timer is a PPI on the first vCPU; the architected
     * timer of that vCPU shares PPI 30.  A masked board timer still
     * sets ISTATUS but does not assert the line. */
    gic_set_pending(soc, 0u, LIT_SOC_GIC_IRQ_TIMER,
                    (hit && (ctrl & LIT_SOC_TIMER_CTRL_IMASK) == 0)
                    || m_timer_level(lit_soc_cpu(soc, 0)));
}

static int hart_read(LitSoc *soc, uint64_t off, int size, uint64_t *out) {
    uint32_t index;

    if (size != 4 || (off & 3u) != 0 || off >= LIT_SOC_HART_WORDS * 4u)
        return 0;
    index = (uint32_t)(off / 4u);
    /* The page is a 32-bit MMIO register file; the host-side entry
     * array is 64-bit.  A guest load sees only the low 32 bits.  All
     * 128 vCPU words are live in M0b. */
    if (index >= LIT_SOC_VCPUS) {
        *out = 0;
        return 1;
    }
    *out = soc->hart_entry[index] & 0xFFFFFFFFull;
    return 1;
}

static int hart_write(LitSoc *soc, uint64_t off, int size, uint64_t value) {
    uint32_t index;

    if (size != 4 || (off & 3u) != 0 || off >= LIT_SOC_HART_WORDS * 4u)
        return 0;
    index = (uint32_t)(off / 4u);
    /* All 128 vCPU words are live.  A start that has no per-vCPU stack
     * region in the active RAM is rejected as an unmapped write, so a
     * guest cannot silently start a vCPU that has no stack. */
    if (index >= LIT_SOC_VCPUS)
        return 0;
    value &= 0xFFFFFFFFull;
    if (value != 0 && index >= (uint32_t)soc_stack_vcpus(soc->ram_size))
        return 0;
    if (value == 0)
        lit_soc_stop_hart(soc, (int)index);
    else
        lit_soc_start_hart(soc, (int)index, value);
    return 1;
}

static int syscon_read(const LitSoc *soc, uint64_t off, int size,
                       uint64_t *out) {
    uint32_t v;

    /* The RAM and LIMIT fields are 64-bit board values.  A 4-byte read
     * returns the low word exactly as before; an 8-byte read at the same
     * offset returns the full value, so an 8 GiB board is representable. */
    if (size == 8 && off == LIT_SOC_SYSCON_RAM) {
        *out = lit_soc_ram_size(soc);
        return 1;
    }
    if (size == 8 && off == LIT_SOC_SYSCON_LIMIT) {
        *out = lit_soc_image_limit(soc);
        return 1;
    }
    if (size != 4)
        return 0;
    switch (off) {
    case LIT_SOC_SYSCON_MAGIC:   v = LIT_SOC_MAGIC; break;
    case LIT_SOC_SYSCON_HARTS:   v = LIT_SOC_VCPUS; break;
    case LIT_SOC_SYSCON_RAM:     v = (uint32_t)lit_soc_ram_size(soc); break;
    case LIT_SOC_SYSCON_VERSION: v = LIT_SOC_VERSION; break;
    case LIT_SOC_SYSCON_LIMIT:   v = (uint32_t)lit_soc_image_limit(soc); break;
    case LIT_SOC_SYSCON_HZ:      v = LIT_SOC_TIMEBASE_HZ; break;
    default: return 0;
    }
    *out = v;
    return 1;
}

static void soc_poweroff(LitSoc *soc, uint32_t code) {
    soc->exit_code = code;
    soc->powered_off = 1;
    /* The board stops every vCPU robot group. */
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v) {
        M *m = lit_soc_cpu(soc, v);

        m_vcpu_stop(m);
        m->done = 1;
    }
}

/* A 16550-compatible console at its own page.  The model implements the
 * register file Linux's 8250 driver probes, but no baud generator or
 * interrupt: THR/RBR share the existing byte rings and LSR always
 * reports the transmitter empty.  reg-io-width=1 is the normal access;
 * a 32-bit read returns the low byte so earlycon can use mmio32. */
/* GICv3: a 64-line distributor with shared SPI state and per-vCPU
 * redistributor banks.  The CPU interface itself is implemented by the
 * ICC system registers in src/lit.c. */
#define G3D_CTLR      0x0000u
#define G3D_TYPER     0x0004u
#define G3D_IIDR      0x0008u
#define G3D_IGROUPR   0x0080u
#define G3D_ISENABLER 0x0100u
#define G3D_ICENABLER 0x0180u
#define G3D_ISPENDR   0x0200u
#define G3D_ICPENDR   0x0280u
#define G3D_ISACTIVER 0x0300u
#define G3D_ICACTIVER 0x0380u
#define G3D_IPRIORITYR 0x0400u
#define G3D_ICFGR     0x0C00u
#define G3D_IGRPMODR  0x0D00u
#define G3D_PIDR2     0xFFE8u
#define G3R_CTLR      0x0000u
#define G3R_IIDR      0x0004u
#define G3R_TYPER     0x0008u
#define G3R_STATUSR   0x0010u
#define G3R_WAKER     0x0014u
#define G3R_PIDR2     0xFFE8u
#define G3R_SGI       0x10000u
#define G3S_IGROUPR   0x0080u
#define G3S_ISENABLER 0x0100u
#define G3S_ICENABLER 0x0180u
#define G3S_ISPENDR   0x0200u
#define G3S_ICPENDR   0x0280u
#define G3S_ISACTIVER 0x0300u
#define G3S_ICACTIVER 0x0380u
#define G3S_IPRIORITYR 0x0400u
#define G3S_ICFGR     0x0C00u
#define G3S_IGRPMODR  0x0D00u

static void gicv3_refresh_all(LitSoc *soc) {
    for (uint32_t v = 0; v < LIT_SOC_VCPUS; ++v)
        m_gicv3_refresh(lit_soc_cpu(soc, (int)v));
}

static int gicv3d_read(LitSoc *soc, uint64_t off, int size, uint64_t *out) {
    uint32_t word;
    uint32_t base;

    if (size != 4 && !(size == 1 && off >= G3D_IPRIORITYR
                       && off < G3D_IPRIORITYR + 64u))
        return 0;
    if (off == G3D_CTLR) {
        *out = soc->gicv3_spi.ctlr;
        return 1;
    }
    if (off == G3D_TYPER) {
        *out = 0xE1u;                   /* 64 lines; CPUNumber = 8+ */
        return 1;
    }
    if (off == G3D_IIDR || off == G3D_PIDR2) {
        *out = off == G3D_PIDR2 ? 0x30u : 0x0000043Bu;
        return 1;
    }
    if (off >= G3D_IPRIORITYR && off < G3D_IPRIORITYR + 64u) {
        uint32_t base = (uint32_t)(off - G3D_IPRIORITYR);

        if (size == 1) {
            *out = soc->gicv3_spi.priority[32u + base];
            return 1;
        }
        if (size == 4) {
            uint32_t v = 0;

            for (uint32_t i = 0; i < 4; ++i)
                v |= (uint32_t)soc->gicv3_spi.priority[32u + base + i]
                   << (8u * i);
            *out = v;
            return 1;
        }
        return 0;
    }
    if (off >= G3D_IGROUPR && off < G3D_IGROUPR + 8u) {
        word = (uint32_t)((off - G3D_IGROUPR) / 4u);
        *out = (uint32_t)(soc->gicv3_spi.group >> (32u + word * 32u));
        return 1;
    }
    if (off >= G3D_ISENABLER && off < G3D_ISENABLER + 8u) {
        word = (uint32_t)((off - G3D_ISENABLER) / 4u);
        *out = (uint32_t)(soc->gicv3_spi.enabled >> (32u + word * 32u));
        return 1;
    }
    if (off >= G3D_ISPENDR && off < G3D_ISPENDR + 8u) {
        word = (uint32_t)((off - G3D_ISPENDR) / 4u);
        *out = (uint32_t)(soc->gicv3_spi.pending >> (32u + word * 32u));
        return 1;
    }
    if (off >= G3D_ISACTIVER && off < G3D_ISACTIVER + 8u) {
        word = (uint32_t)((off - G3D_ISACTIVER) / 4u);
        *out = (uint32_t)(soc->gicv3_spi.active >> (32u + word * 32u));
        return 1;
    }
    if (off >= G3D_ICFGR && off < G3D_ICFGR + 16u) {
        *out = 0;
        return 1;
    }
    if (off >= G3D_IGRPMODR && off < G3D_IGRPMODR + 8u) {
        *out = 0;
        return 1;
    }
    base = (uint32_t)off;
    (void)base;
    return 1;                           /* RAZ/WI for unimplemented GICD */
}

static int gicv3d_write(LitSoc *soc, uint64_t off, int size, uint64_t value) {
    uint32_t word;

    if (off == G3D_CTLR) {
        soc->gicv3_spi.ctlr = (uint32_t)value & 3u;
        for (uint32_t v = 0; v < LIT_SOC_VCPUS; ++v)
            m_gicv3_set_dist(lit_soc_cpu(soc, (int)v),
                             (soc->gicv3_spi.ctlr & 7u) != 0);
        return 1;
    }
    if (off >= G3D_IPRIORITYR && off < G3D_IPRIORITYR + 64u) {
        uint32_t base = (uint32_t)(off - G3D_IPRIORITYR);

        if (size == 1) {
            soc->gicv3_spi.priority[32u + base] = (uint8_t)value;
        } else if (size == 4) {
            uint32_t v = (uint32_t)value;

            for (uint32_t i = 0; i < 4; ++i)
                soc->gicv3_spi.priority[32u + base + i] =
                    (uint8_t)(v >> (8u * i));
        } else {
            return 0;
        }
        gicv3_refresh_all(soc);
        return 1;
    }
    if (off >= G3D_IGROUPR && off < G3D_IGROUPR + 8u) {
        word = (uint32_t)((off - G3D_IGROUPR) / 4u);
        soc->gicv3_spi.group =
            (soc->gicv3_spi.group &
             ~((uint64_t)0xFFFFFFFFu << (32u + word * 32u)))
            | ((uint64_t)(uint32_t)value << (32u + word * 32u));
        return 1;
    }
    if (off >= G3D_ISENABLER && off < G3D_ISENABLER + 8u) {
        word = (uint32_t)((off - G3D_ISENABLER) / 4u);
        soc->gicv3_spi.enabled |=
            (uint64_t)(uint32_t)value << (32u + word * 32u);
        gicv3_refresh_all(soc);
        return 1;
    }
    if (off >= G3D_ICENABLER && off < G3D_ICENABLER + 8u) {
        word = (uint32_t)((off - G3D_ICENABLER) / 4u);
        soc->gicv3_spi.enabled &=
            ~((uint64_t)(uint32_t)value << (32u + word * 32u));
        gicv3_refresh_all(soc);
        return 1;
    }
    if (off >= G3D_ISPENDR && off < G3D_ISPENDR + 8u) {
        word = (uint32_t)((off - G3D_ISPENDR) / 4u);
        soc->gicv3_spi.pending |=
            (uint64_t)(uint32_t)value << (32u + word * 32u);
        gicv3_refresh_all(soc);
        return 1;
    }
    if (off >= G3D_ICPENDR && off < G3D_ICPENDR + 8u) {
        word = (uint32_t)((off - G3D_ICPENDR) / 4u);
        soc->gicv3_spi.pending &=
            ~((uint64_t)(uint32_t)value << (32u + word * 32u));
        gicv3_refresh_all(soc);
        return 1;
    }
    if (off >= G3D_ISACTIVER && off < G3D_ISACTIVER + 8u) {
        word = (uint32_t)((off - G3D_ISACTIVER) / 4u);
        soc->gicv3_spi.active |=
            (uint64_t)(uint32_t)value << (32u + word * 32u);
        gicv3_refresh_all(soc);
        return 1;
    }
    if (off >= G3D_ICACTIVER && off < G3D_ICACTIVER + 8u) {
        word = (uint32_t)((off - G3D_ICACTIVER) / 4u);
        soc->gicv3_spi.active &=
            ~((uint64_t)(uint32_t)value << (32u + word * 32u));
        gicv3_refresh_all(soc);
        return 1;
    }
    return 1;                           /* RAZ/WI */
}

static int gicv3r_read(LitSoc *soc, int v, uint64_t off, int size,
                       uint64_t *out) {
    M *m = lit_soc_cpu(soc, v);
    uint64_t sgi_off;
    int irq;

    if (size != 4 && !(size == 8 && off == G3R_TYPER))
        return 0;
    if (off < G3R_SGI) {
        if (off == G3R_CTLR || off == G3R_STATUSR) {
            *out = 0;
            return 1;
        }
        if (off == G3R_IIDR) {
            *out = 0x0000043Bu;
            return 1;
        }
        if (off == G3R_TYPER) {
            uint64_t typer = ((uint64_t)(uint32_t)v << 32)
                           | ((uint64_t)(uint32_t)v << 8)
                           | (v == (int)LIT_SOC_VCPUS - 1
                              ? (1ull << 4) : 0ull);

            *out = size == 8 ? typer : (uint32_t)typer;
            return 1;
        }
        if (off == G3R_TYPER + 4u && size == 4) {
            *out = (uint32_t)v;
            return 1;
        }
        if (off == G3R_WAKER) {
            *out = 0;                   /* awake, children asleep clear */
            return 1;
        }
        if (off == G3R_PIDR2) {
            *out = 0x30u;
            return 1;
        }
        return 1;
    }
    sgi_off = off - G3R_SGI;
    if (sgi_off == G3S_ISENABLER) {
        *out = (uint32_t)m->gicv3_enabled;
        return 1;
    }
    if (sgi_off == G3S_ISPENDR) {
        *out = (uint32_t)m->gicv3_pending;
        return 1;
    }
    if (sgi_off == G3S_ISACTIVER) {
        *out = (uint32_t)m->gicv3_active;
        return 1;
    }
    if (sgi_off >= G3S_IPRIORITYR && sgi_off < G3S_IPRIORITYR + 32u) {
        uint32_t base = (uint32_t)(sgi_off - G3S_IPRIORITYR);
        uint32_t v = 0;

        for (uint32_t i = 0; i < 4; ++i)
            v |= (uint32_t)m->gicv3_priority[base + i] << (8u * i);
        *out = v;
        return 1;
    }
    if (sgi_off == G3S_IGROUPR) {
        *out = (uint32_t)m->gicv3_group;
        return 1;
    }
    if (sgi_off == G3S_ICFGR || sgi_off == G3S_ICFGR + 4u
        || sgi_off == G3S_IGRPMODR) {
        *out = 0;
        return 1;
    }
    irq = (int)((sgi_off - G3S_IPRIORITYR) / 4u);
    (void)irq;
    return 1;
}

static int gicv3r_write(LitSoc *soc, int v, uint64_t off, int size,
                        uint64_t value) {
    M *m = lit_soc_cpu(soc, v);
    uint64_t sgi_off;

    if (size != 4)
        return 0;
    if (off < G3R_SGI) {
        if (off == G3R_WAKER)
            return 1;                   /* always awake */
        return 1;
    }
    sgi_off = off - G3R_SGI;
    if (sgi_off == G3S_ISENABLER) {
        m->gicv3_enabled |= (uint32_t)value;
        m_gicv3_refresh(m);
        return 1;
    }
    if (sgi_off == G3S_ICENABLER) {
        m->gicv3_enabled &= ~(uint32_t)value;
        m_gicv3_refresh(m);
        return 1;
    }
    if (sgi_off == G3S_ISPENDR) {
        m->gicv3_pending |= (uint32_t)value;
        m_gicv3_refresh(m);
        return 1;
    }
    if (sgi_off == G3S_ICPENDR) {
        m->gicv3_pending &= ~(uint32_t)value;
        m_gicv3_refresh(m);
        return 1;
    }
    if (sgi_off == G3S_ISACTIVER) {
        m->gicv3_active |= (uint32_t)value;
        m_gicv3_refresh(m);
        return 1;
    }
    if (sgi_off == G3S_ICACTIVER) {
        m->gicv3_active &= ~(uint32_t)value;
        m_gicv3_refresh(m);
        return 1;
    }
    if (sgi_off == G3S_IGROUPR) {
        m->gicv3_group = (uint32_t)value;
        return 1;
    }
    if (sgi_off >= G3S_IPRIORITYR && sgi_off < G3S_IPRIORITYR + 32u) {
        uint32_t base = (uint32_t)(sgi_off - G3S_IPRIORITYR);
        uint32_t v = (uint32_t)value;

        for (uint32_t i = 0; i < 4; ++i)
            m->gicv3_priority[base + i] = (uint8_t)(v >> (8u * i));
        m_gicv3_refresh(m);
        return 1;
    }
    return 1;
}

static int u16550_read(LitSoc *soc, uint64_t off, int size, uint64_t *out) {
    if ((size != 1 && size != 4) || off > 7)
        return 0;
    switch (off) {
    case LIT_SOC_UART16550_RBR:
        if ((soc->u16550_lcr & 0x80u) != 0) {
            *out = soc->u16550_dll;
        } else if (rx_used(soc) != 0) {
            *out = soc->rx[soc->rx_tail & RX_MASK];
            soc->rx_tail++;
        } else {
            *out = 0;
        }
        return 1;
    case LIT_SOC_UART16550_IER:
        *out = (soc->u16550_lcr & 0x80u) != 0 ? soc->u16550_dlm
                                             : soc->u16550_ier;
        return 1;
    case LIT_SOC_UART16550_IIR:
        *out = 0x01u;                   /* no interrupt pending */
        return 1;
    case LIT_SOC_UART16550_LCR:
        *out = soc->u16550_lcr;
        return 1;
    case LIT_SOC_UART16550_MCR:
        *out = soc->u16550_mcr;
        return 1;
    case LIT_SOC_UART16550_LSR:
        *out = 0x60u | (rx_used(soc) != 0 ? 0x01u : 0u);
        return 1;
    case LIT_SOC_UART16550_MSR:
        *out = 0xB0u;
        return 1;
    case LIT_SOC_UART16550_SCR:
        *out = soc->u16550_scr;
        return 1;
    default:
        return 0;
    }
}

static int u16550_write(LitSoc *soc, uint64_t off, int size, uint64_t value) {
    uint8_t b = (uint8_t)value;

    if ((size != 1 && size != 4) || off > 7)
        return 0;
    switch (off) {
    case LIT_SOC_UART16550_THR:
        if ((soc->u16550_lcr & 0x80u) != 0) {
            soc->u16550_dll = b;
        } else if (tx_used(soc) == LIT_SOC_UART_TX_CAP) {
            soc->tx_overflow = 1;
        } else {
            soc->tx[soc->tx_head & TX_MASK] = b;
            soc->tx_head++;
        }
        return 1;
    case LIT_SOC_UART16550_IER:
        if ((soc->u16550_lcr & 0x80u) != 0)
            soc->u16550_dlm = b;
        else
            soc->u16550_ier = b;
        return 1;
    case LIT_SOC_UART16550_FCR:
        soc->u16550_fcr = b;
        return 1;
    case LIT_SOC_UART16550_LCR:
        soc->u16550_lcr = b;
        return 1;
    case LIT_SOC_UART16550_MCR:
        soc->u16550_mcr = b;
        return 1;
    case LIT_SOC_UART16550_SCR:
        soc->u16550_scr = b;
        return 1;
    default:
        return 1;                       /* LSR/MSR are read-only status */
    }
}

static int soc_bus_read(void *ctx, uint64_t addr, int size, uint64_t *out) {
    LitSoc *soc = (LitSoc *)ctx;

    if (soc == 0 || out == 0 || size <= 0 || size > 8)
        return 0;
    if (addr >= LIT_SOC_UART_BASE && addr < LIT_SOC_UART_BASE + UART_WINDOW)
        return uart_read(soc, addr - LIT_SOC_UART_BASE, size, out);
    if (addr >= LIT_SOC_TIMER_BASE && addr < LIT_SOC_TIMER_BASE + TIMER_WINDOW)
        return timer_read(soc, addr - LIT_SOC_TIMER_BASE, size, out);
    if (addr >= LIT_SOC_HART_BASE && addr < LIT_SOC_HART_BASE + HART_WINDOW)
        return hart_read(soc, addr - LIT_SOC_HART_BASE, size, out);
    if (addr >= LIT_SOC_EXIT_BASE && addr < LIT_SOC_EXIT_BASE + EXIT_WINDOW) {
        if (size != 4 || (addr & 3u) != 0)
            return 0;
        *out = soc->exit_code;
        return 1;
    }
    if (addr >= LIT_SOC_SYSCON_BASE && addr < LIT_SOC_SYSCON_BASE + SYSCON_WINDOW)
        return syscon_read(soc, addr - LIT_SOC_SYSCON_BASE, size, out);
    if (addr >= LIT_SOC_GICD_BASE && addr < LIT_SOC_GICD_BASE + GICD_WINDOW)
        return gicd_read(soc, addr - LIT_SOC_GICD_BASE, size, out);
    if (addr >= LIT_SOC_GICC_BASE && addr < LIT_SOC_GICC_BASE + GICC_WINDOW)
        return gicc_read(soc, addr - LIT_SOC_GICC_BASE, size, out);
    if (addr >= LIT_SOC_VIRTIO_BASE
        && addr < LIT_SOC_VIRTIO_BASE + LIT_SOC_DEVICE_WINDOW)
        return virtio_read(soc, addr - LIT_SOC_VIRTIO_BASE, size, out);
    if (addr >= LIT_SOC_UART16550_BASE
        && addr < LIT_SOC_UART16550_BASE + LIT_SOC_DEVICE_WINDOW)
        return u16550_read(soc, addr - LIT_SOC_UART16550_BASE, size, out);
    if (addr >= LIT_SOC_GICV3D_BASE
        && addr < LIT_SOC_GICV3D_BASE + 0x10000u)
        return gicv3d_read(soc, addr - LIT_SOC_GICV3D_BASE, size, out);
    if (addr >= LIT_SOC_GICV3R_BASE
        && addr < LIT_SOC_GICV3R_BASE + LIT_SOC_GICV3R_WINDOW) {
        uint64_t rel = addr - LIT_SOC_GICV3R_BASE;
        uint32_t v = (uint32_t)(rel / LIT_SOC_GICV3R_STRIDE);
        uint64_t off = rel % LIT_SOC_GICV3R_STRIDE;

        return v < LIT_SOC_VCPUS
            && gicv3r_read(soc, (int)v, off, size, out);
    }
    if (soc->ext_read != 0)
        return soc->ext_read(soc->ext_ctx, addr, size, out);
    return 0;
}

static int soc_bus_write(void *ctx, uint64_t addr, int size, uint64_t value) {
    LitSoc *soc = (LitSoc *)ctx;

    if (soc == 0 || size <= 0 || size > 8)
        return 0;
    if (addr >= LIT_SOC_UART_BASE && addr < LIT_SOC_UART_BASE + UART_WINDOW)
        return uart_write(soc, addr - LIT_SOC_UART_BASE, size, value);
    if (addr >= LIT_SOC_TIMER_BASE && addr < LIT_SOC_TIMER_BASE + TIMER_WINDOW)
        return timer_write(soc, addr - LIT_SOC_TIMER_BASE, size, value);
    if (addr >= LIT_SOC_HART_BASE && addr < LIT_SOC_HART_BASE + HART_WINDOW)
        return hart_write(soc, addr - LIT_SOC_HART_BASE, size, value);
    if (addr >= LIT_SOC_EXIT_BASE && addr < LIT_SOC_EXIT_BASE + EXIT_WINDOW) {
        if (size != 4 || (addr & 3u) != 0)
            return 0;
        soc_poweroff(soc, (uint32_t)value);
        return 1;
    }
    if (addr >= LIT_SOC_SYSCON_BASE && addr < LIT_SOC_SYSCON_BASE + SYSCON_WINDOW)
        return 1;                       /* read-only, ignore writes */
    if (addr >= LIT_SOC_GICD_BASE && addr < LIT_SOC_GICD_BASE + GICD_WINDOW)
        return gicd_write(soc, addr - LIT_SOC_GICD_BASE, size, value);
    if (addr >= LIT_SOC_GICC_BASE && addr < LIT_SOC_GICC_BASE + GICC_WINDOW)
        return gicc_write(soc, addr - LIT_SOC_GICC_BASE, size, value);
    if (addr >= LIT_SOC_VIRTIO_BASE
        && addr < LIT_SOC_VIRTIO_BASE + LIT_SOC_DEVICE_WINDOW)
        return virtio_write(soc, addr - LIT_SOC_VIRTIO_BASE, size, value);
    if (addr >= LIT_SOC_UART16550_BASE
        && addr < LIT_SOC_UART16550_BASE + LIT_SOC_DEVICE_WINDOW)
        return u16550_write(soc, addr - LIT_SOC_UART16550_BASE, size, value);
    if (addr >= LIT_SOC_GICV3D_BASE
        && addr < LIT_SOC_GICV3D_BASE + 0x10000u)
        return gicv3d_write(soc, addr - LIT_SOC_GICV3D_BASE, size, value);
    if (addr >= LIT_SOC_GICV3R_BASE
        && addr < LIT_SOC_GICV3R_BASE + LIT_SOC_GICV3R_WINDOW) {
        uint64_t rel = addr - LIT_SOC_GICV3R_BASE;
        uint32_t v = (uint32_t)(rel / LIT_SOC_GICV3R_STRIDE);
        uint64_t off = rel % LIT_SOC_GICV3R_STRIDE;

        return v < LIT_SOC_VCPUS
            && gicv3r_write(soc, (int)v, off, size, value);
    }
    if (soc->ext_write != 0)
        return soc->ext_write(soc->ext_ctx, addr, size, value);
    return 0;
}

/* Normalize a zeroed or hand-built LitSoc to the inline fallback.  This
 * keeps lit_soc_load(), lit_soc_boot(), and the accessors usable before
 * lit_soc_init() as well as after it. */
static void soc_ram_ensure(LitSoc *soc) {
    if (soc->ram_ptr == 0 || soc->ram_size == 0) {
        soc->ram_ptr = soc->ram;
        soc->ram_size = (uint64_t)sizeof soc->ram;
    }
}

/* Does [ram, ram+size) overlap the LitSoc object itself?  External RAM
 * must be host-owned; a pointer into any part of the SoC would let guest
 * writes clobber the CPU, pointers, or devices. */
static int soc_ram_overlaps_soc(const LitSoc *soc, const void *ram,
                                uint64_t size) {
    uintptr_t p = (uintptr_t)ram;
    uintptr_t base = (uintptr_t)soc;
    uint64_t span = (uint64_t)sizeof *soc;

    if (p <= base)
        return (uint64_t)(base - p) < size;
    return (uint64_t)(p - base) < span;
}

int lit_soc_attach_ram(LitSoc *soc, void *ram, uint64_t size) {
    if (soc == 0 || ram == 0)
        return LIT_SOC_RAM_BAD_ARG;
    if (size < (uint64_t)LIT_SOC_RAM_SIZE)
        return LIT_SOC_RAM_TOO_SMALL;
    if (size > LIT_SOC_RAM_ATTACH_MAX)
        return LIT_SOC_RAM_TOO_LARGE;
    if (soc_ram_overlaps_soc(soc, ram, size))
        return LIT_SOC_RAM_BAD_ARG;
    if ((size & (LIT_SOC_RAM_ATTACH_ALIGN - 1u)) != 0
        || ((uintptr_t)ram & (uintptr_t)(LIT_SOC_RAM_ATTACH_ALIGN - 1u))
               != 0)
        return LIT_SOC_RAM_BAD_ALIGN;
    soc_ram_ensure(soc);
    if (soc->ram_ptr != soc->ram)
        return LIT_SOC_RAM_BUSY;
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v) {
        if (!m_attach_memory(lit_soc_cpu(soc, v), ram, size,
                             soc_bus_read, soc_bus_write, soc))
            return LIT_SOC_RAM_BAD_ARG;
    }
    soc->ram_ptr = (uint8_t *)ram;
    soc->ram_size = size;
    return LIT_SOC_RAM_OK;
}

void lit_soc_detach_ram(LitSoc *soc) {
    if (soc == 0)
        return;
    soc->ram_ptr = soc->ram;
    soc->ram_size = (uint64_t)sizeof soc->ram;
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v)
        (void)m_attach_memory(lit_soc_cpu(soc, v), soc->ram_ptr, soc->ram_size,
                              soc_bus_read, soc_bus_write, soc);
}

uint8_t *lit_soc_ram(LitSoc *soc) {
    if (soc == 0)
        return 0;
    return soc->ram_ptr != 0 ? soc->ram_ptr : soc->ram;
}

uint64_t lit_soc_ram_size(const LitSoc *soc) {
    if (soc == 0)
        return 0;
    return soc->ram_size != 0 ? soc->ram_size : (uint64_t)sizeof soc->ram;
}

/* How many per-vCPU stack regions fit above the image area.  The native
 * 1 MiB fallback fits three (vCPU 0..2); a 64 MiB or 8 GiB attached pool
 * fits all 128.  The image limit is the bottom of this stack pool. */
static uint32_t soc_stack_vcpus(uint64_t size) {
    uint64_t slots;

    if (size <= LIT_SOC_IMAGE_MIN)
        return 0;
    slots = (size - LIT_SOC_IMAGE_MIN) / LIT_SOC_STACK_VCPU;
    if (slots > LIT_SOC_VCPUS)
        slots = LIT_SOC_VCPUS;
    return (uint32_t)slots;
}

uint64_t lit_soc_image_limit(const LitSoc *soc) {
    uint64_t size = lit_soc_ram_size(soc);
    uint32_t slots = soc_stack_vcpus(size);

    return size - (uint64_t)slots * LIT_SOC_STACK_VCPU;
}

void lit_soc_set_external_bus(
    LitSoc *soc,
    int (*read_fn)(void *ctx, uint64_t addr, int size, uint64_t *out),
    int (*write_fn)(void *ctx, uint64_t addr, int size, uint64_t value),
    void *ctx) {
    if (soc == 0)
        return;
    soc->ext_read = read_fn;
    soc->ext_write = write_fn;
    soc->ext_ctx = ctx;
}

int lit_soc_set_irq_line(LitSoc *soc, int vcpu, int irq, int level) {
    if (soc == 0 || vcpu < 0 || vcpu >= (int)LIT_SOC_VCPUS
        || irq < 0 || irq >= 32)
        return 0;
    gic_set_pending(soc, (uint32_t)vcpu, irq, level != 0);
    return 1;
}

int lit_soc_set_irq_line_v3(LitSoc *soc, int vcpu, int irq, int level) {
    if (soc == 0 || vcpu < 0 || vcpu >= (int)LIT_SOC_VCPUS
        || irq < 0 || irq >= 64)
        return 0;
    if (irq >= 32) {
        if (level)
            soc->gicv3_spi.pending |= 1ull << irq;
        else
            soc->gicv3_spi.pending &= ~(1ull << irq);
        gicv3_refresh_all(soc);
    } else {
        m_gicv3_set_line(lit_soc_cpu(soc, vcpu), irq, level);
    }
    return 1;
}

int lit_soc_attach_disk(LitSoc *soc, void *image, uint64_t size) {
    if (soc == 0)
        return 0;
    if (image == 0 || size == 0) {
        if (image == 0 && size == 0) {
            soc->vio_disk_ptr = 0;
            soc->vio_disk_size = 0;
            return 1;
        }
        return 0;
    }
    if (size < 512u || (size & 511u) != 0)
        return 0;
    soc->vio_disk_ptr = (uint8_t *)image;
    soc->vio_disk_size = size;
    return 1;
}

void lit_soc_detach_disk(LitSoc *soc) {
    if (soc == 0)
        return;
    soc->vio_disk_ptr = 0;
    soc->vio_disk_size = 0;
}

void lit_soc_init(LitSoc *soc) {
    if (soc == 0)
        return;
    memset(soc, 0, sizeof *soc);
    soc_ram_ensure(soc);
    soc->ticks_per_step = 1;
    lit_soc_boot(soc, 0);
}

static void soc_set_stack(M *m, uint64_t ram_size, uint32_t vcpu) {
    uint64_t top = ram_size - (uint64_t)vcpu * LIT_SOC_STACK_VCPU;

    for (int lane = 0; lane < LIT_N; ++lane)
        m->sp[lane] = top - (uint64_t)lane * LIT_SOC_STACK_SIZE;
}

/* PSCI over the SMC/HVC conduit.  Linux calls this early for
 * version/features, secondary CPU bring-up, and system off/reset. */
static int soc_psci(void *ctx, uint32_t fn, uint64_t a1, uint64_t a2,
                    uint64_t a3, uint64_t *ret) {
    LitSoc *soc = (LitSoc *)ctx;
    uint32_t v;

    if (soc == 0 || ret == 0)
        return 0;
    switch (fn) {
    case 0x84000000u:                   /* PSCI_VERSION */
        *ret = 0x00010001ull;
        return 1;
    case 0x8400000Au:                   /* PSCI_FEATURES */
        *ret = 0;
        return 1;
    case 0xC4000003u:                   /* CPU_ON */
        v = (uint32_t)(a1 & 0xFFu);
        if (v >= LIT_SOC_VCPUS || a2 == 0
            || v >= soc_stack_vcpus(soc->ram_size)) {
            *ret = (uint64_t)(int64_t)-2;   /* INVALID_PARAMETERS */
            return 1;
        }
        if (lit_soc_hart_running(soc, (int)v)) {
            *ret = (uint64_t)(int64_t)-4;   /* ALREADY_ON */
            return 1;
        }
        lit_soc_start_hart(soc, (int)v, a2);
        for (int lane = 0; lane < LIT_N; ++lane)
            m_set_reg(lit_soc_cpu(soc, (int)v), lane, 0, a3);
        *ret = 0;
        return 1;
    case 0xC4000004u:                   /* AFFINITY_INFO */
        v = (uint32_t)(a1 & 0xFFu);
        if (v >= LIT_SOC_VCPUS) {
            *ret = (uint64_t)(int64_t)-2;
            return 1;
        }
        *ret = lit_soc_hart_running(soc, (int)v) ? 0u : 1u;
        return 1;
    case 0x84000008u:                   /* SYSTEM_OFF */
    case 0x84000009u:                   /* SYSTEM_RESET */
        soc_poweroff(soc, 0);
        *ret = 0;
        return 1;
    case 0x84000005u:                   /* MIGRATE */
    case 0x84000006u:                   /* MIGRATE_INFO_TYPE */
        *ret = 0;
        return 1;
    default:
        *ret = (uint64_t)(int64_t)-1;   /* NOT_SUPPORTED */
        return 1;
    }
}

static void soc_boot_mode(LitSoc *soc, uint64_t entry, int use_linux) {
    uint32_t step;

    if (soc == 0)
        return;
    soc_ram_ensure(soc);
    step = soc->ticks_per_step ? soc->ticks_per_step : 1u;

    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v) {
        M *m = lit_soc_cpu(soc, v);

        m_clear(m);
        m_set_linux_mode(m, use_linux);
        m_set_psci(m, soc, soc_psci);
        m->gicv3_spi = &soc->gicv3_spi;
        for (int lane = 0; lane < LIT_N; ++lane)
            m->lane_id[lane] = (uint64_t)lane;
        (void)m_attach_memory(m, soc->ram_ptr, soc->ram_size,
                              soc_bus_read, soc_bus_write, soc);
        m_graph_init(m);
        for (int c = 0; c < LIT_N; ++c)
            m_graph_set_edge(m, c, (uint32_t)c, 1);
        /* Canonical start state per vCPU: a single 1 in slot 0.  Native
         * guests keep it in x0; Linux guests keep x0..x3 free and the
         * graph advances in its shadow slots. */
        if (use_linux)
            m->g_v[0] = 1;
        else
            m->x[0][LIT_GRAPH_V] = 1;
        m_set_vcpu_id(m, (uint32_t)v);
        if (v == 0) {
            soc_set_stack(m, soc->ram_size, 0);
            m_vcpu_start(m, entry);
        } else {
            m_vcpu_stop(m);
        }
    }
    soc->hart_entry[0] = entry;

    soc->ticks = 0;
    soc->ticks_per_step = step;
    soc->timer_compare = 0;
    soc->timer_ctrl = 0;
    soc->timer_line = 0;
    soc->gicd_ctlr = 0;
    memset(&soc->gicv3_spi, 0, sizeof soc->gicv3_spi);
    memset(soc->gicc_ctlr, 0, sizeof soc->gicc_ctlr);
    memset(soc->gicc_pmr, 0, sizeof soc->gicc_pmr);
    memset(soc->gic_enabled, 0, sizeof soc->gic_enabled);
    memset(soc->gic_pending, 0, sizeof soc->gic_pending);
    memset(soc->gic_active, 0, sizeof soc->gic_active);
    memset(soc->gic_group, 0, sizeof soc->gic_group);
    memset(soc->gic_config, 0, sizeof soc->gic_config);
    memset(soc->gic_priority, 0, sizeof soc->gic_priority);
    soc->bus_vcpu = 0;
    soc->vio_status = 0;
    soc->vio_int_status = 0;
    soc->vio_queue_sel = 0;
    memset(soc->vio_q, 0, sizeof soc->vio_q);
    soc->vio_driver_features = 0;
    soc->vio_dev_feat_sel = 0;
    soc->vio_drv_feat_sel = 0;
    m_set_irq(lit_soc_cpu(soc, 0), 0);
    soc->tx_head = 0;
    soc->tx_tail = 0;
    soc->tx_overflow = 0;
    soc->rx_head = 0;
    soc->rx_tail = 0;
    soc->exit_code = 0;
    soc->powered_off = 0;
    memset(soc->hart_entry, 0, sizeof soc->hart_entry);
    soc->hart_entry[0] = entry;
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v)
        m_timer_tick(lit_soc_cpu(soc, v), soc->ticks);
}

void lit_soc_boot(LitSoc *soc, uint64_t entry) {
    soc_boot_mode(soc, entry, 0);
}

void lit_soc_boot_linux(LitSoc *soc, uint64_t entry) {
    soc_boot_mode(soc, entry, 1);
}

int lit_soc_load(LitSoc *soc, uint64_t addr, const void *data, uint64_t size) {
    uint64_t ram_size;
    uint8_t *ram;

    if (soc == 0 || (data == 0 && size != 0))
        return 0;
    ram_size = lit_soc_ram_size(soc);
    ram = lit_soc_ram(soc);
    if (addr > ram_size || size > ram_size - addr)
        return 0;
    if (size == 0)
        return 1;
    memcpy(ram + (size_t)addr, data, (size_t)size);
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v)
        lit_soc_cpu(soc, v)->icache_valid = 0;
    return 1;
}

int lit_soc_load_words(LitSoc *soc, uint64_t addr,
                      const uint32_t *words, int n) {
    uint64_t ram_size;
    uint8_t *ram;

    if (soc == 0 || n < 0 || (n > 0 && words == 0))
        return 0;
    ram_size = lit_soc_ram_size(soc);
    ram = lit_soc_ram(soc);
    if (addr > ram_size || (uint64_t)n * 4u > ram_size - addr)
        return 0;
    for (int i = 0; i < n; ++i)
        store_le(ram + (size_t)addr + (size_t)i * 4u, 4, words[i]);
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v)
        lit_soc_cpu(soc, v)->icache_valid = 0;
    return 1;
}

/* ELF64 constants, kept local so the library does not need <elf.h>
 * (which macOS does not ship) or a platform-specific dependency. */
#define ELF_EHDR_SIZE 64u
#define ELF_PHDR_SIZE 56u
#define ELF_TYPE_EXEC 2u
#define ELF_MACH_AARCH64 183u
#define ELF_PT_LOAD 1u

/* Classify one program header: 1 is a valid PT_LOAD, -1 is a header that
 * is not PT_LOAD, and 0 is a malformed PT_LOAD.  The bounds are checked
 * against both the image file and the board's active image limit. */
static int elf_segment(uint64_t size, const uint8_t *ph,
                       uint64_t image_limit, uint64_t *off,
                       uint64_t *vaddr, uint64_t *filesz, uint64_t *memsz) {
    if (get_le32(ph) != ELF_PT_LOAD)
        return -1;
    *off = get_le64(ph + 8);
    *vaddr = get_le64(ph + 16);
    *filesz = get_le64(ph + 32);
    *memsz = get_le64(ph + 40);
    if (*filesz > *memsz)
        return 0;
    if (*off > size || *filesz > size - *off)
        return 0;
    if (*vaddr >= image_limit || *memsz > image_limit - *vaddr)
        return 0;
    return 1;
}

int lit_soc_load_elf(LitSoc *soc, const void *image, uint64_t size,
                    uint64_t *entry_out) {
    const uint8_t *p = (const uint8_t *)image;
    uint64_t phoff;
    uint64_t entry;
    uint64_t image_limit;
    uint8_t *ram;
    uint32_t segments = 0;
    uint16_t phnum;
    uint16_t phentsize;

    if (soc == 0 || p == 0 || size < ELF_EHDR_SIZE)
        return 0;
    image_limit = lit_soc_image_limit(soc);
    ram = lit_soc_ram(soc);
    if (p[0] != 0x7Fu || p[1] != 'E' || p[2] != 'L' || p[3] != 'F')
        return 0;
    if (p[4] != 2u)                          /* ELFCLASS64 */
        return 0;
    if (p[5] != 1u)                          /* ELFDATA2LSB */
        return 0;
    if (p[6] != 1u)                          /* EV_CURRENT */
        return 0;
    if (get_le16(p + 16) != ELF_TYPE_EXEC)
        return 0;
    if (get_le16(p + 18) != ELF_MACH_AARCH64)
        return 0;
    if (get_le32(p + 20) != 1u)              /* e_version */
        return 0;
    if (get_le16(p + 52) != ELF_EHDR_SIZE)   /* e_ehsize */
        return 0;
    phentsize = get_le16(p + 54);
    phnum = get_le16(p + 56);
    phoff = get_le64(p + 32);
    if (phentsize != ELF_PHDR_SIZE)
        return 0;
    if (phoff > size || (uint64_t)phnum > (size - phoff) / ELF_PHDR_SIZE)
        return 0;

    entry = get_le64(p + 24);
    if (entry >= image_limit || (entry & 3u) != 0)
        return 0;

    /* Validate every segment before touching RAM, so a rejected image
     * leaves the machine exactly as it was. */
    for (uint32_t i = 0; i < phnum; ++i) {
        const uint8_t *ph = p + phoff + (uint64_t)i * ELF_PHDR_SIZE;
        uint64_t off, vaddr, filesz, memsz;
        int kind = elf_segment(size, ph, image_limit,
                               &off, &vaddr, &filesz, &memsz);

        if (kind < 0)
            continue;
        if (kind == 0)
            return 0;
        ++segments;
    }
    if (segments == 0)
        return 0;

    for (uint32_t i = 0; i < phnum; ++i) {
        const uint8_t *ph = p + phoff + (uint64_t)i * ELF_PHDR_SIZE;
        uint64_t off, vaddr, filesz, memsz;

        if (elf_segment(size, ph, image_limit,
                        &off, &vaddr, &filesz, &memsz) != 1)
            continue;
        if (memsz != 0) {
            memset(ram + vaddr, 0, (size_t)memsz);
            if (filesz != 0)
                memcpy(ram + vaddr, p + off, (size_t)filesz);
        }
    }
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v)
        lit_soc_cpu(soc, v)->icache_valid = 0;
    if (entry_out != 0)
        *entry_out = entry;
    return 1;
}

static int soc_all_done(const LitSoc *soc) {
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v) {
        if (!m_done(lit_soc_cpu_const(soc, v)))
            return 0;
    }
    return 1;
}

int lit_soc_cycle_begin(LitSoc *soc) {
    int active = 0;

    if (soc == 0)
        return 0;
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v) {
        if (m_cycle_begin(lit_soc_cpu(soc, v)))
            ++active;
    }
    return active != 0;
}

void lit_soc_cycle_step(LitSoc *soc, int vcpu) {
    M *m;

    if (soc == 0 || vcpu < 0 || vcpu >= (int)LIT_SOC_VCPUS)
        return;
    m = lit_soc_cpu(soc, vcpu);
    soc->bus_vcpu = (uint32_t)vcpu;
    m_cycle_step(m);
    soc->bus_vcpu = 0;
}

uint64_t lit_soc_cycle_commit(LitSoc *soc) {
    uint64_t dist = 0;

    if (soc == 0)
        return 0;
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v)
        dist += m_cycle_commit(lit_soc_cpu(soc, v));
    soc->ticks += soc->ticks_per_step;
    for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v)
        m_timer_tick(lit_soc_cpu(soc, v), soc->ticks);
    timer_update(soc);
    for (int v = 1; v < (int)LIT_SOC_VCPUS; ++v)
        gic_set_pending(soc, (uint32_t)v, LIT_SOC_GIC_IRQ_TIMER,
                        m_timer_level(lit_soc_cpu(soc, v)));
    return dist;
}

int lit_soc_run(LitSoc *soc, uint64_t max_steps) {
    uint64_t n = 0;

    if (soc == 0)
        return LIT_SOC_RUN_HALTED;
    while (n < max_steps && !soc->powered_off && !soc_all_done(soc)) {
        if (!lit_soc_cycle_begin(soc))
            break;
        for (int v = 0; v < (int)LIT_SOC_VCPUS; ++v)
            lit_soc_cycle_step(soc, v);
        (void)lit_soc_cycle_commit(soc);
        ++n;
    }
    if (soc->powered_off)
        return LIT_SOC_RUN_EXITED;
    if (soc_all_done(soc))
        return LIT_SOC_RUN_HALTED;
    return LIT_SOC_RUN_LIMIT;
}

int lit_soc_powered_off(const LitSoc *soc) {
    return soc ? soc->powered_off : 1;
}

uint32_t lit_soc_exit_code(const LitSoc *soc) {
    return soc ? soc->exit_code : 0;
}

uint64_t lit_soc_ticks(const LitSoc *soc) {
    return soc ? soc->ticks : 0;
}

/* "hart" is a vCPU index; vCPU v is one 128-lane M. */
void lit_soc_start_hart(LitSoc *soc, int hart, uint64_t entry) {
    M *m;

    if (soc == 0 || hart < 0 || hart >= (int)LIT_SOC_VCPUS
        || soc->powered_off)
        return;
    m = lit_soc_cpu(soc, hart);
    if (entry == 0) {
        m_vcpu_stop(m);
        soc->hart_entry[hart] = 0;
        return;
    }
    if (hart >= (int)soc_stack_vcpus(soc->ram_size))
        return;                         /* no stack region for this vCPU */
    soc_set_stack(m, soc->ram_size, (uint32_t)hart);
    m_vcpu_start(m, entry);
    soc->hart_entry[hart] = entry;
}

void lit_soc_stop_hart(LitSoc *soc, int hart) {
    if (soc == 0 || hart < 0 || hart >= (int)LIT_SOC_VCPUS)
        return;
    m_vcpu_stop(lit_soc_cpu(soc, hart));
    soc->hart_entry[hart] = 0;
}

uint64_t lit_soc_hart_entry(const LitSoc *soc, int hart) {
    if (soc == 0 || hart < 0 || hart >= (int)LIT_SOC_VCPUS)
        return 0;
    return soc->hart_entry[hart];
}

uint64_t lit_soc_hart_pc(const LitSoc *soc, int hart) {
    const M *m;

    if (soc == 0 || hart < 0 || hart >= (int)LIT_SOC_VCPUS)
        return 0;
    m = lit_soc_cpu_const(soc, hart);
    return m->pc;
}

int lit_soc_hart_running(const LitSoc *soc, int hart) {
    const M *m;

    if (soc == 0 || hart < 0 || hart >= (int)LIT_SOC_VCPUS)
        return 0;
    m = lit_soc_cpu_const(soc, hart);
    return m_vcpu_running(m);
}

uint32_t lit_soc_console_available(const LitSoc *soc) {
    return soc ? tx_used(soc) : 0;
}

uint64_t lit_soc_console_read(LitSoc *soc, void *buf, uint64_t cap) {
    uint8_t *p = (uint8_t *)buf;
    uint64_t k = 0;

    if (soc == 0 || buf == 0)
        return 0;
    while (k < cap && soc->tx_tail != soc->tx_head) {
        p[k++] = soc->tx[soc->tx_tail & TX_MASK];
        soc->tx_tail++;
    }
    return k;
}

int lit_soc_console_inject(LitSoc *soc, uint8_t byte) {
    if (soc == 0 || rx_used(soc) == LIT_SOC_UART_RX_CAP)
        return 0;
    soc->rx[soc->rx_head & RX_MASK] = byte;
    soc->rx_head++;
    return 1;
}

int lit_soc_uart_tx_overflow(const LitSoc *soc) {
    return soc ? soc->tx_overflow : 0;
}
