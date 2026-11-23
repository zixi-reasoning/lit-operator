/*
 * LIT board
 *
 * The C model in hw/lit/model/ is the authority.  After M0a one M is one
 * vCPU: 128 compute clusters (lanes) share one PC and one instruction
 * stream, with one group halt and the graph in the lanes' register
 * files.  The board also owns native 1 MiB fallback RAM, UART, timer,
 * vCPU control, and poweroff; the model sources are symlinked from the
 * LIT tree under model/.
 *
 * M0b composes 128 M on the board; M0c maps one QEMU vCPU to each
 * 128-lane M, and M0.4 binds a QEMU-owned 8 GiB fixed-UMA region.  The
 * 128-way barrier is the cycle boundary: each running hart arrives,
 * steps its own M, and the last arrival commits all M.  Harts started
 * by the guest join the next cycle.  `hello`, `broadcast`, and
 * `allharts` pass with 128 QEMU vCPUs.
 *
 * helper_lit_cycle() calls lit_board_vcpu_cycle(); the barrier was meant
 * to make the per-hart calls one machine cycle.  It is automatic machine
 * plumbing, not a guest facility: a guest writes an ordinary A64 program
 * and every running vCPU receives the same instruction issue on every
 * cycle.  The machine's realtime timer drains the UART transmit ring and
 * turns a guest poweroff into a QEMU shutdown.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/thread.h"
#include "system/system.h"
#include "system/runstate.h"
#include "exec/address-spaces.h"
#include "hw/boards.h"
#include "hw/qdev-core.h"
#include "hw/core/cpu.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "exec/memory.h"
#include "chardev/char-fe.h"
#include "hw/lit/lit-board.h"
#include "hw/lit/lit-dtb.h"
#include "qemu/bswap.h"
#include "cpu-qom.h"

#include "model/lit.h"
#include "model/lit_soc.h"

struct LitMachineState {
    MachineState parent_obj;

    CharBackend chr;
    QEMUTimer *console_timer;
    MemoryRegion ram;
};
typedef struct LitMachineState LitMachineState;

#define TYPE_LIT_MACHINE MACHINE_TYPE_NAME("lit-soc")
DECLARE_OBJ_CHECKERS(LitMachineState, MachineClass,
                     LIT_MACHINE, TYPE_LIT_MACHINE)

static LitSoc lit_board;

#define LIT_LINUX_BASE   0x40000000ull
#define LIT_LINUX_DTB    0x48000000ull
#define LIT_LINUX_INITRD 0x50000000ull
#define LIT_DTB_MAX      (64u * 1024u)

/*
 * The model is static state and one cycle is process-wide, so every
 * model call is serialized on lit_lock.  The barrier state below is
 * protected by the same lock.  A vCPU can block on lit_cond while a
 * cycle is open; holding lit_lock across that wait is safe because no
 * other thread needs the lock to make progress.
 *
 * Lock order is BQL first, then lit_lock.  Commit builds its wake list
 * while holding lit_lock, releases it, and only then takes the BQL to
 * change CPUState halted flags.  That second step must use the BQL:
 * QEMU's idle loop checks cpu->halted and sleeps on halt_cond under the
 * BQL, so waking a parked vCPU anywhere else can lose the wakeup.
 */
static QemuMutex lit_lock;
static QemuCond lit_cond;
static bool lit_lock_ready;

/* QEMU-owned virtio-mmio transports.  The LIT CPU model reaches them
 * through the external-bus hook below; this keeps all block/network/
 * input devices on QEMU's VirtIO stack instead of growing a second
 * device model in the library. */
static int lit_ext_read(void *ctx, uint64_t addr, int size, uint64_t *out) {
    uint8_t buf[8] = {0};
    MemTxResult res;
    uint64_t v = 0;

    (void)ctx;
    if (size < 1 || size > 8)
        return 0;
    res = address_space_rw(&address_space_memory, (hwaddr)addr,
                           MEMTXATTRS_UNSPECIFIED, buf, (hwaddr)size, false);
    if (res != MEMTX_OK)
        return 0;
    for (int i = 0; i < size; ++i)
        v |= (uint64_t)buf[i] << (8 * i);
    *out = v;
    return 1;
}

static int lit_ext_write(void *ctx, uint64_t addr, int size, uint64_t value) {
    uint8_t buf[8];
    MemTxResult res;

    (void)ctx;
    if (size < 1 || size > 8)
        return 0;
    for (int i = 0; i < size; ++i)
        buf[i] = (uint8_t)(value >> (8 * i));
    res = address_space_rw(&address_space_memory, (hwaddr)addr,
                           MEMTXATTRS_UNSPECIFIED, buf, (hwaddr)size, true);
    return res == MEMTX_OK;
}

static void lit_virtio_irq(void *opaque, int n, int level) {
    int idx = (int)(intptr_t)opaque;

    (void)n;
    /* GICv2 uses PPIs 16..23; GICv3 uses SPIs 32..39. */
    lit_soc_set_irq_line(&lit_board, 0, 16 + idx, level);
    lit_soc_set_irq_line_v3(&lit_board, 0, 32 + idx, level);
}

static void lit_create_virtio(void) {
    for (unsigned i = 0; i < LIT_SOC_QEMU_VIRTIO_NUM; ++i) {
        qemu_irq *irq = qemu_allocate_irqs(lit_virtio_irq,
                                           (void *)(intptr_t)i, 1);
        sysbus_create_simple("virtio-mmio",
                             LIT_SOC_QEMU_VIRTIO_BASE +
                                 (uint64_t)i * LIT_SOC_DEVICE_WINDOW,
                             irq[0]);
    }
    lit_soc_set_external_bus(&lit_board, lit_ext_read, lit_ext_write, NULL);
}

static CPUState *lit_vcpus[LIT_N];
static bool lit_cycle_open;
static bool lit_expected[LIT_N];
static bool lit_arrived[LIT_N];
static unsigned lit_expected_count;
static unsigned lit_arrived_count;
/*
 * Waiters watch this generation counter, not lit_cycle_open.  A vCPU
 * can be slow to wake after a commit, and the next cycle may already be
 * open when it rechecks.  A plain boolean would make it wait for a
 * close it has already missed; a counter tells it that its cycle ended.
 */
static uint64_t lit_cycle_seq;

static bool lit_finished_locked(void)
{
    if (lit_board.powered_off)
        return true;
    for (unsigned h = 0; h < LIT_N; ++h) {
        if (lit_soc_hart_running(&lit_board, (int)h))
            return false;
    }
    return true;
}

/* The model state of every hart at one commit.  Built under lit_lock,
 * applied under the BQL. */
typedef struct LitVcpuActions {
    bool running[LIT_N];
    uint64_t pc[LIT_N];
} LitVcpuActions;

static void lit_vcpu_apply(const LitVcpuActions *act)
{
    bql_lock();
    for (unsigned hart = 0; hart < LIT_N; ++hart) {
        CPUState *peer = lit_vcpus[hart];

        if (peer == NULL) {
            continue;
        }
        if (act->running[hart]) {
            /* Publish this hart's PC after the commit.  A hart started
             * during the cycle was parked; wake it for the next one. */
            if (peer->cc->set_pc != NULL) {
                peer->cc->set_pc(peer, act->pc[hart]);
            }
            if (qatomic_read(&peer->halted)) {
                qatomic_set(&peer->halted, 0);
                qemu_cpu_kick(peer);
            }
        } else {
            /* The vCPU notices this at its next helper and parks. */
            qatomic_set(&peer->halted, 1);
        }
    }
    bql_unlock();
}

/* ------------------------------------------------------------------ */
/* board bridge used by the CPU target                                  */

void lit_board_init(void)
{
    if (!lit_lock_ready) {
        qemu_mutex_init(&lit_lock);
        qemu_cond_init(&lit_cond);
        lit_lock_ready = true;
    }

    qemu_mutex_lock(&lit_lock);
    lit_cycle_open = false;
    lit_expected_count = 0;
    lit_arrived_count = 0;
    lit_cycle_seq = 0;
    memset(lit_expected, 0, sizeof lit_expected);
    memset(lit_arrived, 0, sizeof lit_arrived);
    lit_soc_init(&lit_board);
    qemu_mutex_unlock(&lit_lock);
}

bool lit_board_attach_ram(void *ram, uint64_t size)
{
    int ret;

    qemu_mutex_lock(&lit_lock);
    ret = lit_soc_attach_ram(&lit_board, ram, size);
    qemu_mutex_unlock(&lit_lock);
    return ret == LIT_SOC_RAM_OK;
}

bool lit_board_load_elf(const void *image, uint64_t size, uint64_t *entry)
{
    bool ok;

    qemu_mutex_lock(&lit_lock);
    ok = lit_soc_load_elf(&lit_board, image, size, entry) != 0;
    qemu_mutex_unlock(&lit_lock);
    return ok;
}

void lit_board_boot(uint64_t entry)
{
    qemu_mutex_lock(&lit_lock);
    lit_soc_boot(&lit_board, entry);
    qemu_mutex_unlock(&lit_lock);
}

void *lit_board_ram(void)
{
    return lit_soc_ram(&lit_board);
}

size_t lit_board_ram_size(void)
{
    return (size_t)lit_soc_ram_size(&lit_board);
}

unsigned lit_board_hart_count(void)
{
    return LIT_N;
}

uint64_t lit_board_hart_pc(unsigned hart)
{
    uint64_t pc;

    if (hart >= LIT_N) {
        return 0;
    }
    qemu_mutex_lock(&lit_lock);
    pc = lit_soc_hart_pc(&lit_board, (int)hart);
    qemu_mutex_unlock(&lit_lock);
    return pc;
}

bool lit_board_hart_running(unsigned hart)
{
    bool running;

    if (hart >= LIT_N) {
        return false;
    }
    qemu_mutex_lock(&lit_lock);
    running = lit_soc_hart_running(&lit_board, (int)hart) != 0;
    qemu_mutex_unlock(&lit_lock);
    return running;
}

void lit_board_register_vcpu(struct CPUState *cs, unsigned hart)
{
    if (hart >= LIT_N || cs == NULL) {
        return;
    }
    qemu_mutex_lock(&lit_lock);
    lit_vcpus[hart] = cs;
    qemu_mutex_unlock(&lit_lock);
}

/*
 * M0c barrier entry.  Hart h is M h; a cycle expects every running M,
 * each hart steps its own M, and the last arrival commits all M.  Harts
 * that are stopped park and rejoin when the guest starts them.
 */
void lit_board_vcpu_cycle(struct CPUState *cs, unsigned hart)
{
    LitVcpuActions act;

    if (hart >= LIT_N || cs == NULL) {
        return;
    }

    memset(&act, 0, sizeof act);
    qemu_mutex_lock(&lit_lock);

    if (!lit_cycle_open) {
        if (lit_finished_locked()) {
            qemu_mutex_unlock(&lit_lock);
            return;
        }
        if (!lit_soc_hart_running(&lit_board, (int)hart)) {
            qemu_mutex_unlock(&lit_lock);
            return;
        }
        if (!lit_soc_cycle_begin(&lit_board)) {
            qemu_mutex_unlock(&lit_lock);
            return;
        }

        /*
         * The expected set is the running harts at the cycle boundary.
         * A hart stopped during the cycle still arrives (with no
         * instruction) because it was already part of this iteration;
         * a hart started during the cycle joins the next one.
         */
        lit_cycle_open = true;
        lit_expected_count = 0;
        lit_arrived_count = 0;
        memset(lit_arrived, 0, sizeof lit_arrived);
        for (unsigned h = 0; h < LIT_N; ++h) {
            bool run = lit_soc_hart_running(&lit_board, (int)h) != 0;
            lit_expected[h] = run;
            if (run) {
                lit_expected_count++;
            }
        }
    }

    if (!lit_expected[hart]) {
        /* This vCPU is parked or joined late; do not step it against a
         * snapshot it does not belong to.  Wait for this cycle to close. */
        uint64_t seq = lit_cycle_seq;

        while (lit_cycle_seq == seq) {
            qemu_cond_wait(&lit_cond, &lit_lock);
        }
        qemu_mutex_unlock(&lit_lock);
        return;
    }

    if (!lit_arrived[hart]) {
        lit_arrived[hart] = true;
        lit_arrived_count++;
        lit_soc_cycle_step(&lit_board, (int)hart);
    }

    if (lit_arrived_count == lit_expected_count) {
        (void)lit_soc_cycle_commit(&lit_board);
        lit_cycle_open = false;
        lit_cycle_seq++;

        /* Snapshot the post-commit hart states under lit_lock.  They
         * cannot change until the next cycle steps, and no next cycle
         * can commit while a newly running hart's vCPU is still parked. */
        for (unsigned h = 0; h < LIT_N; ++h) {
            act.running[h] =
                lit_soc_hart_running(&lit_board, (int)h) != 0;
            act.pc[h] = lit_soc_hart_pc(&lit_board, (int)h);
        }

        qemu_cond_broadcast(&lit_cond);
        qemu_mutex_unlock(&lit_lock);
        lit_vcpu_apply(&act);
        return;
    }

    {
        uint64_t seq = lit_cycle_seq;

        while (lit_cycle_seq == seq) {
            qemu_cond_wait(&lit_cond, &lit_lock);
        }
    }
    qemu_mutex_unlock(&lit_lock);
}

void lit_board_run_cycle(void)
{
    qemu_mutex_lock(&lit_lock);
    if (lit_finished_locked()) {
        qemu_mutex_unlock(&lit_lock);
        return;
    }
    if (lit_soc_cycle_begin(&lit_board)) {
        for (int hart = 0; hart < LIT_N; ++hart) {
            lit_soc_cycle_step(&lit_board, hart);
        }
        (void)lit_soc_cycle_commit(&lit_board);
    }
    qemu_mutex_unlock(&lit_lock);
}

bool lit_board_finished(void)
{
    bool finished;

    qemu_mutex_lock(&lit_lock);
    finished = lit_finished_locked();
    qemu_mutex_unlock(&lit_lock);
    return finished;
}

bool lit_board_quiescent(void)
{
    bool quiescent;

    qemu_mutex_lock(&lit_lock);
    quiescent = lit_finished_locked() && !lit_cycle_open;
    qemu_mutex_unlock(&lit_lock);
    return quiescent;
}

bool lit_board_hart_owes_arrival(unsigned hart)
{
    bool owes;

    if (hart >= LIT_N) {
        return false;
    }
    qemu_mutex_lock(&lit_lock);
    owes = lit_cycle_open && lit_expected[hart] && !lit_arrived[hart];
    qemu_mutex_unlock(&lit_lock);
    return owes;
}

bool lit_board_hart_has_work(unsigned hart)
{
    bool work;

    if (hart >= LIT_N) {
        return false;
    }
    qemu_mutex_lock(&lit_lock);
    if (lit_cycle_open) {
        /* A hart that owes an arrival in the open cycle must be
         * scheduled even if the GUEST stopped it - or powered off -
         * during that cycle.  The commit still has to happen. */
        work = lit_expected[hart] != 0;
    } else {
        work = !lit_finished_locked()
            && lit_soc_hart_running(&lit_board, (int)hart) != 0;
    }
    qemu_mutex_unlock(&lit_lock);
    return work;
}

bool lit_board_powered_off(void)
{
    bool off;

    qemu_mutex_lock(&lit_lock);
    off = lit_board.powered_off != 0;
    qemu_mutex_unlock(&lit_lock);
    return off;
}

uint32_t lit_board_exit_code(void)
{
    uint32_t code;

    qemu_mutex_lock(&lit_lock);
    code = lit_soc_exit_code(&lit_board);
    qemu_mutex_unlock(&lit_lock);
    return code;
}

uint32_t lit_board_console_available(void)
{
    uint32_t count;

    qemu_mutex_lock(&lit_lock);
    count = lit_soc_console_available(&lit_board);
    qemu_mutex_unlock(&lit_lock);
    return count;
}

uint64_t lit_board_console_read(void *buf, uint64_t cap)
{
    uint64_t count;

    qemu_mutex_lock(&lit_lock);
    count = lit_soc_console_read(&lit_board, buf, cap);
    qemu_mutex_unlock(&lit_lock);
    return count;
}

bool lit_board_graph(unsigned hart, uint64_t out[4])
{
    const M *m;

    if (hart >= LIT_N) {
        return false;
    }
    qemu_mutex_lock(&lit_lock);
    m = lit_soc_cpu_const(&lit_board, (int)hart);
    for (int reg = 0; reg < 4; ++reg) {
        out[reg] = m->x[hart][reg];
    }
    qemu_mutex_unlock(&lit_lock);
    return true;
}

/* ------------------------------------------------------------------ */
/* machine                                                              */

static void lit_console_poll(void *opaque)
{
    LitMachineState *s = opaque;
    uint8_t buf[256];
    uint64_t count;

    while ((count = lit_board_console_read(buf, sizeof buf)) != 0) {
        if (qemu_chr_fe_backend_connected(&s->chr)) {
            (void)qemu_chr_fe_write_all(&s->chr, buf, (int)count);
        }
    }

    /* A guest can power off from inside a cycle.  The other expected
     * harts still have to arrive and commit, so do not pause the vCPUs
     * for shutdown until the barrier is closed. */
    if (lit_board_quiescent()) {
        uint32_t code = lit_board_powered_off()
                      ? lit_board_exit_code() : 0;
        timer_del(s->console_timer);
        qemu_system_shutdown_request_with_code(SHUTDOWN_CAUSE_GUEST_SHUTDOWN,
                                               (int)code);
        return;
    }

    timer_mod(s->console_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1);
}

static void lit_machine_init(MachineState *machine)
{
    LitMachineState *s = LIT_MACHINE(machine);
    g_autofree char *image = NULL;
    gsize image_size = 0;
    GError *err = NULL;
    Error *ram_err = NULL;
    uint64_t entry = 0;

    /* Fixed UMA: the product SoC has one 8 GiB pool below the MMIO
     * window.  QEMU owns the RAM and the model binds the same buffer. */
    if (machine->ram_size != LIT_SOC_MEM_SIZE) {
        error_report("lit-soc: RAM is fixed at %u MiB",
                     (unsigned)(LIT_SOC_MEM_SIZE >> 20));
        exit(1);
    }

    if (machine->kernel_filename == NULL) {
        error_report("lit-soc: -kernel <ELF64 AArch64 image> is required");
        exit(1);
    }

    lit_board_init();

    memory_region_init_ram(&s->ram, NULL, "lit.ram",
                           machine->ram_size, &ram_err);
    if (ram_err != NULL) {
        error_report_err(ram_err);
        exit(1);
    }
    if (!lit_board_attach_ram(memory_region_get_ram_ptr(&s->ram),
                              machine->ram_size)) {
        error_report("lit-soc: cannot bind QEMU RAM to the model");
        exit(1);
    }
    memory_region_add_subregion(get_system_memory(), 0, &s->ram);
    lit_create_virtio();

    if (!g_file_get_contents(machine->kernel_filename, &image, &image_size,
                             &err)) {
        error_report("lit-soc: cannot read %s: %s",
                     machine->kernel_filename, err->message);
        g_error_free(err);
        exit(1);
    }
    if (image_size >= 4 && memcmp(image, "\177ELF", 4) == 0) {
        if (!lit_board_load_elf(image, image_size, &entry)) {
            error_report("lit-soc: %s is not a valid ELF64 "
                         "little-endian AArch64 ET_EXEC image",
                         machine->kernel_filename);
            exit(1);
        }
        lit_board_boot(entry);
    } else if (image_size > 0x40
               && memcmp(image + 0x38, "ARM\x64", 4) == 0) {
        /* Raw arm64 Image.  The header's text_offset is an offset from a
         * 2 MiB boundary; keep the kernel above our low boot area. */
        uint64_t text_offset = ldq_le_p(image + 8);
        uint64_t load = LIT_LINUX_BASE + text_offset;
        uint64_t initrd_start = 0;
        uint64_t initrd_end = 0;
        uint8_t *initrd = NULL;
        gsize initrd_size = 0;
        uint8_t *dtb = NULL;
        gsize dtb_size = 0;
        const char *cmdline = machine->kernel_cmdline;

        if (text_offset < 0x200000u)
            load = LIT_LINUX_BASE + 0x200000u + text_offset;
        if (load < LIT_LINUX_BASE || load + image_size > machine->ram_size
            || load + image_size >= LIT_LINUX_DTB) {
            error_report("lit-soc: kernel Image does not fit below the DTB");
            exit(1);
        }
        if (!lit_soc_load(&lit_board, load, image, image_size)) {
            error_report("lit-soc: cannot load kernel Image");
            exit(1);
        }
        if (machine->initrd_filename != NULL) {
            GError *ierr = NULL;

            if (!g_file_get_contents(machine->initrd_filename,
                                     (char **)&initrd, &initrd_size, &ierr)) {
                error_report("lit-soc: cannot read initrd: %s",
                             ierr->message);
                exit(1);
            }
            if (initrd_size > machine->ram_size - LIT_LINUX_INITRD) {
                error_report("lit-soc: initrd is too large");
                exit(1);
            }
            if (!lit_soc_load(&lit_board, LIT_LINUX_INITRD,
                              initrd, initrd_size)) {
                error_report("lit-soc: cannot load initrd");
                exit(1);
            }
            initrd_start = LIT_LINUX_INITRD;
            initrd_end = LIT_LINUX_INITRD + initrd_size;
        }
        if (machine->dtb != NULL) {
            GError *derr = NULL;

            if (!g_file_get_contents(machine->dtb, (char **)&dtb,
                                     &dtb_size, &derr)) {
                error_report("lit-soc: cannot read DTB: %s", derr->message);
                exit(1);
            }
        } else {
            dtb = g_malloc0(LIT_DTB_MAX);
            dtb_size = lit_dtb_build(dtb, LIT_DTB_MAX, machine->ram_size,
                                     cmdline, initrd_start, initrd_end);
            if (dtb_size == 0) {
                error_report("lit-soc: cannot build device tree");
                exit(1);
            }
        }
        if (!lit_soc_load(&lit_board, LIT_LINUX_DTB, dtb, dtb_size)) {
            error_report("lit-soc: cannot load device tree");
            exit(1);
        }
        lit_soc_boot_linux(&lit_board, load);
        for (int lane = 0; lane < LIT_N; ++lane)
            m_set_reg(lit_soc_cpu(&lit_board, 0), lane, 0, LIT_LINUX_DTB);
        g_free(dtb);
        g_free(initrd);
    } else {
        error_report("lit-soc: %s is neither an AArch64 ELF nor a raw "
                     "arm64 Image", machine->kernel_filename);
        exit(1);
    }

    qemu_chr_fe_init(&s->chr, serial_hd(0), &error_fatal);
    s->console_timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                                    lit_console_poll, s);
    timer_mod(s->console_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1);

    /* One QEMU vCPU per hart.  The machine class fixes -smp at 128, so
     * every hart that the model may run has a vCPU to issue its slot. */
    for (unsigned hart = 0; hart < LIT_N; ++hart) {
        CPUState *cs = cpu_create(machine->cpu_type);
        lit_board_register_vcpu(cs, hart);
    }
}

static void lit_machine_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "LIT 128-hart bare-metal SoC";
    mc->init = lit_machine_init;
    mc->default_cpu_type = TYPE_LIT_CPU;
    mc->default_ram_size = LIT_SOC_MEM_SIZE;
    mc->default_cpus = LIT_N;
    mc->min_cpus = LIT_N;
    mc->max_cpus = LIT_N;
    mc->is_default = true;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;
}

static const TypeInfo lit_machine_types[] = {
    {
        .name = TYPE_LIT_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(LitMachineState),
        .class_init = lit_machine_class_init,
    },
};

DEFINE_TYPES(lit_machine_types)
