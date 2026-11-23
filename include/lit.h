#ifndef LIT_H
#define LIT_H

#include <stdint.h>

/* LIT: one vCPU, a robot group of 128 compute clusters (lanes).  The
 * lanes share one program counter and one instruction stream: every
 * cycle issues the same A64 word to all 128 lanes, and HLT stops the
 * whole group.  A lane owns the integer register file x0..x30, a stack
 * pointer SP, an NZCV byte, DAIF, and SPSR_EL1; there is no per-lane PC
 * and no per-lane early halt.  Register 31 is XZR in most forms and SP
 * in the add/subtract-immediate and load/store base forms, exactly as
 * the A64 architecture says.  The lanes share one von Neumann address
 * space: with RAM attached the PC is a real address, instructions are
 * fetched from RAM through the 16 KiB window below, and loads/stores use
 * the same bus.  Instructions are real 32-bit AArch64 words, not a
 * private 64-bit format.
 *
 * The SoC is 128 such vCPUs; this M models one of them.  MPIDR_EL1
 * identifies the vCPU (m->id), not the lane.
 *
 * Lane i's register file holds graph slot i.  There is no second state
 * array and no second design:
 *
 *     x0   V[i]                 potential of slot i (a natural number)
 *     x1   src[i]               source slot (low 7 bits)
 *     x2   gain[i]              gain of slot i (the mapping class F)
 *     x3   weight[i]            Hamming weight for this slot
 *
 * Every slot has exactly one in-edge.  One transition is the potential
 * multiplied by the mapping and assigned straight to the out-edge:
 *
 *     V_next[i] = old V[src[i]] * gain[i]
 *
 * There is no summation, XOR, product-combine, or mode register.
 * x4..x30 remain ordinary A64 scratch registers.  A64 software writes
 * x1/x2 to reconnect the graph from computed results; because all lanes
 * execute the shared instruction stream, one A64 write moves every edge
 * it applies to.  The machine cycle is one A64 group issue plus one
 * global graph transition over all 128 slots.
 *
 * The machine geometry is:
 *
 *     128 lanes * 32 registers * 8 bytes = 32,768 bytes
 *
 * M is still kept in static/global storage.  There is no allocator in
 * this project, and the machine state is never copied per step.
 */
#define LIT_N 128
#define LIT_REGS 32
#define LIT_PROG_MAX 4096

/* ----- von Neumann memory --------------------------------------------- */

/* The CPU fetches instructions from the host-provided RAM.  The 4096-word
 * prog[] array is a 16 KiB instruction window: when the PC leaves the
 * window, the next 16 KiB of RAM are read in and fetching continues from
 * there.  RAM occupies addresses [0, mem_size).  Devices are mapped by the
 * host at addresses >= mem_size through the two optional callbacks. */
#define LIT_ICACHE_WORDS 4096
#define LIT_ICACHE_BYTES (LIT_ICACHE_WORDS * 4)

typedef int (*lit_bus_read_fn)(
    void *ctx, uint64_t addr, int size, uint64_t *out
);
typedef int (*lit_bus_write_fn)(
    void *ctx, uint64_t addr, int size, uint64_t value
);

/* Load/store immediate addressing modes for the pair encoders. */
enum {
    LIT_LDST_OFFSET = 0,
    LIT_LDST_PRE    = 1,
    LIT_LDST_POST   = 2
};

/* AArch64 condition codes, used by B.cond and the flag helpers.
 * NV is a valid encoding (1111) that is never taken. */
enum {
    LIT_COND_EQ = 0,  LIT_COND_NE = 1,  LIT_COND_CS = 2,  LIT_COND_CC = 3,
    LIT_COND_MI = 4,  LIT_COND_PL = 5,  LIT_COND_VS = 6,  LIT_COND_VC = 7,
    LIT_COND_HI = 8,  LIT_COND_LS = 9,  LIT_COND_GE = 10, LIT_COND_LT = 11,
    LIT_COND_GT = 12, LIT_COND_LE = 13, LIT_COND_AL = 14, LIT_COND_NV = 15
};

/* Shift kinds for shifted-register operands and register shifts. */
enum {
    LIT_SHIFT_LSL = 0,
    LIT_SHIFT_LSR = 1,
    LIT_SHIFT_ASR = 2,
    LIT_SHIFT_ROR = 3
};

/* Logical register operations.  ANDS is the flag-setting form. */
enum {
    LIT_LOGIC_AND  = 0,
    LIT_LOGIC_ORR  = 1,
    LIT_LOGIC_EOR  = 2,
    LIT_LOGIC_ANDS = 3
};

/* ----- graph register map -------------------------------------------- */

#define LIT_GRAPH_V       0
#define LIT_GRAPH_SRC     1
#define LIT_GRAPH_GAIN    2
#define LIT_GRAPH_WEIGHT  3

/* Weighted Hamming on two arrays of LIT_N 64-bit words:
 *     sum_i w[i] * popcount(a[i] xor b[i]). */
uint64_t distance_hamming(const uint64_t a[LIT_N], const uint64_t b[LIT_N],
                          const uint32_t w[LIT_N]);

/* ----- machine state -------------------------------------------------- */

/* Split-cycle state for one machine.  It lives inside M, so two M
 * instances may have cycles open at the same time; it is not a second
 * machine and not a graph store. */
typedef struct {
    uint64_t old_v[LIT_N];
    uint64_t next_v[LIT_N];
    uint32_t old_w[LIT_N];
    uint8_t  active;
    uint8_t  issued;
} LitCycle;

/* One M is one vCPU: a robot group of LIT_N compute clusters (lanes).
 * The lanes share one program counter and one instruction stream.
 *
 *   x[l][r]    lane l register r (r == 31 reads as XZR); r = 0..3
 *              carries slot l of the graph map above
 *   sp[l]      lane l stack pointer (the SP view of register 31)
 *   nzcv[l]    N=8, Z=4, C=2, V=1
 *   daif[l]    D=8, A=4, I=2, F=1 (masked when set)
 *   spsr[l]    SPSR_EL1 saved PSTATE for lane l
 *   lane_id[l] TPIDRRO_EL0, the lane's 0..127 compute-cluster identity
 *   pc         one shared 64-bit byte address (4-byte aligned)
 *   halted     the group has stopped; no lane issues an instruction
 *   prog[]     16 KiB instruction window, also the whole code store when
 *              no RAM is attached
 *   done       the group has halted and no cycle remains
 *   distance   weighted Hamming between the old and new V of the last
 *              machine cycle
 *   vbar/elr/esr/far   scalar exception state (both ELs, sync/IRQ/FIQ)
 *   id         vCPU identity returned by MPIDR_EL1
 *   cycle      per-machine split-cycle snapshot
 *
 * When mem is attached, pc is a 64-bit address in the attached RAM and
 * the instruction window is refilled from it 16 KiB at a time.  Without
 * RAM, pc is a 64-bit byte offset into prog[] and the machine behaves
 * exactly as before.  Every instruction is an official ARMv8-A A64 word.
 * The implemented subset is listed in docs/en/isa.md; a word outside
 * that subset traps as undefined (or halts the group when no vector
 * table is installed) instead of being given a private meaning. */
/* Async-interrupt state.  IRQ/FIQ are level-sensitive vCPU inputs; the
 * board (GIC, timer, ...) sets or clears them.  WFI and WFE use separate
 * wait bits so SEV wakes WFE without pretending to be an interrupt;
 * M_EVENT is the posted SEV event. */
/* Shared GICv3 SPI state, one distributor for the whole SoC.  PPIs and
 * SGIs stay in each M's bank; SPIs (32..63) live here. */
typedef struct {
    uint64_t enabled;
    uint64_t pending;
    uint64_t active;
    uint64_t group;
    uint32_t ctlr;
    uint8_t priority[64];
} LitGicv3Spi;

#define M_IRQ_PENDING 0x01u
#define M_FIQ_PENDING 0x02u
#define M_WFI_WAIT    0x04u
#define M_EVENT       0x08u   /* SEV posted an event; WFE consumes it */
#define M_WFE_WAIT    0x10u

typedef struct {
    uint64_t x[LIT_N][LIT_REGS];
    uint64_t v[LIT_N][32][2];    /* 128-bit FP/SIMD registers */
    uint32_t fpcr[LIT_N];
    uint32_t fpsr[LIT_N];
    uint64_t sp[LIT_N];         /* SP_EL1 (and the native boot SP) */
    uint64_t sp_el0[LIT_N];     /* user-mode stack pointer */
    uint8_t  nzcv[LIT_N];
    uint8_t  daif[LIT_N];
    uint32_t spsr[LIT_N];
    uint64_t lane_id[LIT_N];    /* TPIDRRO_EL0: 0..127, per compute cluster */
    uint64_t excl_addr[LIT_N];  /* LDXR/STXR exclusive monitor */
    uint8_t  excl_valid[LIT_N];

    /* Linux compatibility mode.  A Linux kernel needs x0..x3 as ordinary
     * argument/return registers, so in this mode the graph slots live in
     * these shadow arrays and the A64 register file is untouched by the
     * graph commit.  Native LIT guests keep the architectural x0..x3
     * mapping.  The mode is selected by the board at boot, never by a
     * guest instruction. */
    uint8_t  linux_mode;
    uint8_t  graph_pad[7];
    uint64_t g_v[LIT_N];
    uint64_t g_src[LIT_N];
    uint64_t g_gain[LIT_N];
    uint64_t g_weight[LIT_N];

    uint64_t pc;
    uint8_t  halted;
    uint8_t  done;
    uint8_t  icache_valid;
    uint8_t  irq_state;     /* pending lines and WFI/WFE wait bits */
    uint32_t id;

    /* Architected generic timer (ARMv8-A EL1 view).  The physical
     * counter is the vCPU's own monotonic count; the virtual counter is
     * that count minus cntvoff.  ctl bit 0 is ENABLE, bit 1 is IMASK,
     * and read-only bit 2 is ISTATUS.  timer_irq is the level the timer
     * contributes to this vCPU's IRQ line. */
    uint64_t timer_count;
    uint64_t cntp_cval;
    uint64_t cntv_cval;
    uint64_t cntvoff;
    uint32_t cntp_ctl;
    uint32_t cntv_ctl;
    uint8_t  timer_irq;
    uint8_t  timer_pad[7];

    uint32_t prog[LIT_PROG_MAX];
    int      prog_len;
    uint64_t distance;

    /* von Neumann memory: RAM at [0, mem_size), devices above it. */
    uint8_t *mem;
    uint64_t mem_size;
    lit_bus_read_fn  bus_read;
    lit_bus_write_fn bus_write;
    void *bus_ctx;
    uint64_t icache_base;

    /* Exception state.  VBAR/ELR/ESR/FAR are vCPU scalars; SPSR_EL1 and
     * DAIF are per-lane PSTATE.  From EL0 the vectors are +0x400/+0x480/
     * +0x500; from EL1 they are +0x200/+0x280/+0x300. */
    uint64_t vbar;
    uint64_t elr;
    uint64_t esr;
    uint64_t far;

    /* EL0/EL1 and stage-1 MMU state.  `el` is 0 or 1; `spsel` selects
     * SP_EL0 when clear and SP_EL1 when set at EL1.  The translation
     * registers are scalar vCPU state, as they are on one PE. */
    uint8_t  el;
    uint8_t  spsel;
    uint8_t  el_pad[6];
    uint64_t sctlr;
    uint64_t tcr;
    uint64_t ttbr0;
    uint64_t ttbr1;
    uint64_t mair;
    uint64_t contextidr;
    uint64_t cpacr;
    uint64_t tpidr_el0;
    uint64_t tpidr_el1;

    /* GICv3 per-vCPU bank and ICC CPU-interface state.  The distributor
     * and redistributor MMIO in lit_soc.c operate on these fields. */
    uint64_t gicv3_enabled;
    uint64_t gicv3_pending;
    uint64_t gicv3_active;
    uint64_t gicv3_group;
    uint8_t  gicv3_priority[64];
    uint32_t icc_sre;
    uint32_t icc_ctlr;
    uint32_t icc_pmr;
    uint32_t icc_bpr1;
    uint32_t icc_igrpen1;
    uint8_t  gicv3_dist_on;
    uint8_t  gicv3_irq;
    uint8_t  gicv3_pad[6];
    uint64_t icc_iar_cache;             /* one group IAR read per issue */
    uint8_t  icc_iar_valid;
    uint8_t  icc_iar_pad[7];
    void *gicv3_sgi_ctx;
    void (*gicv3_sgi)(void *ctx, uint32_t sgi, uint64_t targets,
                      int all_other);
    LitGicv3Spi *gicv3_spi;

    /* Board-provided PSCI conduit.  SMC/HVC call it only in Linux mode;
     * the callback returns nonzero to place the result in x0. */
    void *psci_ctx;
    int (*psci)(void *ctx, uint32_t fn, uint64_t a1, uint64_t a2,
                uint64_t a3, uint64_t *ret);

    LitCycle cycle;
} M;

/* Zero the whole machine, including every lane and the program. */
void m_clear(M *m);

/* Install a program and reset the group to pc = 0, running.  Values
 * already in the lanes are preserved; call m_clear() first for a cold
 * start.  Returns the instruction count, or -1 on bad arguments. */
int m_load_program(M *m, const uint32_t *code, int n);

/* Reset the shared PC, the group halt flag, done, and any open cycle;
 * keep lane registers and the program. */
void m_reset(M *m);

/* Host-side test shim: load the one-instruction program `insn` and reset
 * the group to pc = 0.  Broadcast itself is automatic machine behavior
 * (the shared program issues to every lane each cycle), not an
 * instruction a guest writes; this helper only makes a tiny test
 * program. */
void m_broadcast(M *m, uint32_t insn);

/* Lane register, SP, and shared-PC access for the host.  Register 31
 * reads as 0 and discards writes.  The PC belongs to the group, not to
 * one lane. */
void m_set_reg(M *m, int lane, int reg, uint64_t value);
uint64_t m_get_reg(const M *m, int lane, int reg);
void m_set_sp(M *m, int lane, uint64_t value);
uint64_t m_get_sp(const M *m, int lane);
void m_set_pc(M *m, uint64_t pc);
uint64_t m_get_pc(const M *m);

/* vCPU robot-group lifecycle.  m_vcpu_reset is a full vCPU reset: every
 * lane's x0..x30, SP, NZCV, DAIF, SPSR, and the scalar EL1 state are
 * cleared, and the group starts at `entry`.  Because x0..x3 are graph
 * slots, resetting the vCPU clears every slot; the board must reinstall
 * its graph rule if it wants the slots to survive.  m_vcpu_start wakes
 * the group at `entry` without touching lane registers.  m_vcpu_stop
 * halts the group and raises done.  None of these may be called while a
 * split cycle is open. */
void m_vcpu_reset(M *m, uint64_t entry);
void m_vcpu_start(M *m, uint64_t entry);
void m_vcpu_stop(M *m);
int m_vcpu_running(const M *m);

/* vCPU identity.  MPIDR_EL1 returns 0x40000000 | id in every lane; the
 * default id is 0. */
void m_set_vcpu_id(M *m, uint32_t id);
uint32_t m_get_vcpu_id(const M *m);

/* Select the register ABI for this vCPU.  Native mode keeps x0..x3 as
 * the graph (V, src, gain, weight).  Linux mode moves the graph to the
 * shadow arrays, leaving x0..x3 free for the AArch64 calling convention;
 * the graph still advances every cycle and m_graph_* still addresses it.
 * The board chooses this at boot; a guest cannot switch it. */
void m_set_linux_mode(M *m, int on);
int m_linux_mode(const M *m);

/* Initialize the graph half of every lane's slot.  Every slot gets an
 * identity source, gain 0, and Hamming weight 1.  Native mode writes
 * x0..x3 only; Linux mode writes the shadow graph and leaves x0..x30
 * alone. */
void m_graph_init(M *m);

/* Set slot i's in-edge: it will read src and multiply by gain on the
 * next cycle.  Returns 1 on success, 0 on a bad index. */
int m_graph_set_edge(M *m, int i, uint32_t src, uint64_t gain);

/* The distance produced by the most recent m_step(). */
uint64_t m_graph_distance(const M *m);

/* Execute one unified machine cycle:
 *
 *   1. snapshot V and the Hamming weights;
 *   2. compute V_next[i] = old V[src[i]] * gain[i], read from the
 *      current F registers;
 *   3. issue one A64 instruction on the whole group; the lanes share
 *      one PC and one fetch;
 *   4. commit V_next to x0 in every lane (the graph commit is global
 *      over all 128 slots) and measure d over all 128 slots.
 *
 * F is read before the A64 issue, so a src/gain written by this cycle's
 * A64 instruction reconnects the graph on the next cycle.  A group that
 * halts during this cycle still commits this cycle's transition.  The
 * run condition is the group halt flag: the machine advances while the
 * group is live; done means it is not. */
void m_step(M *m);

/* The same machine cycle, split so a VMM can drive the vCPU in two
 * phases:
 *
 *     if (m_cycle_begin(m)) {
 *         m_cycle_step(m);       // optional: commit issues if skipped
 *         m_cycle_commit(m);
 *     }
 *
 * m_cycle_begin snapshots V and the weights, computes all 128 V_next
 * values, and opens the cycle.  m_cycle_step issues the one group
 * instruction; a repeated call in the same cycle is ignored.
 * m_cycle_commit issues the instruction if it has not been issued,
 * installs V_next in every lane, measures distance over all 128, closes
 * the cycle, and raises done when the group is halted.
 *
 * The snapshot lives in M itself (m->cycle), so two M instances may have
 * cycles open simultaneously; this removes the old process-wide blocker.
 * The calls for one M are still not thread-safe: the register file and
 * 16 KiB instruction window are shared by its lanes, so a host that uses
 * several threads must serialize them on one machine lock. */
int m_cycle_begin(M *m);
void m_cycle_step(M *m);
uint64_t m_cycle_commit(M *m);

/* Run at most max_steps steps, stopping early when done. */
uint64_t m_run(M *m, uint64_t max_steps);

int m_done(const M *m);

/* ----- memory, fetch, and exceptions ---------------------------------- */

/* Attach a flat little-endian RAM of `size` bytes.  `size` and the vCPU
 * PC are 64-bit, so a host that can back it may attach RAM larger than
 * 4 GiB (the library itself never allocates).  The buffer
 * belongs to the host and must outlive the machine.  Addresses below
 * size are RAM; addresses at or above it go to the optional bus
 * callbacks (MMIO), which return 1 on success and 0 to fault.
 * Instruction fetch reads RAM only.  Passing ram == NULL or size == 0
 * detaches and returns to the legacy prog[] machine.
 *
 * Attaching does not touch registers; it invalidates the instruction
 * window.  Returns 1 on success, 0 on bad arguments. */
int m_attach_memory(M *m, void *ram, uint64_t size,
                    lit_bus_read_fn bus_read, lit_bus_write_fn bus_write,
                    void *ctx);

/* Detach the memory and return to the legacy prog[] machine. */
void m_detach_memory(M *m);

/* Read/write one aligned-or-unaligned little-endian datum through the
 * same path the CPU uses.  size is 1, 2, 4, or 8.  Return 1 on success,
 * 0 on a fault.  These are host-side helpers for loaders and devices. */
int m_mem_read(M *m, uint64_t addr, int size, uint64_t *out);
int m_mem_write(M *m, uint64_t addr, int size, uint64_t value);

/* Exception state.  VBAR_EL1, ELR_EL1, ESR_EL1, and FAR_EL1 are scalar
 * vCPU state; SPSR_EL1 is saved per lane.  A zero or misaligned vector
 * base means "no handler", and a fault then halts the whole group
 * exactly like the legacy machine. */
void m_set_vbar(M *m, uint64_t vbar);
uint64_t m_get_esr(const M *m);
uint64_t m_get_elr(const M *m);
uint64_t m_get_far(const M *m);
uint32_t m_get_spsr(const M *m, int lane);

/* Async interrupt inputs.  level != 0 asserts the line, 0 deasserts it.
 * An IRQ uses the current-EL vector: VBAR_EL1 + 0x280 at EL1 or +0x480
 * at EL0; FIQ uses +0x300 or +0x500.  The group takes the exception at an instruction
 * boundary only when every lane has the matching DAIF bit clear; a mixed
 * mask defers the interrupt until the lanes agree.  A usable vector table
 * is required, otherwise the group halts without recording ELR/ESR/FAR.
 * Pending state is level-sensitive and is not cleared by ERET. */
void m_set_irq(M *m, int level);
void m_set_fiq(M *m, int level);
int m_irq_pending(const M *m);
int m_fiq_pending(const M *m);
int m_wfx_waiting(const M *m);

/* Post a WFE event (the host-side equivalent of SEV).  WFE consumes it
 * before parking; a parked WFE wakes on the next event or on IRQ/FIQ. */
void m_set_event(M *m);
int m_event_pending(const M *m);

/* Install the PSCI SMC/HVC conduit.  The callback receives the function
 * ID from x0 and arguments from x1..x3; on success it writes the result
 * that is returned in x0.  The board sets this for Linux-mode vCPUs. */
void m_set_psci(M *m, void *ctx,
                int (*fn)(void *ctx, uint32_t fn, uint64_t a1,
                          uint64_t a2, uint64_t a3, uint64_t *ret));

/* GICv3 distributor/redistributor hooks.  The board writes the
 * per-vCPU pending lines and enables the distributor; the CPU model
 * applies ICC PMR/IGRPEN1/GICD_CTLR semantics and drives the IRQ line.
 * SGI1R is forwarded to the board callback so IPIs can cross vCPUs. */
void m_gicv3_set_dist(M *m, int on);
void m_gicv3_set_line(M *m, int irq, int level);
void m_gicv3_refresh(M *m);
void m_gicv3_set_sgi_cb(M *m, void *ctx,
                        void (*fn)(void *ctx, uint32_t sgi,
                                   uint64_t targets, int all_other));

/* Advance the architected generic timer's physical counter and refresh
 * both timer control blocks.  The board calls this once per machine
 * cycle with its current tick count.  The timer contributes a level IRQ
 * to this vCPU; a guest clears it by disabling the timer or moving CVAL
 * beyond the counter. */
#define LIT_CNTFRQ_HZ 1000000ull
void m_timer_tick(M *m, uint64_t count);
int m_timer_level(const M *m);
uint64_t m_timer_count(const M *m);

/* ----- AArch64 subset encoders ---------------------------------------
 *
 * sf = 1 selects the 64-bit X view, sf = 0 the 32-bit W view.  rd/rn/rm
 * are 0..31.  In add/subtract-immediate and load/store forms, 31 is SP;
 * in the other implemented forms it is XZR.  Load/store instructions,
 * LSE atomics, CAS, LDXR/STXR, the architected generic timer, EL0/EL1,
 * the 4 KiB stage-1 MMU, synchronous exceptions, async IRQ/FIQ, and an
 * FP/SIMD/BF16 compatibility subset are implemented.  GICv3 lives in the
 * SoC layer and the ICC system registers; full AdvSIMD is not claimed.
 *
 * The encodings below are the real AArch64 encodings for these forms.
 */

/* Add/subtract, immediate (imm12, optionally shifted left by 12). */
uint32_t lit_a64_add_imm(int sf, int rd, int rn, uint32_t imm12, int lsl12);
uint32_t lit_a64_adds_imm(int sf, int rd, int rn, uint32_t imm12, int lsl12);
uint32_t lit_a64_sub_imm(int sf, int rd, int rn, uint32_t imm12, int lsl12);
uint32_t lit_a64_subs_imm(int sf, int rd, int rn, uint32_t imm12, int lsl12);

/* Add/subtract, shifted register (shift is LIT_SHIFT_*, amount 0..63). */
uint32_t lit_a64_add_reg(int sf, int rd, int rn, int rm, int shift, int amount);
uint32_t lit_a64_adds_reg(int sf, int rd, int rn, int rm, int shift, int amount);
uint32_t lit_a64_sub_reg(int sf, int rd, int rn, int rm, int shift, int amount);
uint32_t lit_a64_subs_reg(int sf, int rd, int rn, int rm, int shift, int amount);

/* Logical, shifted register.  invert turns AND into BIC, ORR into ORN,
 * EOR into EON, and ANDS into BICS. */
uint32_t lit_a64_and_reg(int sf, int rd, int rn, int rm, int shift, int amount);
uint32_t lit_a64_orr_reg(int sf, int rd, int rn, int rm, int shift, int amount);
uint32_t lit_a64_eor_reg(int sf, int rd, int rn, int rm, int shift, int amount);
uint32_t lit_a64_ands_reg(int sf, int rd, int rn, int rm, int shift, int amount);
uint32_t lit_a64_bic_reg(int sf, int rd, int rn, int rm, int shift, int amount);
uint32_t lit_a64_orn_reg(int sf, int rd, int rn, int rm, int shift, int amount);
uint32_t lit_a64_eon_reg(int sf, int rd, int rn, int rm, int shift, int amount);
uint32_t lit_a64_bics_reg(int sf, int rd, int rn, int rm, int shift, int amount);

/* Immediate shifts (UBFM/SBFM aliases). */
uint32_t lit_a64_lsl_imm(int sf, int rd, int rn, int amount);
uint32_t lit_a64_lsr_imm(int sf, int rd, int rn, int amount);
uint32_t lit_a64_asr_imm(int sf, int rd, int rn, int amount);

/* Register shifts (LSLV/LSRV/ASRV). */
uint32_t lit_a64_lsl_reg(int sf, int rd, int rn, int rm);
uint32_t lit_a64_lsr_reg(int sf, int rd, int rn, int rm);
uint32_t lit_a64_asr_reg(int sf, int rd, int rn, int rm);

/* Multiply-add and aliases.  madd computes Ra + Rn*Rm; msub computes
 * Ra - Rn*Rm.  mul uses Ra = XZR. */
uint32_t lit_a64_madd(int sf, int rd, int rn, int rm, int ra);
uint32_t lit_a64_msub(int sf, int rd, int rn, int rm, int ra);
uint32_t lit_a64_mul(int sf, int rd, int rn, int rm);

/* Division.  Division by zero returns 0, as on AArch64. */
uint32_t lit_a64_udiv(int sf, int rd, int rn, int rm);
uint32_t lit_a64_sdiv(int sf, int rd, int rn, int rm);

/* Compare and compare-negative, which are SUBS/ADDS with Rd = XZR. */
uint32_t lit_a64_cmp_imm(int sf, int rn, uint32_t imm12, int lsl12);
uint32_t lit_a64_cmp_reg(int sf, int rn, int rm, int shift, int amount);
uint32_t lit_a64_cmn_imm(int sf, int rn, uint32_t imm12, int lsl12);
uint32_t lit_a64_cmn_reg(int sf, int rn, int rm, int shift, int amount);

/* Move-wide immediates.  hw selects the 16-bit chunk (0..3). */
uint32_t lit_a64_movz(int sf, int rd, uint16_t imm16, int hw);
uint32_t lit_a64_movn(int sf, int rd, uint16_t imm16, int hw);
uint32_t lit_a64_movk(int sf, int rd, uint16_t imm16, int hw);

/* Register moves and NOT. */
uint32_t lit_a64_mov(int sf, int rd, int rm);
uint32_t lit_a64_mvn(int sf, int rd, int rm);

/* Emit a MOVZ/MOVK sequence for a value.  Writes up to four words into
 * out[] and returns the count, or 0 if cap is too small. */
uint32_t lit_a64_mov_imm(int sf, int rd, uint64_t value,
                        uint32_t *out, int cap);

/* Branches.  Offsets are signed byte offsets from the branch word. */
uint32_t lit_a64_b(int32_t off);
uint32_t lit_a64_bl(int32_t off);
uint32_t lit_a64_bcond(int cond, int32_t off);
uint32_t lit_a64_cbz(int sf, int rt, int32_t off);
uint32_t lit_a64_cbnz(int sf, int rt, int32_t off);
uint32_t lit_a64_br(int rn);
uint32_t lit_a64_blr(int rn);
uint32_t lit_a64_ret(int rn);

/* Load/store.  size is 0 byte, 1 halfword, 2 word, 3 doubleword.
 * lit_a64_ldr_signed_imm takes size 0..2 and sign-extends to 64 bits.
 * The pre/post forms update the base register; mode is LIT_LDST_*.
 * The register-offset forms address [Xn, Xm]; scaled nonzero shifts
 * Xm left by the access size, as in LDR Wt, [Xn, Xm, LSL #2]. */
uint32_t lit_a64_ldr_imm(int size, int rt, int rn, uint32_t imm12);
uint32_t lit_a64_str_imm(int size, int rt, int rn, uint32_t imm12);
uint32_t lit_a64_ldr_signed_imm(int size, int rt, int rn, uint32_t imm12);
uint32_t lit_a64_ldr_reg(int size, int rt, int rn, int rm, int scaled);
uint32_t lit_a64_str_reg(int size, int rt, int rn, int rm, int scaled);
uint32_t lit_a64_ldr_reg_signed(int size, int rt, int rn, int rm,
                               int scaled);
uint32_t lit_a64_ldur(int size, int rt, int rn, int32_t off);
uint32_t lit_a64_stur(int size, int rt, int rn, int32_t off);
uint32_t lit_a64_ldur_signed(int size, int rt, int rn, int32_t off);
uint32_t lit_a64_ldr_indexed(int size, int rt, int rn, int32_t off, int mode);
uint32_t lit_a64_str_indexed(int size, int rt, int rn, int32_t off, int mode);

/* Load/store pair.  sf=1 is the X pair, sf=0 the W pair.  off is a byte
 * offset; mode is LIT_LDST_OFFSET/PRE/POST. */
uint32_t lit_a64_ldp(int sf, int rt, int rt2, int rn, int32_t off, int mode);
uint32_t lit_a64_stp(int sf, int rt, int rt2, int rn, int32_t off, int mode);

/* PC-relative literal loads (byte offset from the instruction word). */
uint32_t lit_a64_ldr_literal(int sf, int rt, int32_t off);
uint32_t lit_a64_ldrsw_literal(int rt, int32_t off);

/* PC-relative addresses.  ADRP forms the page delta from pc to target. */
uint32_t lit_a64_adr(int rd, int64_t off);
uint32_t lit_a64_adrp(int rd, uint64_t pc, uint64_t target);

/* Logical immediate (AND/ORR/EOR/ANDS).  Returns 0 when the immediate
 * has no A64 bitmask encoding. */
uint32_t lit_a64_logic_imm(int sf, int op, int rd, int rn, uint64_t imm);

/* Conditional select family. */
uint32_t lit_a64_csel(int sf, int rd, int rn, int rm, int cond);
uint32_t lit_a64_csinc(int sf, int rd, int rn, int rm, int cond);
uint32_t lit_a64_csinv(int sf, int rd, int rn, int rm, int cond);
uint32_t lit_a64_csneg(int sf, int rd, int rn, int rm, int cond);

/* Synchronous exceptions and system registers.  The lit_sysreg IDs below
 * are the official (op0, op1, CRn, CRm, op2) tuples; MPIDR_EL1 and
 * CurrentEL are read-only, the rest are readable and writable. */
uint32_t lit_a64_svc(uint16_t imm16);
uint32_t lit_a64_hvc(uint16_t imm16);
uint32_t lit_a64_smc(uint16_t imm16);
uint32_t lit_a64_eret(void);

enum {
    LIT_SR_MPIDR_EL1 = 0,
    LIT_SR_CURRENTEL,
    LIT_SR_DAIF,
    LIT_SR_VBAR_EL1,
    LIT_SR_ESR_EL1,
    LIT_SR_ELR_EL1,
    LIT_SR_SPSR_EL1,
    LIT_SR_FAR_EL1,
    LIT_SR_TPIDRRO_EL0,
    LIT_SR_CNTFRQ_EL0,
    LIT_SR_CNTPCT_EL0,
    LIT_SR_CNTVCT_EL0,
    LIT_SR_CNTP_TVAL_EL0,
    LIT_SR_CNTP_CTL_EL0,
    LIT_SR_CNTP_CVAL_EL0,
    LIT_SR_CNTV_TVAL_EL0,
    LIT_SR_CNTV_CTL_EL0,
    LIT_SR_CNTV_CVAL_EL0,
    LIT_SR_CNTVOFF_EL2,
    LIT_SR_CNTKCTL_EL1,
    LIT_SR_SP_EL0,
    LIT_SR_SPSEL,
    LIT_SR_SCTLR_EL1,
    LIT_SR_TCR_EL1,
    LIT_SR_TTBR0_EL1,
    LIT_SR_TTBR1_EL1,
    LIT_SR_MAIR_EL1,
    LIT_SR_CONTEXTIDR_EL1,
    LIT_SR_CPACR_EL1,
    LIT_SR_TPIDR_EL0,
    LIT_SR_TPIDR_EL1,
    LIT_SR_MIDR_EL1,
    LIT_SR_CTR_EL0,
    LIT_SR_DCZID_EL0,
    LIT_SR_CLIDR_EL1,
    LIT_SR_CCSIDR_EL1,
    LIT_SR_CSSELR_EL1,
    LIT_SR_ID_AA64MMFR0_EL1,
    LIT_SR_ID_AA64PFR0_EL1,
    LIT_SR_ID_AA64ISAR1_EL1,
    LIT_SR_ICC_SRE_EL1,
    LIT_SR_ICC_CTLR_EL1,
    LIT_SR_ICC_PMR_EL1,
    LIT_SR_ICC_BPR1_EL1,
    LIT_SR_ICC_IGRPEN1_EL1,
    LIT_SR_ICC_IAR1_EL1,
    LIT_SR_ICC_EOIR1_EL1,
    LIT_SR_ICC_DIR_EL1,
    LIT_SR_ICC_RPR_EL1,
    LIT_SR_ICC_HPPIR1_EL1,
    LIT_SR_ICC_AP0R0_EL1,
    LIT_SR_ICC_AP0R1_EL1,
    LIT_SR_ICC_AP1R0_EL1,
    LIT_SR_ICC_AP1R1_EL1,
    LIT_SR_ICC_SGI1R_EL1,
    LIT_SR_ICC_ASGI1R_EL1,
    LIT_SR_ICC_SGI0R_EL1
};

uint32_t lit_a64_mrs(int rt, int sysreg);
uint32_t lit_a64_msr(int rt, int sysreg);

/* Atomics beyond the LSE arithmetic family: compare-and-swap and the
 * load/store-exclusive pair.  size is 0..3 for 8/16/32/64 bits.  The
 * acquire/release variants encode the official LDAXR/STLXR words; the
 * model has no weak memory model, so they behave like LDXR/STXR. */
uint32_t lit_a64_cas(int size, int rs, int rt, int rn);
uint32_t lit_a64_ldxr(int size, int rt, int rn);
uint32_t lit_a64_ldaxr(int size, int rt, int rn);
uint32_t lit_a64_stxr(int size, int rs, int rt, int rn);
uint32_t lit_a64_stlxr(int size, int rs, int rt, int rn);

/* System and control.  lit_a64_mrs_coreid encodes MRS Xd, MPIDR_EL1.
 * MPIDR_EL1 is the official AArch64 vCPU-identity register: every lane
 * of one M returns 0x40000000 | vcpu_id, with the id in Aff2:Aff1:Aff0.
 * HLT stops the whole robot group. */
uint32_t lit_a64_nop(void);
uint32_t lit_a64_msr_daifset(uint8_t imm);
uint32_t lit_a64_msr_daifclr(uint8_t imm);
uint32_t lit_a64_msr_spsel(int el1);
uint32_t lit_a64_wfi(void);
uint32_t lit_a64_wfe(void);
uint32_t lit_a64_sev(void);
uint32_t lit_a64_hlt(uint16_t imm16);
uint32_t lit_a64_mrs_coreid(int rd);

#endif
