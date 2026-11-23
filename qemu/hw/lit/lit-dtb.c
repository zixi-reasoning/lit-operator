/*
 * LIT flattened device tree for the lit-soc machine.
 *
 * The LIT CPU model does not generate a device tree itself; the board
 * does, because the tree describes the board's UART, GIC, timer, PSCI
 * conduit, memory, and QEMU virtio-mmio transports.  The result is a
 * normal FDT blob that a stock arm64 Linux Image can consume.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/lit/lit-dtb.h"
#include "model/lit_mmio.h"

#include <string.h>

#define FDT_BEGIN_NODE 1u
#define FDT_END_NODE   2u
#define FDT_PROP       3u
#define FDT_END        9u

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
} FdtBlob;

static void put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void blob_align(FdtBlob *b) {
    while ((b->len & 3u) != 0)
        b->buf[b->len++] = 0;
}

static void blob_u32(FdtBlob *b, uint32_t v) {
    if (b->len + 4 > b->cap)
        return;
    put_u32(b->buf + b->len, v);
    b->len += 4;
}

static void blob_data(FdtBlob *b, const void *data, size_t n) {
    if (b->len + n > b->cap)
        return;
    memcpy(b->buf + b->len, data, n);
    b->len += n;
}

static uint32_t string_off(FdtBlob *strings, const char *name) {
    size_t start = strings->len;
    size_t n = strlen(name) + 1;

    blob_data(strings, name, n);
    return (uint32_t)start;
}

static void begin_node(FdtBlob *s, const char *name) {
    blob_align(s);
    blob_u32(s, FDT_BEGIN_NODE);
    blob_data(s, name, strlen(name) + 1);
}

static void end_node(FdtBlob *s) {
    blob_align(s);
    blob_u32(s, FDT_END_NODE);
}

static void prop_raw(FdtBlob *s, FdtBlob *str, const char *name,
                     const void *data, size_t n) {
    uint32_t off = string_off(str, name);

    blob_align(s);
    blob_u32(s, FDT_PROP);
    blob_u32(s, (uint32_t)n);
    blob_u32(s, off);
    blob_data(s, data, n);
}

static void prop_u32(FdtBlob *s, FdtBlob *str, const char *name,
                     uint32_t v) {
    uint8_t d[4];

    put_u32(d, v);
    prop_raw(s, str, name, d, sizeof d);
}

static void prop_cells(FdtBlob *s, FdtBlob *str, const char *name,
                       const uint32_t *cells, size_t n) {
    uint8_t d[64];

    if (n * 4 > sizeof d)
        return;
    for (size_t i = 0; i < n; ++i)
        put_u32(d + i * 4, cells[i]);
    prop_raw(s, str, name, d, n * 4);
}

static void prop_str(FdtBlob *s, FdtBlob *str, const char *name,
                     const char *value) {
    prop_raw(s, str, name, value, strlen(value) + 1);
}

static void prop_empty(FdtBlob *s, FdtBlob *str, const char *name) {
    prop_raw(s, str, name, NULL, 0);
}

static void reg64(FdtBlob *s, FdtBlob *str, const char *name,
                  uint64_t base, uint64_t size) {
    uint32_t c[4] = {
        (uint32_t)(base >> 32), (uint32_t)base,
        (uint32_t)(size >> 32), (uint32_t)size,
    };

    prop_cells(s, str, name, c, 4);
}

static void node_virtio(FdtBlob *s, FdtBlob *str, unsigned i) {
    char name[32];
    uint32_t irq[3] = { 0u, i, 4u };     /* SPI i -> GIC ID 32+i */

    snprintf(name, sizeof name, "virtio_mmio@%llx",
             (unsigned long long)(LIT_SOC_QEMU_VIRTIO_BASE +
                                  (uint64_t)i * LIT_SOC_DEVICE_WINDOW));
    begin_node(s, name);
    prop_str(s, str, "compatible", "virtio,mmio");
    reg64(s, str, "reg", LIT_SOC_QEMU_VIRTIO_BASE +
                        (uint64_t)i * LIT_SOC_DEVICE_WINDOW,
          LIT_SOC_DEVICE_WINDOW);
    prop_cells(s, str, "interrupts", irq, 3);
    prop_empty(s, str, "dma-coherent");
    end_node(s);
}

uint64_t lit_dtb_build(void *buffer, size_t cap, uint64_t ram_size,
                       const char *cmdline,
                       uint64_t initrd_start, uint64_t initrd_end) {
    static uint8_t struct_buf[32768];
    static uint8_t string_buf[8192];
    FdtBlob s = { struct_buf, 0, sizeof struct_buf };
    FdtBlob str = { string_buf, 0, sizeof string_buf };
    FdtBlob out;
    uint64_t total;
    uint64_t off_struct = 56;
    uint64_t off_strings;
    uint32_t cells[4];
    uint8_t *p;

    if (buffer == NULL || cap < 128)
        return 0;

    begin_node(&s, "");
    prop_str(&s, &str, "compatible", "lit,lit-soc");
    prop_str(&s, &str, "model", "LIT 128-vCPU robot-group SoC");
    prop_u32(&s, &str, "#address-cells", 2);
    prop_u32(&s, &str, "#size-cells", 2);
    prop_u32(&s, &str, "interrupt-parent", 1);

    begin_node(&s, "chosen");
    prop_str(&s, &str, "bootargs",
             cmdline != NULL ? cmdline :
             "console=ttyS0 earlycon=uart,mmio,0x200009000 "
             "root=/dev/vda rw");
    prop_str(&s, &str, "stdout-path", "/serial@200009000");
    if (initrd_start != 0 && initrd_end > initrd_start) {
        uint32_t ir[4] = {
            (uint32_t)(initrd_start >> 32), (uint32_t)initrd_start,
            (uint32_t)(initrd_end >> 32), (uint32_t)initrd_end,
        };
        prop_cells(&s, &str, "linux,initrd-start", ir, 2);
        prop_cells(&s, &str, "linux,initrd-end", ir + 2, 2);
    }
    end_node(&s);

    begin_node(&s, "memory@0");
    prop_str(&s, &str, "device_type", "memory");
    cells[0] = 0;
    cells[1] = 0;
    cells[2] = (uint32_t)(ram_size >> 32);
    cells[3] = (uint32_t)ram_size;
    prop_cells(&s, &str, "reg", cells, 4);
    end_node(&s);

    begin_node(&s, "cpus");
    prop_u32(&s, &str, "#address-cells", 1);
    prop_u32(&s, &str, "#size-cells", 0);
    for (unsigned i = 0; i < LIT_SOC_VCPUS; ++i) {
        char cpu_name[24];

        snprintf(cpu_name, sizeof cpu_name, "cpu@%x", i);
        begin_node(&s, cpu_name);
        prop_str(&s, &str, "device_type", "cpu");
        prop_str(&s, &str, "compatible", "arm,armv8");
        prop_str(&s, &str, "enable-method", "psci");
        prop_u32(&s, &str, "reg", i);
        end_node(&s);
    }
    end_node(&s);

    begin_node(&s, "psci");
    prop_str(&s, &str, "compatible", "arm,psci-0.2");
    prop_str(&s, &str, "method", "smc");
    end_node(&s);

    begin_node(&s, "interrupt-controller@200020000");
    prop_str(&s, &str, "compatible", "arm,gic-v3");
    prop_u32(&s, &str, "phandle", 1);
    prop_empty(&s, &str, "interrupt-controller");
    prop_u32(&s, &str, "#interrupt-cells", 3);
    {
        uint32_t gic[8] = {
            (uint32_t)(LIT_SOC_GICV3D_BASE >> 32),
            (uint32_t)LIT_SOC_GICV3D_BASE,
            0, 0x10000,
            (uint32_t)(LIT_SOC_GICV3R_BASE >> 32),
            (uint32_t)LIT_SOC_GICV3R_BASE,
            (uint32_t)(LIT_SOC_GICV3R_WINDOW >> 32),
            (uint32_t)LIT_SOC_GICV3R_WINDOW,
        };
        uint32_t maint[3] = { 1, 9, 4 };

        prop_cells(&s, &str, "reg", gic, 8);
        prop_cells(&s, &str, "interrupts", maint, 3);
        prop_u32(&s, &str, "#redistributor-regions", 1);
    }
    end_node(&s);

    begin_node(&s, "timer");
    prop_str(&s, &str, "compatible", "arm,armv8-timer");
    {
        uint32_t timer_irqs[12] = {
            1, 13, 4, 1, 14, 4, 1, 11, 4, 1, 10, 4,
        };
        prop_cells(&s, &str, "interrupts", timer_irqs, 12);
    }
    prop_empty(&s, &str, "always-on");
    end_node(&s);

    begin_node(&s, "serial@200009000");
    prop_str(&s, &str, "compatible", "ns16550a");
    reg64(&s, &str, "reg", LIT_SOC_UART16550_BASE, 0x1000);
    prop_u32(&s, &str, "clock-frequency", 1000000);
    prop_u32(&s, &str, "reg-shift", 0);
    prop_u32(&s, &str, "reg-io-width", 1);
    end_node(&s);

    for (unsigned i = 0; i < LIT_SOC_QEMU_VIRTIO_NUM; ++i)
        node_virtio(&s, &str, i);

    blob_align(&s);
    blob_u32(&s, FDT_END);
    blob_align(&str);

    off_strings = off_struct + s.len;
    total = off_strings + str.len;
    if (total > cap)
        return 0;

    out.buf = buffer;
    out.len = 0;
    out.cap = cap;
    memset(buffer, 0, 56);
    p = buffer;
    put_u32(p + 0, 0xD00DFEEDu);
    put_u32(p + 4, (uint32_t)total);
    put_u32(p + 8, (uint32_t)off_struct);
    put_u32(p + 12, (uint32_t)off_strings);
    put_u32(p + 16, 40);                 /* off_mem_rsvmap */
    put_u32(p + 20, 17);                 /* version */
    put_u32(p + 24, 16);                 /* last_comp_version */
    put_u32(p + 28, 0);                  /* boot_cpuid_phys */
    put_u32(p + 32, (uint32_t)str.len);
    put_u32(p + 36, (uint32_t)s.len);
    memcpy(buffer + off_struct, s.buf, s.len);
    memcpy(buffer + off_strings, str.buf, str.len);
    return total;
}
