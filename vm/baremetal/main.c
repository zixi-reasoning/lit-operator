/* LIT SoC bare-metal bring-up.
 *
 * Milestone 1: GRUB -> multiboot2 -> long mode -> serial -> memory map
 * -> the real LIT original layer running its V/F graph on bare metal.
 *
 * There is deliberately no commodity x86 execution backend yet.  The
 * QEMU tree provides that with TCG; a bare-metal VMM needs its own
 * virtualisation or interpreter layer, which is the next milestone.
 */

#include <stddef.h>
#include <stdint.h>

#include "lit_original.h"

#define COM1 0x3f8
#define VGA_TEXT ((volatile uint16_t *)0xb8000)
#define VGA_COLS 80
#define VGA_ROWS 25
#define VGA_ATTR 0x0f

static unsigned vga_row;
static unsigned vga_col;

static void vga_clear(void)
{
    for (unsigned i = 0; i < VGA_COLS * VGA_ROWS; ++i)
        VGA_TEXT[i] = (uint16_t)(VGA_ATTR << 8) | ' ';
    vga_row = 0;
    vga_col = 0;
}

static void vga_putc(char c)
{
    if (c == '\n') {
        vga_col = 0;
        vga_row++;
    } else if (c == '\r') {
        vga_col = 0;
    } else {
        VGA_TEXT[vga_row * VGA_COLS + vga_col] =
            (uint16_t)(VGA_ATTR << 8) | (uint8_t)c;
        if (++vga_col == VGA_COLS) {
            vga_col = 0;
            vga_row++;
        }
    }
    if (vga_row == VGA_ROWS) {
        for (unsigned i = 0; i < (VGA_ROWS - 1) * VGA_COLS; ++i)
            VGA_TEXT[i] = VGA_TEXT[i + VGA_COLS];
        for (unsigned i = 0; i < VGA_COLS; ++i)
            VGA_TEXT[(VGA_ROWS - 1) * VGA_COLS + i] = ' ';
        vga_row = VGA_ROWS - 1;
    }
}

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static void serial_init(void)
{
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x80);       /* DLAB */
    outb(COM1 + 0, 0x01);       /* 115200 baud */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);       /* 8N1 */
    outb(COM1 + 2, 0xc7);
    outb(COM1 + 4, 0x0b);
}

static void serial_putc(char c)
{
    while ((inb(COM1 + 5) & 0x20) == 0)
        ;
    outb(COM1, (uint8_t)c);
    vga_putc(c);
}

static void serial_puts(const char *s)
{
    while (*s)
        serial_putc(*s++);
}

static void serial_hex64(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    serial_puts("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
        serial_putc(digits[(value >> shift) & 0xf]);
}

static void serial_dec64(uint64_t value)
{
    char buf[21];
    int i = 0;

    if (value == 0) {
        serial_putc('0');
        return;
    }
    while (value != 0) {
        buf[i++] = (char)('0' + value % 10);
        value /= 10;
    }
    while (i > 0)
        serial_putc(buf[--i]);
}

/* Freestanding compiler support. */
void *memset(void *dst, int value, size_t len)
{
    unsigned char *p = dst;
    while (len--)
        *p++ = (unsigned char)value;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t len)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    while (len--)
        *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t len)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    if (d < s) {
        while (len--)
            *d++ = *s++;
    } else {
        d += len;
        s += len;
        while (len--)
            *--d = *--s;
    }
    return dst;
}

struct mb2_tag {
    uint32_t type;
    uint32_t size;
};

struct mb2_info {
    uint32_t total_size;
    uint32_t reserved;
};

struct mb2_mmap_tag {
    uint32_t type;
    uint32_t size;
    uint32_t entry_size;
    uint32_t entry_version;
};

struct mb2_mmap_entry {
    uint64_t addr;
    uint64_t len;
    uint32_t type;
    uint32_t reserved;
};

static const char *mmap_type_name(uint32_t type)
{
    switch (type) {
    case 1: return "RAM";
    case 2: return "reserved";
    case 3: return "ACPI-reclaimable";
    case 4: return "ACPI-NVS";
    case 5: return "bad";
    default: return "unknown";
    }
}

static void print_memory_map(uint32_t mb_info_phys)
{
    const struct mb2_info *info = (const struct mb2_info *)(uintptr_t)mb_info_phys;
    const uint8_t *p = (const uint8_t *)info + 8;
    const uint8_t *end = (const uint8_t *)info + info->total_size;
    unsigned entries = 0;
    unsigned ram_entries = 0;
    uint64_t ram_bytes = 0;

    while (p + sizeof(struct mb2_tag) <= end) {
        const struct mb2_tag *tag = (const struct mb2_tag *)p;
        if (tag->type == 0)
            break;
        if (tag->type == 6) {
            const struct mb2_mmap_tag *mmap = (const struct mb2_mmap_tag *)p;
            const uint8_t *e = p + 16;
            const uint8_t *e_end = p + mmap->size;
            serial_puts("  mmap entry_size=");
            serial_dec64(mmap->entry_size);
            serial_puts("\n");
            while (e + mmap->entry_size <= e_end) {
                const struct mb2_mmap_entry *entry =
                    (const struct mb2_mmap_entry *)e;
                serial_puts("    ");
                serial_puts(mmap_type_name(entry->type));
                serial_puts(" addr=");
                serial_hex64(entry->addr);
                serial_puts(" len=");
                serial_hex64(entry->len);
                serial_puts("\n");
                entries++;
                if (entry->type == 1) {
                    ram_entries++;
                    ram_bytes += entry->len;
                }
                e += mmap->entry_size;
            }
        }
        p += (tag->size + 7u) & ~7u;
    }
    serial_puts("  memory entries=");
    serial_dec64(entries);
    serial_puts(" ram_entries=");
    serial_dec64(ram_entries);
    serial_puts(" ram_bytes=");
    serial_dec64(ram_bytes);
    serial_puts("\n");
}

static LitCluster clusters[LIT_N];
static uint64_t g_v[LIT_N];
static uint64_t g_src[LIT_N];
static uint64_t g_gain[LIT_N];
static uint64_t g_weight[LIT_N];
static uint64_t old_v[LIT_N];
static uint64_t next_v[LIT_N];
static uint32_t old_w[LIT_N];
static LitOriginal lit;

static void issue_noop(void *ctx)
{
    (void)ctx;
    /* Milestone 1: no commodity x86 backend.  The graph still commits. */
}

static void run_lit_graph(void)
{
    LitOriginalConfig cfg = {
        .cluster_count = LIT_N,
        .cluster = clusters,
        .g_v = g_v,
        .g_src = g_src,
        .g_gain = g_gain,
        .g_weight = g_weight,
        .old_v = old_v,
        .next_v = next_v,
        .old_w = old_w,
    };

    if (!lit_original_init(&lit, &cfg, NULL, NULL)) {
        serial_puts("LIT: init failed\n");
        return;
    }
    lit_original_graph_init(&lit);

    for (int i = 0; i < LIT_N; ++i) {
        clusters[i].r[LIT_GRAPH_V] = (uint64_t)(i + 1);
        clusters[i].r[LIT_GRAPH_WEIGHT] = 1;
    }
    for (int i = 0; i < LIT_N; ++i) {
        if (!lit_original_set_edge(&lit, i, (uint32_t)((i + 1) % LIT_N), 1))
            serial_puts("LIT: set_edge failed\n");
    }

    serial_puts("LIT: 32 clusters, V/F graph on bare metal\n");
    for (int cycle = 1; cycle <= 10000; ++cycle) {
        uint64_t d = lit_original_step(&lit, issue_noop, NULL);
        if ((cycle % 1000) == 0) {
            serial_puts("LIT: cycle=");
            serial_dec64((uint64_t)cycle);
            serial_puts(" distance=");
            serial_dec64(d);
            serial_puts(" V[0]=");
            serial_hex64(clusters[0].r[LIT_GRAPH_V]);
            serial_puts("\n");
        }
    }
    serial_puts("LIT: graph milestone complete; no x86 backend yet\n");
}

void lit_main(uint32_t mb_info_phys)
{
    vga_clear();
    serial_init();
    serial_puts("\n");
    serial_puts("LIT SoC bare metal (multiboot2, long mode)\n");
    serial_puts("  mb_info=");
    serial_hex64(mb_info_phys);
    serial_puts("\n");

    if (mb_info_phys != 0)
        print_memory_map(mb_info_phys);
    else
        serial_puts("LIT: no multiboot2 information\n");

    run_lit_graph();
    serial_puts("LIT: halted\n");
    for (;;)
        __asm__ volatile("hlt");
}
