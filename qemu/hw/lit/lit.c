/*
 * LIT board
 *
 * The machine is the LIT SoC itself: 128 AArch64-style harts, the
 * graph in their register files, 1 MiB RAM, UART, timer, hart control,
 * and poweroff.  The model sources are symlinked from the LIT tree
 * under model/, so this file and the standalone library share one
 * implementation.
 *
 * QEMU side, one vCPU serves each hart.  helper_lit_cycle() calls
 * lit_board_vcpu_cycle(); a 128-way barrier makes those calls one
 * machine cycle.  The barrier is automatic machine plumbing, not a
 * guest facility: a guest writes an ordinary A64 program and every
 * running vCPU receives the same instruction issue on every cycle.
 * The machine's realtime timer drains the UART transmit ring and turns
 * a guest poweroff into a QEMU shutdown.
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
#include "chardev/char-fe.h"
#include "hw/lit/lit-board.h"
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
    return lit_board.powered_off || lit_board.cpu.done;
}

/* The model state of every hart at one commit.  Built under lit_lock,
 * applied under the BQL. */
typedef struct LitVcpuActions {
    bool running[LIT_N];
    uint32_t pc[LIT_N];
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

bool lit_board_load_elf(const void *image, uint64_t size, uint32_t *entry)
{
    bool ok;

    qemu_mutex_lock(&lit_lock);
    ok = lit_soc_load_elf(&lit_board, image, size, entry) != 0;
    qemu_mutex_unlock(&lit_lock);
    return ok;
}

void lit_board_boot(uint32_t entry)
{
    qemu_mutex_lock(&lit_lock);
    lit_soc_boot(&lit_board, entry);
    qemu_mutex_unlock(&lit_lock);
}

void *lit_board_ram(void)
{
    return lit_board.ram;
}

size_t lit_board_ram_size(void)
{
    return sizeof lit_board.ram;
}

unsigned lit_board_hart_count(void)
{
    return LIT_N;
}

uint32_t lit_board_hart_pc(unsigned hart)
{
    uint32_t pc;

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
    if (hart >= LIT_N) {
        return false;
    }
    qemu_mutex_lock(&lit_lock);
    for (int reg = 0; reg < 4; ++reg) {
        out[reg] = lit_board.cpu.x[hart][reg];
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
    uint32_t entry = 0;

    if (machine->kernel_filename == NULL) {
        error_report("lit-soc: -kernel <ELF64 AArch64 image> is required");
        exit(1);
    }

    lit_board_init();

    if (!g_file_get_contents(machine->kernel_filename, &image, &image_size,
                             &err)) {
        error_report("lit-soc: cannot read %s: %s",
                     machine->kernel_filename, err->message);
        g_error_free(err);
        exit(1);
    }
    if (!lit_board_load_elf(image, image_size, &entry)) {
        error_report("lit-soc: %s is not a valid ELF64 "
                     "little-endian AArch64 ET_EXEC image",
                     machine->kernel_filename);
        exit(1);
    }
    lit_board_boot(entry);

    /*
     * QEMU needs executable RAM at the guest PC to allocate a translation
     * block and a host pointer.  The bytes are not interpreted by TCG, but
     * mapping the board's RAM also makes monitor and gdb memory views
     * agree with the model.
     */
    memory_region_init_ram_ptr(&s->ram, OBJECT(machine), "lit.ram",
                               lit_board_ram_size(),
                               lit_board_ram());
    memory_region_add_subregion(get_system_memory(), 0, &s->ram);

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
