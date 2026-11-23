#ifndef LIT_H
#define LIT_H

#include <stdint.h>

/* LIT: one 128-core AArch64 processor.  Each core owns the integer
 * register file x0..x30, a stack pointer SP, an NZCV byte, a program
 * counter, and EL1 exception state.  Register 31 is XZR in most forms
 * and SP in the add/subtract-immediate and load/store base forms, exactly
 * as the A64 architecture says.  All cores share one von Neumann address
 * space: with RAM attached the PC is a real address, instructions are
 * fetched from RAM through the 16 KiB window below, and loads/stores use
 * the same bus.  Instructions are real 32-bit AArch64 words, not a
 * private 64-bit format.
 *
 * The same register files hold the LIT graph.  There is no second
 * state array and no second design:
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
 * x1/x2 to reconnect the graph from computed results; the graph step
 * reads those words as F.  The machine cycle is one A64 issue plus one
 * graph transition over all 128 slots.
 *
 * The machine geometry is:
 *
 *     128 cores * 32 registers * 8 bytes = 32,768 bytes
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

/* One M is the whole machine: the 128-core register file, the graph
 * state held in that same file, one PC and flags per core, and one
 * shared address space.
 *
 *   x[c][r]    core c register r (r == 31 reads as XZR); r = 0..3
 *              carries the graph map above
 *   sp[c]      core c stack pointer (the SP view of register 31)
 *   pc[c]      A64 program counter, a byte address (4-byte aligned)
 *   nzcv[c]    N=8, Z=4, C=2, V=1
 *   halted[c]  core has stopped
 *   prog[]     16 KiB instruction window, also the whole code store when
 *              no RAM is attached
 *   done       every core is halted
 *   distance   weighted Hamming between the old and new V of the last
 *              machine cycle
 *
 * When mem is attached, pc[] is an address in the attached RAM and the
 * instruction window is refilled from it 16 KiB at a time.  Without RAM,
 * pc[] is a byte offset into prog[] and the machine behaves exactly as
 * before.  Every instruction is an official ARMv8-A A64 word.  The
 * implemented subset is listed in docs/en/isa.md; a word outside that
 * subset traps as undefined (or halts the core when no vector table is
 * installed) instead of being given a private meaning. */
typedef struct {
    uint64_t x[LIT_N][LIT_REGS];
    uint64_t sp[LIT_N];
    uint32_t pc[LIT_N];
    uint8_t  nzcv[LIT_N];
    uint8_t  halted[LIT_N];
    uint32_t prog[LIT_PROG_MAX];
    int      prog_len;
    int      done;
    uint64_t distance;

    /* von Neumann memory: RAM at [0, mem_size), devices above it. */
    uint8_t *mem;
    uint64_t mem_size;
    lit_bus_read_fn  bus_read;
    lit_bus_write_fn bus_write;
    void *bus_ctx;
    uint32_t icache_base;
    uint8_t  icache_valid;

    /* EL1 synchronous exception state, per core. */
    uint64_t vbar[LIT_N];
    uint64_t elr[LIT_N];
    uint64_t esr[LIT_N];
    uint64_t far[LIT_N];
    uint32_t spsr[LIT_N];
    uint8_t  daif[LIT_N];   /* D=8, A=4, I=2, F=1 (masked when set) */
} M;

/* Zero the whole machine, including the register file and program. */
void m_clear(M *m);

/* Install a program and reset every core to pc = 0, running.  Values
 * already in registers are preserved; call m_clear() first for a cold
 * start.  Returns the instruction count, or -1 on bad arguments. */
int m_load_program(M *m, const uint32_t *code, int n);

/* Reset PCs, halt flags, and done; keep registers and program. */
void m_reset(M *m);

/* Host-side test shim: load the one-instruction program `insn` and reset
 * every core to pc = 0.  Broadcast itself is automatic machine behavior
 * (the shared program issues to every live hart each cycle), not an
 * instruction a guest writes; this helper only makes a tiny test program. */
void m_broadcast(M *m, uint32_t insn);

/* Register and PC access for the host.  Register 31 reads as 0 and
 * discards writes. */
void m_set_reg(M *m, int core, int reg, uint64_t value);
uint64_t m_get_reg(const M *m, int core, int reg);
void m_set_sp(M *m, int core, uint64_t value);
uint64_t m_get_sp(const M *m, int core);
void m_set_pc(M *m, int core, uint32_t pc);
uint32_t m_get_pc(const M *m, int core);

/* Per-hart lifecycle for a host that owns each vCPU.  m_core_reset is a
 * full CPU reset of one hart: x0..x30, SP, NZCV, PC, halt, and EL1 state
 * are cleared, and the hart starts at `entry`.  Because x0..x3 are the
 * graph quartet, resetting one hart also clears that slot; the board
 * must reinstall its graph rule and V if it wants the slot to survive.
 * m_core_start wakes a hart at `entry` without touching its registers.
 * m_core_stop halts it; done rises when the last running hart stops.
 * None of these may be called while a split cycle is open. */
void m_core_reset(M *m, int core, uint32_t entry);
void m_core_start(M *m, int core, uint32_t entry);
void m_core_stop(M *m, int core);
int m_core_running(const M *m, int core);
int m_running_count(const M *m);

/* Initialize the graph half of the register file.  Every slot gets an
 * identity source, gain 0, and Hamming weight 1.  This writes x0..x3
 * only; x4..x30 are left alone. */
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
 *   3. issue one A64 instruction on every live core;
 *   4. commit V_next to x0 (the graph owns x0) and the A64 writes to
 *      the other registers, then measure d(old V, new V).
 *
 * F is read before the A64 issue, so a src/gain written by this cycle's
 * A64 instruction reconnects the graph on the next cycle.  Cores may
 * diverge because each has its own PC.  done rises when all cores halt;
 * the graph transition of that same cycle is still committed. */
void m_step(M *m);

/* The same machine cycle, split so a VMM can execute harts on separate
 * vCPUs:
 *
 *     if (m_cycle_begin(m)) {
 *         for each hart: m_cycle_step(m, hart);   // any order
 *         m_cycle_commit(m);
 *     }
 *
 * m_cycle_begin snapshots V and the weights and computes V_next,
 * m_cycle_step executes one instruction for one hart (a halted hart
 * still counts as arrived), and m_cycle_commit installs V_next into x0
 * for every slot, measures distance, and raises done.  The graph result
 * of the cycle — V and distance — is identical to m_step regardless of
 * the order in which harts are stepped: V_next comes from the
 * start-of-cycle snapshot and is installed once, at commit.  A64 side
 * effects (registers, PC, memory, MMIO) land when a hart is stepped, so
 * harts that exchange data through shared RAM must synchronize their own
 * accesses.  A hart must be stepped at most once per cycle; a repeated
 * call is ignored.  m_cycle_commit does not require every hart, but a
 * correct VMM steps all of them.
 *
 * Only one cycle may be open process-wide, because the V snapshot is
 * static.  These calls are not thread-safe by themselves: a host that
 * uses several threads must serialize begin/step/commit on one machine
 * lock (or use a single-threaded execution barrier).  The instruction
 * window is shared too, so per-hart execution must not run concurrently
 * without that lock.  This is the contract a QEMU vCPU accelerator uses;
 * see docs/en/qemu.md. */
int m_cycle_begin(M *m);
void m_cycle_step(M *m, int core);
uint64_t m_cycle_commit(M *m);

/* Run at most max_steps steps, stopping early when done. */
uint64_t m_run(M *m, uint64_t max_steps);

int m_done(const M *m);

/* ----- memory, fetch, and exceptions ---------------------------------- */

/* Attach a flat little-endian RAM of `size` bytes.  The buffer belongs to
 * the host and must outlive the machine; the library never allocates.
 * Addresses below size are RAM; addresses at or above it go to the
 * optional bus callbacks (MMIO), which return 1 on success and 0 to
 * fault.  Instruction fetch reads RAM only.  Passing ram == NULL or
 * size == 0 detaches and returns to the legacy prog[] machine.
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

/* Exception state, per core.  VBAR_EL1 is the vector base; a zero or
 * misaligned base means "no handler", and a fault then halts the core
 * exactly like the legacy machine. */
void m_set_vbar(M *m, int core, uint64_t vbar);
uint64_t m_get_esr(const M *m, int core);
uint64_t m_get_elr(const M *m, int core);
uint64_t m_get_far(const M *m, int core);
uint32_t m_get_spsr(const M *m, int core);

/* ----- AArch64 subset encoders ---------------------------------------
 *
 * sf = 1 selects the 64-bit X view, sf = 0 the 32-bit W view.  rd/rn/rm
 * are 0..31.  In add/subtract-immediate and load/store forms, 31 is SP;
 * in the other implemented forms it is XZR.  Load/store instructions and
 * synchronous EL1 exceptions are implemented; FP/SIMD, the MMU, and
 * interrupts are not.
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
uint32_t lit_a64_eret(void);

enum {
    LIT_SR_MPIDR_EL1 = 0,
    LIT_SR_CURRENTEL,
    LIT_SR_DAIF,
    LIT_SR_VBAR_EL1,
    LIT_SR_ESR_EL1,
    LIT_SR_ELR_EL1,
    LIT_SR_SPSR_EL1,
    LIT_SR_FAR_EL1
};

uint32_t lit_a64_mrs(int rt, int sysreg);
uint32_t lit_a64_msr(int rt, int sysreg);

/* System and control.  lit_a64_mrs_coreid encodes MRS Xd, MPIDR_EL1.
 * MPIDR_EL1 is the official AArch64 core-identity register: this machine
 * returns 0x40000000 | core_number, with the number in Aff2:Aff1:Aff0.
 * HLT stops the core. */
uint32_t lit_a64_nop(void);
uint32_t lit_a64_hlt(uint16_t imm16);
uint32_t lit_a64_mrs_coreid(int rd);

#endif
