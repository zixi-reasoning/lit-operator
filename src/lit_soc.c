/* lit_soc.c - the bare-metal SoC wrapper around the 128-core CPU.
 *
 * The CPU is src/lit.c.  This file adds only what sits outside it
 * on a real board: flat RAM, an MMIO bus, a UART, a cycle timer, hart
 * start/stop registers, a poweroff port, and a read-only identity block.
 * Nothing here allocates memory or performs host I/O: the host loads an
 * image, calls lit_soc_run(), and drains the UART ring itself.
 *
 * The LIT graph is part of the CPU, so there is no graph device.
 * Boot installs the identity map (src=i, gain=1, weight=1); x0..x3 stay
 * reserved and the graph transition runs on every machine cycle. */

#include "lit_soc.h"

#include <string.h>

#define TX_MASK (LIT_SOC_UART_TX_CAP - 1u)
#define RX_MASK (LIT_SOC_UART_RX_CAP - 1u)
#define UART_WINDOW  ((uint64_t)LIT_SOC_DEVICE_WINDOW)
#define TIMER_WINDOW ((uint64_t)LIT_SOC_DEVICE_WINDOW)
#define HART_WINDOW  ((uint64_t)LIT_SOC_DEVICE_WINDOW)
#define EXIT_WINDOW  ((uint64_t)LIT_SOC_DEVICE_WINDOW)
#define SYSCON_WINDOW ((uint64_t)LIT_SOC_DEVICE_WINDOW)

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
    return 0;
}

static int timer_write(LitSoc *soc, uint64_t off, int size, uint64_t value) {
    if ((off & (uint64_t)(size - 1)) != 0)
        return 0;
    if (size == 4 && off == LIT_SOC_TIMER_STEP) {
        soc->ticks_per_step = (uint32_t)value;
        return 1;
    }
    /* The timer is otherwise read-only; ignore stray writes. */
    if (off + (uint64_t)size <= TIMER_WINDOW)
        return 1;
    return 0;
}

static int hart_read(LitSoc *soc, uint64_t off, int size, uint64_t *out) {
    if (size != 4 || (off & 3u) != 0 || off >= LIT_SOC_HART_WORDS * 4u)
        return 0;
    *out = soc->hart_entry[off / 4u];
    return 1;
}

static int hart_write(LitSoc *soc, uint64_t off, int size, uint64_t value) {
    if (size != 4 || (off & 3u) != 0 || off >= LIT_SOC_HART_WORDS * 4u)
        return 0;
    if (value == 0)
        lit_soc_stop_hart(soc, (int)(off / 4u));
    else
        lit_soc_start_hart(soc, (int)(off / 4u), (uint32_t)value);
    return 1;
}

static int syscon_read(uint64_t off, int size, uint64_t *out) {
    uint32_t v;

    if (size != 4)
        return 0;
    switch (off) {
    case LIT_SOC_SYSCON_MAGIC:   v = LIT_SOC_MAGIC; break;
    case LIT_SOC_SYSCON_HARTS:   v = LIT_N; break;
    case LIT_SOC_SYSCON_RAM:     v = LIT_SOC_RAM_SIZE; break;
    case LIT_SOC_SYSCON_VERSION: v = LIT_SOC_VERSION; break;
    case LIT_SOC_SYSCON_LIMIT:   v = LIT_SOC_IMAGE_LIMIT; break;
    case LIT_SOC_SYSCON_HZ:      v = LIT_SOC_TIMEBASE_HZ; break;
    default: return 0;
    }
    *out = v;
    return 1;
}

static void soc_poweroff(LitSoc *soc, uint32_t code) {
    soc->exit_code = code;
    soc->powered_off = 1;
    for (int c = 0; c < LIT_N; ++c)
        m_core_stop(&soc->cpu, c);
    soc->cpu.done = 1;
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
        return syscon_read(addr - LIT_SOC_SYSCON_BASE, size, out);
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
    return 0;
}

void lit_soc_init(LitSoc *soc) {
    if (soc == 0)
        return;
    memset(soc, 0, sizeof *soc);
    soc->ticks_per_step = 1;
    lit_soc_boot(soc, 0);
}

void lit_soc_boot(LitSoc *soc, uint32_t entry) {
    M *m;
    uint32_t step;

    if (soc == 0)
        return;
    step = soc->ticks_per_step ? soc->ticks_per_step : 1u;
    m = &soc->cpu;
    m_clear(m);
    m_attach_memory(m, soc->ram, sizeof soc->ram,
                    soc_bus_read, soc_bus_write, soc);
    m_graph_init(m);
    for (int c = 0; c < LIT_N; ++c)
        m_graph_set_edge(m, c, (uint32_t)c, 1);
    /* Canonical start state: a single 1 in slot 0.  With the identity
     * map the graph keeps it, and software can evolve it by writing
     * x1/x2 (src/gain) in ordinary code. */
    m->x[0][LIT_GRAPH_V] = 1;

    for (int c = 0; c < LIT_N; ++c) {
        m->sp[c] = (uint64_t)LIT_SOC_RAM_SIZE
                 - (uint64_t)c * LIT_SOC_STACK_SIZE;
        m->halted[c] = 1;
    }
    m->pc[0] = entry;
    m->halted[0] = 0;
    m->done = 0;

    soc->ticks = 0;
    soc->ticks_per_step = step;
    soc->tx_head = 0;
    soc->tx_tail = 0;
    soc->tx_overflow = 0;
    soc->rx_head = 0;
    soc->rx_tail = 0;
    soc->exit_code = 0;
    soc->powered_off = 0;
    memset(soc->hart_entry, 0, sizeof soc->hart_entry);
}

int lit_soc_load(LitSoc *soc, uint32_t addr, const void *data, uint64_t size) {
    if (soc == 0 || (data == 0 && size != 0))
        return 0;
    if ((uint64_t)addr > LIT_SOC_RAM_SIZE
        || size > (uint64_t)LIT_SOC_RAM_SIZE - addr)
        return 0;
    if (size == 0)
        return 1;
    memcpy(soc->ram + addr, data, (size_t)size);
    soc->cpu.icache_valid = 0;
    return 1;
}

int lit_soc_load_words(LitSoc *soc, uint32_t addr,
                      const uint32_t *words, int n) {
    if (soc == 0 || n < 0 || (n > 0 && words == 0))
        return 0;
    if ((uint64_t)addr > LIT_SOC_RAM_SIZE
        || (uint64_t)n * 4u > (uint64_t)LIT_SOC_RAM_SIZE - addr)
        return 0;
    for (int i = 0; i < n; ++i)
        store_le(soc->ram + addr + (uint32_t)i * 4u, 4, words[i]);
    soc->cpu.icache_valid = 0;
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
 * against both the image file and the SoC's RAM window. */
static int elf_segment(uint64_t size, const uint8_t *ph,
                       uint64_t *off, uint64_t *vaddr,
                       uint64_t *filesz, uint64_t *memsz) {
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
    if (*vaddr >= (uint64_t)LIT_SOC_IMAGE_LIMIT
        || *memsz > (uint64_t)LIT_SOC_IMAGE_LIMIT - *vaddr)
        return 0;
    return 1;
}

int lit_soc_load_elf(LitSoc *soc, const void *image, uint64_t size,
                    uint32_t *entry_out) {
    const uint8_t *p = (const uint8_t *)image;
    uint64_t phoff;
    uint64_t entry;
    uint32_t segments = 0;
    uint16_t phnum;
    uint16_t phentsize;

    if (soc == 0 || p == 0 || size < ELF_EHDR_SIZE)
        return 0;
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
    if (entry >= (uint64_t)LIT_SOC_IMAGE_LIMIT || (entry & 3u) != 0)
        return 0;

    /* Validate every segment before touching RAM, so a rejected image
     * leaves the machine exactly as it was. */
    for (uint32_t i = 0; i < phnum; ++i) {
        const uint8_t *ph = p + phoff + (uint64_t)i * ELF_PHDR_SIZE;
        uint64_t off, vaddr, filesz, memsz;
        int kind = elf_segment(size, ph, &off, &vaddr, &filesz, &memsz);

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

        if (elf_segment(size, ph, &off, &vaddr, &filesz, &memsz) != 1)
            continue;
        if (memsz != 0) {
            memset(soc->ram + vaddr, 0, (size_t)memsz);
            if (filesz != 0)
                memcpy(soc->ram + vaddr, p + off, (size_t)filesz);
        }
    }
    soc->cpu.icache_valid = 0;
    if (entry_out != 0)
        *entry_out = (uint32_t)entry;
    return 1;
}

int lit_soc_cycle_begin(LitSoc *soc) {
    if (soc == 0)
        return 0;
    return m_cycle_begin(&soc->cpu);
}

void lit_soc_cycle_step(LitSoc *soc, int hart) {
    if (soc == 0)
        return;
    m_cycle_step(&soc->cpu, hart);
}

uint64_t lit_soc_cycle_commit(LitSoc *soc) {
    uint64_t dist;

    if (soc == 0)
        return 0;
    dist = m_cycle_commit(&soc->cpu);
    soc->ticks += soc->ticks_per_step;
    return dist;
}

int lit_soc_run(LitSoc *soc, uint64_t max_steps) {
    uint64_t n = 0;

    if (soc == 0)
        return LIT_SOC_RUN_HALTED;
    while (n < max_steps && !soc->powered_off && !soc->cpu.done) {
        if (!lit_soc_cycle_begin(soc))
            break;
        for (int c = 0; c < LIT_N; ++c)
            lit_soc_cycle_step(soc, c);
        (void)lit_soc_cycle_commit(soc);
        ++n;
    }
    if (soc->powered_off)
        return LIT_SOC_RUN_EXITED;
    if (soc->cpu.done)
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

void lit_soc_start_hart(LitSoc *soc, int hart, uint32_t entry) {
    if (soc == 0 || hart < 0 || hart >= LIT_N || soc->powered_off)
        return;
    if (entry == 0) {
        m_core_stop(&soc->cpu, hart);
        soc->hart_entry[hart] = 0;
        return;
    }
    m_core_start(&soc->cpu, hart, entry);
    soc->hart_entry[hart] = entry;
}

void lit_soc_stop_hart(LitSoc *soc, int hart) {
    if (soc == 0 || hart < 0 || hart >= LIT_N)
        return;
    m_core_stop(&soc->cpu, hart);
    soc->hart_entry[hart] = 0;
}

int lit_soc_hart_entry(const LitSoc *soc, int hart) {
    if (soc == 0 || hart < 0 || hart >= LIT_N)
        return 0;
    return (int)soc->hart_entry[hart];
}

uint32_t lit_soc_hart_pc(const LitSoc *soc, int hart) {
    if (soc == 0 || hart < 0 || hart >= LIT_N)
        return 0;
    return soc->cpu.pc[hart];
}

int lit_soc_hart_running(const LitSoc *soc, int hart) {
    if (soc == 0)
        return 0;
    return m_core_running(&soc->cpu, hart);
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
