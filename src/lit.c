/*
 * lit.c — one LIT vCPU: a 128-lane robot group with the LIT graph
 *
 * One M is one vCPU.  It contains LIT_N compute clusters (lanes).  The
 * lanes share one program counter and one instruction stream: every
 * cycle issues the same A64 word to all 128 lanes, and HLT stops the
 * whole group.  A lane owns its integer register file, stack pointer,
 * NZCV, DAIF, and SPSR_EL1; there is no per-lane PC and no per-lane
 * early halt.  The SoC is 128 such vCPUs; this file models one.
 *
 * When the host attaches RAM the machine is von Neumann: instructions
 * and data share one flat address space, and fetch reads RAM 16 KiB at
 * a time into the prog[] window.  Without RAM, prog[] is the whole code
 * store.  Instructions are real 32-bit AArch64 encodings; the subset is
 * listed in lit.h and docs/en/isa.md.
 *
 * The graph is not a second machine and not a second state array.  It
 * is a fixed register map inside the same file, and lane i owns slot i:
 *
 *     x0 = V, x1 = src, x2 = gain, x3 = weight.
 *
 * Each slot has one in-edge.  Each machine cycle snapshots V, computes
 *
 *     V_next[i] = V[src[i]] * gain[i]
 *
 * from that snapshot and the current F registers, issues one A64
 * instruction on all 128 lanes, and commits V_next to x0 in every lane.
 * The A64 program is therefore the reconnection mechanism: writing
 * x1/x2 changes the graph from the next cycle onward.
 *
 * The lanes of one vCPU report the vCPU identity:
 *
 *     MRS Xd, MPIDR_EL1
 *
 * returns 0x40000000 | m->id, the same value in every lane.  There is
 * a 4 KiB stage-1 MMU, EL0/EL1, and an FP/SIMD/BF16 compatibility
 * subset; no dynamic allocation.  The register files are
 * 128 * 32 * 8 + 128 * 32 * 16 = 96 KiB; the whole M stays in static/global storage and
 * grows by the instruction window and exception state (see sizeof(M) in
 * the checks).
 *
 * Build:
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -c lit.c
 */

#include "lit.h"

#include <stdint.h>
#include <string.h>

#define LIT_A64_SIGN64 0x8000000000000000ull
#define LIT_A64_MASK32 0xFFFFFFFFull

/* What went wrong while one lane executed a data instruction.  The
 * group driver stops at the first such lane and raises one group
 * exception, so later lanes do not run and earlier lane effects stand. */
typedef struct {
    uint8_t  undef;   /* word outside the implemented subset */
    uint8_t  fault;   /* data abort on this lane */
    uint8_t  write;   /* the faulting access was a store */
    uint32_t fsc;     /* fault status code; 0 means translation */
    uint64_t far;     /* faulting virtual address */
} LaneFault;

static int popcount_u64(uint64_t x);
static uint64_t reg_read(const M *m, int lane, int reg);
static void reg_write(M *m, int lane, int reg, uint64_t value);
static uint64_t sp_read(const M *m, int lane);
static void sp_write(M *m, int lane, uint64_t value);
static int64_t sign_extend(uint64_t value, int bits);
static uint64_t shift_value(uint64_t v, int kind, int amount, int sf);
static int cond_ok(uint8_t nzcv, int cond);
static void flags_nz(M *m, int lane, uint64_t result, int sf);
static void flags_addsub(
    M *m, int lane, uint64_t a, uint64_t b, uint64_t result, int sub, int sf
);
static void exec_lane(
    M *m, int lane, uint32_t insn, uint64_t *next, LaneFault *f
);
static uint64_t graph_next_slot(
    const M *m, int i, const uint64_t old_v[LIT_N]
);
static uint64_t slot_v(const M *m, int i);
static uint64_t slot_weight(const M *m, int i);

static int pc_ok(const M *m, uint64_t pc);
static int fetch_word(M *m, uint64_t pc, uint32_t *insn, uint32_t *fsc);
static int mmu_on(const M *m);
static int mmu_translate(M *m, uint64_t va, int write, int fetch,
                         uint64_t *pa, uint32_t *fsc);
static int data_read(M *m, uint64_t va, int n, uint64_t *out,
                     LaneFault *f);
static int data_write(M *m, uint64_t va, int n, uint64_t value,
                      LaneFault *f);
static int raise_sync(
    M *m, uint32_t ec, uint32_t iss, int il,
    uint64_t elr, uint64_t far, uint64_t *next
);
static void group_divergence(M *m, uint64_t pc, uint64_t *next);
static void vcpu_issue_one(M *m);
static uint64_t pstate_from(const M *m, int lane);
static void pstate_to(M *m, int lane, uint64_t spsr);
static int sysreg_id(int o0, int op1, int crn, int crm, int op2);
static int sysreg_writable(int id);
static uint64_t sysreg_read(M *m, int lane, int id);
static void sysreg_write(M *m, int lane, int id, uint64_t value);
static int decode_bitmask(
    int sf, int n, int imms, int immr, uint64_t *out
);
/* ----- instruction encoders ------------------------------------------- */

static uint32_t enc_dp_imm(
    int sf, int sub, int setflags, int rd, int rn,
    uint32_t imm12, int lsl12
) {
    uint32_t w = 0x11000000u;

    if (sf)
        w |= 0x80000000u;
    if (sub)
        w |= 0x40000000u;
    if (setflags)
        w |= 0x20000000u;
    if (lsl12)
        w |= 0x00400000u;
    w |= (imm12 & 0xFFFu) << 10;
    w |= ((uint32_t)rn & 31u) << 5;
    w |= (uint32_t)rd & 31u;
    return w;
}

static uint32_t enc_dp_reg(
    int sf, int sub, int setflags, int rd, int rn, int rm,
    int shift, int amount
) {
    uint32_t w = 0x0B000000u;

    if (sf)
        w |= 0x80000000u;
    if (sub)
        w |= 0x40000000u;
    if (setflags)
        w |= 0x20000000u;
    w |= ((uint32_t)shift & 3u) << 22;
    w |= ((uint32_t)rm & 31u) << 16;
    w |= ((uint32_t)amount & 0x3Fu) << 10;
    w |= ((uint32_t)rn & 31u) << 5;
    w |= (uint32_t)rd & 31u;
    return w;
}

static uint32_t enc_logic(
    int sf, int op, int invert, int rd, int rn, int rm,
    int shift, int amount
) {
    uint32_t w = 0x0A000000u;

    if (sf)
        w |= 0x80000000u;
    w |= ((uint32_t)op & 3u) << 29;
    if (invert)
        w |= 0x00200000u;
    w |= ((uint32_t)shift & 3u) << 22;
    w |= ((uint32_t)rm & 31u) << 16;
    w |= ((uint32_t)amount & 0x3Fu) << 10;
    w |= ((uint32_t)rn & 31u) << 5;
    w |= (uint32_t)rd & 31u;
    return w;
}

uint32_t lit_a64_add_imm(int sf, int rd, int rn, uint32_t imm12, int lsl12) {
    return enc_dp_imm(sf, 0, 0, rd, rn, imm12, lsl12);
}

uint32_t lit_a64_adds_imm(int sf, int rd, int rn, uint32_t imm12, int lsl12) {
    return enc_dp_imm(sf, 0, 1, rd, rn, imm12, lsl12);
}

uint32_t lit_a64_sub_imm(int sf, int rd, int rn, uint32_t imm12, int lsl12) {
    return enc_dp_imm(sf, 1, 0, rd, rn, imm12, lsl12);
}

uint32_t lit_a64_subs_imm(int sf, int rd, int rn, uint32_t imm12, int lsl12) {
    return enc_dp_imm(sf, 1, 1, rd, rn, imm12, lsl12);
}

uint32_t lit_a64_add_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_dp_reg(sf, 0, 0, rd, rn, rm, shift, amount);
}

uint32_t lit_a64_adds_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_dp_reg(sf, 0, 1, rd, rn, rm, shift, amount);
}

uint32_t lit_a64_sub_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_dp_reg(sf, 1, 0, rd, rn, rm, shift, amount);
}

uint32_t lit_a64_subs_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_dp_reg(sf, 1, 1, rd, rn, rm, shift, amount);
}

uint32_t lit_a64_and_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_logic(sf, LIT_LOGIC_AND, 0, rd, rn, rm, shift, amount);
}

uint32_t lit_a64_orr_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_logic(sf, LIT_LOGIC_ORR, 0, rd, rn, rm, shift, amount);
}

uint32_t lit_a64_eor_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_logic(sf, LIT_LOGIC_EOR, 0, rd, rn, rm, shift, amount);
}

uint32_t lit_a64_ands_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_logic(sf, LIT_LOGIC_ANDS, 0, rd, rn, rm, shift, amount);
}

uint32_t lit_a64_bic_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_logic(sf, LIT_LOGIC_AND, 1, rd, rn, rm, shift, amount);
}

uint32_t lit_a64_orn_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_logic(sf, LIT_LOGIC_ORR, 1, rd, rn, rm, shift, amount);
}

uint32_t lit_a64_eon_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_logic(sf, LIT_LOGIC_EOR, 1, rd, rn, rm, shift, amount);
}

uint32_t lit_a64_bics_reg(
    int sf, int rd, int rn, int rm, int shift, int amount
) {
    return enc_logic(sf, LIT_LOGIC_ANDS, 1, rd, rn, rm, shift, amount);
}

/* UBFM/SBFM encode the immediate shifts. */
static uint32_t enc_bitfield(
    int sf, int opc, int rd, int rn, int immr, int imms
) {
    uint32_t w = 0x13000000u;

    if (sf)
        w |= 0x80000000u;
    w |= ((uint32_t)opc & 3u) << 29;
    if (sf)
        w |= 0x00400000u;                 /* N = sf */
    w |= ((uint32_t)immr & 0x3Fu) << 16;
    w |= ((uint32_t)imms & 0x3Fu) << 10;
    w |= ((uint32_t)rn & 31u) << 5;
    w |= (uint32_t)rd & 31u;
    return w;
}

uint32_t lit_a64_lsl_imm(int sf, int rd, int rn, int amount) {
    int width = sf ? 64 : 32;

    if (amount < 0 || amount >= width)
        return 0;
    return enc_bitfield(sf, 2, rd, rn, (-amount) & (width - 1), width - 1 - amount);
}

uint32_t lit_a64_lsr_imm(int sf, int rd, int rn, int amount) {
    int width = sf ? 64 : 32;

    if (amount < 0 || amount >= width)
        return 0;
    return enc_bitfield(sf, 2, rd, rn, amount, width - 1);
}

uint32_t lit_a64_asr_imm(int sf, int rd, int rn, int amount) {
    int width = sf ? 64 : 32;

    if (amount < 0 || amount >= width)
        return 0;
    return enc_bitfield(sf, 0, rd, rn, amount, width - 1);
}

static uint32_t enc_shift_reg(
    int sf, int kind, int rd, int rn, int rm
) {
    uint32_t base = sf ? 0x9AC00000u : 0x1AC00000u;

    if (kind == LIT_SHIFT_LSL)
        base |= 0x00002000u;
    else if (kind == LIT_SHIFT_LSR)
        base |= 0x00002400u;
    else if (kind == LIT_SHIFT_ASR)
        base |= 0x00002800u;
    else
        return 0;
    base |= ((uint32_t)rm & 31u) << 16;
    base |= ((uint32_t)rn & 31u) << 5;
    base |= (uint32_t)rd & 31u;
    return base;
}

uint32_t lit_a64_lsl_reg(int sf, int rd, int rn, int rm) {
    return enc_shift_reg(sf, LIT_SHIFT_LSL, rd, rn, rm);
}

uint32_t lit_a64_lsr_reg(int sf, int rd, int rn, int rm) {
    return enc_shift_reg(sf, LIT_SHIFT_LSR, rd, rn, rm);
}

uint32_t lit_a64_asr_reg(int sf, int rd, int rn, int rm) {
    return enc_shift_reg(sf, LIT_SHIFT_ASR, rd, rn, rm);
}

static uint32_t enc_madd(
    int sf, int sub, int rd, int rn, int rm, int ra
) {
    uint32_t w = sf ? 0x9B000000u : 0x1B000000u;

    if (sub)
        w |= 0x00008000u;
    w |= ((uint32_t)rm & 31u) << 16;
    w |= ((uint32_t)ra & 31u) << 10;
    w |= ((uint32_t)rn & 31u) << 5;
    w |= (uint32_t)rd & 31u;
    return w;
}

uint32_t lit_a64_madd(int sf, int rd, int rn, int rm, int ra) {
    return enc_madd(sf, 0, rd, rn, rm, ra);
}

uint32_t lit_a64_msub(int sf, int rd, int rn, int rm, int ra) {
    return enc_madd(sf, 1, rd, rn, rm, ra);
}

uint32_t lit_a64_mul(int sf, int rd, int rn, int rm) {
    return enc_madd(sf, 0, rd, rn, rm, 31);
}

static uint32_t enc_div(int sf, int is_signed, int rd, int rn, int rm) {
    uint32_t w = sf ? 0x9AC00000u : 0x1AC00000u;

    w |= is_signed ? 0x00000C00u : 0x00000800u;
    w |= ((uint32_t)rm & 31u) << 16;
    w |= ((uint32_t)rn & 31u) << 5;
    w |= (uint32_t)rd & 31u;
    return w;
}

uint32_t lit_a64_udiv(int sf, int rd, int rn, int rm) {
    return enc_div(sf, 0, rd, rn, rm);
}

uint32_t lit_a64_sdiv(int sf, int rd, int rn, int rm) {
    return enc_div(sf, 1, rd, rn, rm);
}

uint32_t lit_a64_cmp_imm(int sf, int rn, uint32_t imm12, int lsl12) {
    return enc_dp_imm(sf, 1, 1, 31, rn, imm12, lsl12);
}

uint32_t lit_a64_cmp_reg(
    int sf, int rn, int rm, int shift, int amount
) {
    return enc_dp_reg(sf, 1, 1, 31, rn, rm, shift, amount);
}

uint32_t lit_a64_cmn_imm(int sf, int rn, uint32_t imm12, int lsl12) {
    return enc_dp_imm(sf, 0, 1, 31, rn, imm12, lsl12);
}

uint32_t lit_a64_cmn_reg(
    int sf, int rn, int rm, int shift, int amount
) {
    return enc_dp_reg(sf, 0, 1, 31, rn, rm, shift, amount);
}

static uint32_t enc_movwide(
    int sf, int opc, int rd, uint16_t imm16, int hw
) {
    uint32_t base;
    int maxhw = sf ? 3 : 1;

    if (hw < 0 || hw > maxhw)
        return 0;
    if (sf)
        base = 0x92800000u;   /* MOVN opc == 00 */
    else
        base = 0x12800000u;
    base |= ((uint32_t)opc & 3u) << 29;
    base |= ((uint32_t)hw & 3u) << 21;
    base |= (uint32_t)imm16 << 5;
    base |= (uint32_t)rd & 31u;
    return base;
}

uint32_t lit_a64_movz(int sf, int rd, uint16_t imm16, int hw) {
    return enc_movwide(sf, 2, rd, imm16, hw);
}

uint32_t lit_a64_movn(int sf, int rd, uint16_t imm16, int hw) {
    return enc_movwide(sf, 0, rd, imm16, hw);
}

uint32_t lit_a64_movk(int sf, int rd, uint16_t imm16, int hw) {
    return enc_movwide(sf, 3, rd, imm16, hw);
}

uint32_t lit_a64_mov(int sf, int rd, int rm) {
    return enc_logic(sf, LIT_LOGIC_ORR, 0, rd, 31, rm, 0, 0);
}

uint32_t lit_a64_mvn(int sf, int rd, int rm) {
    return enc_logic(sf, LIT_LOGIC_ORR, 1, rd, 31, rm, 0, 0);
}

uint32_t lit_a64_mov_imm(
    int sf, int rd, uint64_t value, uint32_t *out, int cap
) {
    int chunks = sf ? 4 : 2;
    int first = -1;
    int count = 0;
    int k = 0;

    if (out == 0 || cap <= 0)
        return 0;
    if (!sf)
        value &= LIT_A64_MASK32;
    for (int i = 0; i < chunks; ++i) {
        if (((value >> (16 * i)) & 0xFFFFu) != 0) {
            first = i;
            break;
        }
    }
    if (first < 0) {
        out[0] = lit_a64_movz(sf, rd, 0, 0);
        return 1;
    }
    for (int i = first; i < chunks; ++i) {
        if (((value >> (16 * i)) & 0xFFFFu) != 0)
            ++count;
    }
    if (count > cap)
        return 0;
    out[k++] = lit_a64_movz(
        sf, rd, (uint16_t)(value >> (16 * first)), first
    );
    for (int i = first + 1; i < chunks; ++i) {
        uint16_t piece = (uint16_t)(value >> (16 * i));

        if (piece != 0)
            out[k++] = lit_a64_movk(sf, rd, piece, i);
    }
    return (uint32_t)k;
}

static uint32_t enc_branch(int base, int32_t off, int bits) {
    int32_t limit = 1 << (bits + 1);   /* signed imm -> bytes */
    uint32_t imm;

    if ((off & 3) != 0 || off < -limit || off > limit - 4)
        return 0;
    imm = ((uint32_t)off >> 2) & ((1u << bits) - 1u);
    return (uint32_t)base | imm;
}

uint32_t lit_a64_b(int32_t off) {
    return enc_branch(0x14000000, off, 26);
}

uint32_t lit_a64_bl(int32_t off) {
    return enc_branch(0x94000000, off, 26);
}

uint32_t lit_a64_bcond(int cond, int32_t off) {
    uint32_t w;
    int32_t limit = 1 << 20;

    if (cond < 0 || cond > LIT_COND_NV)
        return 0;
    if ((off & 3) != 0 || off < -limit || off > limit - 4)
        return 0;
    w = 0x54000000u;
    w |= (((uint32_t)off >> 2) & 0x7FFFFu) << 5;
    w |= (uint32_t)cond & 0xFu;
    return w;
}

static uint32_t enc_cbz(int sf, int rt, int32_t off, int nz) {
    uint32_t w = sf ? 0xB4000000u : 0x34000000u;
    int32_t limit = 1 << 20;

    if ((off & 3) != 0 || off < -limit || off > limit - 4)
        return 0;
    if (nz)
        w |= 0x01000000u;
    w |= (((uint32_t)off >> 2) & 0x7FFFFu) << 5;
    w |= (uint32_t)rt & 31u;
    return w;
}

uint32_t lit_a64_cbz(int sf, int rt, int32_t off) {
    return enc_cbz(sf, rt, off, 0);
}

uint32_t lit_a64_cbnz(int sf, int rt, int32_t off) {
    return enc_cbz(sf, rt, off, 1);
}

uint32_t lit_a64_br(int rn) {
    return 0xD61F0000u | (((uint32_t)rn & 31u) << 5);
}

uint32_t lit_a64_blr(int rn) {
    return 0xD63F0000u | (((uint32_t)rn & 31u) << 5);
}

uint32_t lit_a64_ret(int rn) {
    return 0xD65F0000u | (((uint32_t)rn & 31u) << 5);
}

uint32_t lit_a64_cas(int size, int rs, int rt, int rn) {
    if (size < 0 || size > 3)
        return 0;
    return 0x08A07C00u | ((uint32_t)size << 30)
         | (((uint32_t)rs & 31u) << 16)
         | (((uint32_t)rn & 31u) << 5) | ((uint32_t)rt & 31u);
}

uint32_t lit_a64_ldxr(int size, int rt, int rn) {
    if (size < 0 || size > 3)
        return 0;
    return 0x085F7C00u | ((uint32_t)size << 30)
         | (((uint32_t)rn & 31u) << 5) | ((uint32_t)rt & 31u);
}

uint32_t lit_a64_ldaxr(int size, int rt, int rn) {
    return lit_a64_ldxr(size, rt, rn) | 0x00008000u;
}

uint32_t lit_a64_stxr(int size, int rs, int rt, int rn) {
    if (size < 0 || size > 3)
        return 0;
    return 0x08007C00u | ((uint32_t)size << 30)
         | (((uint32_t)rs & 31u) << 16)
         | (((uint32_t)rn & 31u) << 5) | ((uint32_t)rt & 31u);
}

uint32_t lit_a64_stlxr(int size, int rs, int rt, int rn) {
    return lit_a64_stxr(size, rs, rt, rn) | 0x00008000u;
}

uint32_t lit_a64_msr_daifset(uint8_t imm) {
    return 0xD50340DFu | ((uint32_t)imm << 8);
}

uint32_t lit_a64_msr_daifclr(uint8_t imm) {
    return 0xD50340FFu | ((uint32_t)imm << 8);
}

uint32_t lit_a64_msr_spsel(int el1) {
    return 0xD50040BFu | ((uint32_t)(el1 ? 1 : 0) << 8);
}

uint32_t lit_a64_nop(void) {
    return 0xD503201Fu;
}

uint32_t lit_a64_wfi(void) {
    return 0xD503207Fu;
}

uint32_t lit_a64_wfe(void) {
    return 0xD503205Fu;
}

uint32_t lit_a64_sev(void) {
    return 0xD503209Fu;
}

uint32_t lit_a64_hlt(uint16_t imm16) {
    return 0xD4400000u | ((uint32_t)imm16 << 5);
}

uint32_t lit_a64_mrs_coreid(int rd) {
    return 0xD53800A0u | ((uint32_t)rd & 31u);   /* MRS Xd, MPIDR_EL1 */
}

/* ----- load/store encoders -------------------------------------------- */

static uint32_t enc_ldst_unsigned(
    int size, int opc, int rt, int rn, uint32_t imm12
) {
    if (size < 0 || size > 3 || opc < 0 || opc > 3)
        return 0;
    return 0x39000000u | ((uint32_t)size << 30)
         | ((uint32_t)opc << 22) | ((imm12 & 0xFFFu) << 10)
         | (((uint32_t)rn & 31u) << 5) | ((uint32_t)rt & 31u);
}

uint32_t lit_a64_ldr_imm(int size, int rt, int rn, uint32_t imm12) {
    return enc_ldst_unsigned(size, 1, rt, rn, imm12);
}

uint32_t lit_a64_str_imm(int size, int rt, int rn, uint32_t imm12) {
    return enc_ldst_unsigned(size, 0, rt, rn, imm12);
}

uint32_t lit_a64_ldr_signed_imm(int size, int rt, int rn, uint32_t imm12) {
    if (size < 0 || size > 2)
        return 0;
    return enc_ldst_unsigned(size, 2, rt, rn, imm12);
}

/* Load/store with a register offset.  The option field is LSL, so Xm is
 * used as a 64-bit index; scaled=1 shifts it left by the access size,
 * which is the usual form for indexing an array of elements. */
static uint32_t enc_ldst_reg(
    int size, int opc, int rt, int rn, int rm, int scaled
) {
    if (size < 0 || size > 3 || opc < 0 || opc > 3)
        return 0;
    return 0x38200800u | ((uint32_t)size << 30)
         | ((uint32_t)opc << 22) | (((uint32_t)rm & 31u) << 16)
         | (3u << 13) | (scaled ? (1u << 12) : 0u)
         | (((uint32_t)rn & 31u) << 5) | ((uint32_t)rt & 31u);
}

uint32_t lit_a64_ldr_reg(
    int size, int rt, int rn, int rm, int scaled
) {
    return enc_ldst_reg(size, 1, rt, rn, rm, scaled);
}

uint32_t lit_a64_str_reg(
    int size, int rt, int rn, int rm, int scaled
) {
    return enc_ldst_reg(size, 0, rt, rn, rm, scaled);
}

uint32_t lit_a64_ldr_reg_signed(
    int size, int rt, int rn, int rm, int scaled
) {
    if (size < 0 || size > 2)
        return 0;
    return enc_ldst_reg(size, 2, rt, rn, rm, scaled);
}

static uint32_t enc_ldst_unscaled(
    int size, int opc, int rt, int rn, int32_t off, uint32_t extra
) {
    if (size < 0 || size > 3 || opc < 0 || opc > 2)
        return 0;
    if (off < -256 || off > 255)
        return 0;
    return 0x38000000u | ((uint32_t)size << 30)
         | ((uint32_t)opc << 22) | (((uint32_t)off & 0x1FFu) << 12)
         | extra | (((uint32_t)rn & 31u) << 5) | ((uint32_t)rt & 31u);
}

uint32_t lit_a64_ldur(int size, int rt, int rn, int32_t off) {
    return enc_ldst_unscaled(size, 1, rt, rn, off, 0);
}

uint32_t lit_a64_stur(int size, int rt, int rn, int32_t off) {
    return enc_ldst_unscaled(size, 0, rt, rn, off, 0);
}

uint32_t lit_a64_ldur_signed(int size, int rt, int rn, int32_t off) {
    if (size < 0 || size > 2)
        return 0;
    return enc_ldst_unscaled(size, 2, rt, rn, off, 0);
}

uint32_t lit_a64_ldr_indexed(int size, int rt, int rn, int32_t off, int mode) {
    uint32_t extra;

    if (mode == LIT_LDST_OFFSET)
        extra = 0;
    else if (mode == LIT_LDST_PRE)
        extra = 0xC00u;
    else if (mode == LIT_LDST_POST)
        extra = 0x400u;
    else
        return 0;
    return enc_ldst_unscaled(size, 1, rt, rn, off, extra);
}

uint32_t lit_a64_str_indexed(int size, int rt, int rn, int32_t off, int mode) {
    uint32_t extra;

    if (mode == LIT_LDST_OFFSET)
        extra = 0;
    else if (mode == LIT_LDST_PRE)
        extra = 0xC00u;
    else if (mode == LIT_LDST_POST)
        extra = 0x400u;
    else
        return 0;
    return enc_ldst_unscaled(size, 0, rt, rn, off, extra);
}

static uint32_t enc_pair(
    int load, int sf, int rt, int rt2, int rn, int32_t off, int mode
) {
    int scale = sf ? 8 : 4;
    int32_t elems;
    uint32_t modebits;

    if ((off % scale) != 0)
        return 0;
    elems = off / scale;
    if (elems < -64 || elems > 63)
        return 0;
    if (mode == LIT_LDST_OFFSET)
        modebits = 0x01000000u;
    else if (mode == LIT_LDST_PRE)
        modebits = 0x01800000u;
    else if (mode == LIT_LDST_POST)
        modebits = 0x00800000u;
    else
        return 0;
    return 0x28000000u | ((uint32_t)sf << 31) | modebits
         | (load ? 0x00400000u : 0)
         | (((uint32_t)elems & 0x7Fu) << 15)
         | (((uint32_t)rt2 & 31u) << 10)
         | (((uint32_t)rn & 31u) << 5) | ((uint32_t)rt & 31u);
}

uint32_t lit_a64_ldp(int sf, int rt, int rt2, int rn, int32_t off, int mode) {
    return enc_pair(1, sf, rt, rt2, rn, off, mode);
}

uint32_t lit_a64_stp(int sf, int rt, int rt2, int rn, int32_t off, int mode) {
    return enc_pair(0, sf, rt, rt2, rn, off, mode);
}

uint32_t lit_a64_ldr_literal(int sf, int rt, int32_t off) {
    if ((off & 3) != 0 || off < -(1 << 20) || off > (1 << 20) - 4)
        return 0;
    return 0x18000000u | (sf ? 0x40000000u : 0)
         | ((((uint32_t)off >> 2) & 0x7FFFFu) << 5)
         | ((uint32_t)rt & 31u);
}

uint32_t lit_a64_ldrsw_literal(int rt, int32_t off) {
    if ((off & 3) != 0 || off < -(1 << 20) || off > (1 << 20) - 4)
        return 0;
    return 0x98000000u
         | ((((uint32_t)off >> 2) & 0x7FFFFu) << 5)
         | ((uint32_t)rt & 31u);
}

/* ----- PC-relative and compiler-support encoders ---------------------- */

static uint32_t enc_adr_bits(uint32_t base, int rd, uint32_t imm21) {
    return base | ((imm21 & 3u) << 29)
         | (((imm21 >> 2) & 0x7FFFFu) << 5) | ((uint32_t)rd & 31u);
}

uint32_t lit_a64_adr(int rd, int64_t off) {
    if (off < -(1 << 20) || off > (1 << 20) - 1)
        return 0;
    return enc_adr_bits(0x10000000u, rd, (uint32_t)off & 0x1FFFFFu);
}

uint32_t lit_a64_adrp(int rd, uint64_t pc, uint64_t target) {
    /* ADRP encodes a signed 21-bit page delta.  Work with unsigned page
     * differences so far-apart 64-bit addresses cannot overflow, and
     * reject only deltas the immediate genuinely cannot represent. */
    uint64_t pc_page = pc & ~0xFFFull;
    uint64_t target_page = target & ~0xFFFull;
    uint64_t d;
    int64_t pages;

    if (target_page >= pc_page) {
        d = target_page - pc_page;
        pages = (int64_t)(d >> 12);
    } else {
        d = pc_page - target_page;
        pages = -(int64_t)(d >> 12);
    }
    if (d > (1ull << 32))               /* page delta beyond 2^20 pages */
        return 0;
    if (pages < -(1 << 20) || pages > (1 << 20) - 1)
        return 0;
    return enc_adr_bits(0x90000000u, rd, (uint32_t)pages & 0x1FFFFFu);
}

static uint64_t ror_bits(uint64_t x, int r, int width) {
    uint64_t mask = (width >= 64) ? ~0ull : ((1ull << width) - 1ull);

    if (r == 0)
        return x & mask;
    return ((x >> r) | (x << (width - r))) & mask;
}

/* Decode an A64 bitmask immediate.  This is the official algorithm:
 * find the element size from N:~imms, rotate the run of ones by immr,
 * then replicate it across the 32- or 64-bit width. */
static int decode_bitmask(
    int sf, int n, int imms, int immr, uint64_t *out
) {
    uint32_t combined;
    int len = -1;
    int esize;
    int levels;
    int s;
    int r;
    uint64_t elem;
    uint64_t w = 0;

    if (!sf && n)
        return 0;
    combined = ((uint32_t)n << 6) | ((uint32_t)(~imms) & 0x3Fu);
    for (int i = 6; i >= 0; --i) {
        if ((combined & (1u << i)) != 0) {
            len = i;
            break;
        }
    }
    if (len < 1 || (!sf && len > 5))
        return 0;
    esize = 1 << len;
    levels = esize - 1;
    s = imms & levels;
    r = immr & levels;
    if (s == levels)
        return 0;
    elem = (s + 1 >= 64) ? ~0ull : ((1ull << (s + 1)) - 1ull);
    elem = ror_bits(elem, r, esize);
    for (int i = 0; i < 64; i += esize)
        w |= elem << i;
    if (!sf)
        w &= LIT_A64_MASK32;
    *out = w;
    return 1;
}

uint32_t lit_a64_logic_imm(int sf, int op, int rd, int rn, uint64_t imm) {
    int maxlen = sf ? 6 : 5;

    if (op < 0 || op > 3)
        return 0;
    if (!sf)
        imm &= LIT_A64_MASK32;
    /* Brute force the official encoding; this is a host-side helper, so
     * a few thousand iterations are fine. */
    for (int len = 1; len <= maxlen; ++len) {
        int esize = 1 << len;
        int levels = esize - 1;
        int n = (len == 6);
        int imms_hi = (int)((0x3Fu << (len + 1)) & 0x3Fu);

        for (int s = 0; s < levels; ++s) {
            for (int r = 0; r <= levels; ++r) {
                uint64_t w;

                if (!decode_bitmask(sf, n, s | imms_hi, r, &w))
                    continue;
                if (w != imm)
                    continue;
                return 0x12000000u | ((uint32_t)sf << 31)
                     | ((uint32_t)op << 29) | ((uint32_t)n << 22)
                     | ((uint32_t)r << 16) | ((uint32_t)(s | imms_hi) << 10)
                     | (((uint32_t)rn & 31u) << 5) | ((uint32_t)rd & 31u);
            }
        }
    }
    return 0;
}

static uint32_t enc_csel_family(
    int sf, int op, int o2, int rd, int rn, int rm, int cond
) {
    if (cond < 0 || cond > 15)
        return 0;
    return 0x1A800000u | ((uint32_t)sf << 31) | ((uint32_t)op << 30)
         | ((uint32_t)o2 << 10) | (((uint32_t)rm & 31u) << 16)
         | ((uint32_t)cond << 12) | (((uint32_t)rn & 31u) << 5)
         | ((uint32_t)rd & 31u);
}

uint32_t lit_a64_csel(int sf, int rd, int rn, int rm, int cond) {
    return enc_csel_family(sf, 0, 0, rd, rn, rm, cond);
}

uint32_t lit_a64_csinc(int sf, int rd, int rn, int rm, int cond) {
    return enc_csel_family(sf, 0, 1, rd, rn, rm, cond);
}

uint32_t lit_a64_csinv(int sf, int rd, int rn, int rm, int cond) {
    return enc_csel_family(sf, 1, 0, rd, rn, rm, cond);
}

uint32_t lit_a64_csneg(int sf, int rd, int rn, int rm, int cond) {
    return enc_csel_family(sf, 1, 1, rd, rn, rm, cond);
}

/* ----- system-register encoders --------------------------------------- */

static int sysreg_fields(
    int id, int *o0, int *op1, int *crn, int *crm, int *op2, int *writable
) {
    *o0 = 3;
    *op1 = 0;
    *crn = 0;
    *crm = 0;
    *op2 = 0;
    *writable = 1;
    switch (id) {
    case LIT_SR_MPIDR_EL1:   *op2 = 5;              *writable = 0; return 1;
    case LIT_SR_CURRENTEL:   *crn = 4; *crm = 2; *op2 = 2; *writable = 0;
                            return 1;
    case LIT_SR_DAIF:        *op1 = 3; *crn = 4; *crm = 2; *op2 = 1; return 1;
    case LIT_SR_VBAR_EL1:    *crn = 12;             return 1;
    case LIT_SR_ESR_EL1:     *crn = 5; *crm = 2;    return 1;
    case LIT_SR_ELR_EL1:     *crn = 4; *op2 = 1;    return 1;
    case LIT_SR_SPSR_EL1:    *crn = 4;              return 1;
    case LIT_SR_FAR_EL1:     *crn = 6;              return 1;
    case LIT_SR_CNTFRQ_EL0:  *op1 = 3; *crn = 14; *op2 = 0; *writable = 0;
                             return 1;
    case LIT_SR_CNTPCT_EL0:  *op1 = 3; *crn = 14; *op2 = 1; *writable = 0;
                             return 1;
    case LIT_SR_CNTVCT_EL0:  *op1 = 3; *crn = 14; *op2 = 2; *writable = 0;
                             return 1;
    case LIT_SR_CNTP_TVAL_EL0: *op1 = 3; *crn = 14; *crm = 2; *op2 = 0;
                             return 1;
    case LIT_SR_CNTP_CTL_EL0:  *op1 = 3; *crn = 14; *crm = 2; *op2 = 1;
                             return 1;
    case LIT_SR_CNTP_CVAL_EL0: *op1 = 3; *crn = 14; *crm = 2; *op2 = 2;
                             return 1;
    case LIT_SR_CNTV_TVAL_EL0: *op1 = 3; *crn = 14; *crm = 3; *op2 = 0;
                             return 1;
    case LIT_SR_CNTV_CTL_EL0:  *op1 = 3; *crn = 14; *crm = 3; *op2 = 1;
                             return 1;
    case LIT_SR_CNTV_CVAL_EL0: *op1 = 3; *crn = 14; *crm = 3; *op2 = 2;
                             return 1;
    case LIT_SR_CNTVOFF_EL2: *op1 = 4; *crn = 14; *crm = 0; *op2 = 3;
                             return 1;
    case LIT_SR_CNTKCTL_EL1: *op1 = 0; *crn = 14; *crm = 1; *op2 = 0;
                             return 1;
    case LIT_SR_SP_EL0:      *crn = 4; *crm = 1; *op2 = 0; return 1;
    case LIT_SR_SPSEL:       *crn = 4; *crm = 2; *op2 = 0; return 1;
    case LIT_SR_SCTLR_EL1:   *crn = 1; *op2 = 0; return 1;
    case LIT_SR_TCR_EL1:     *crn = 2; *crm = 0; *op2 = 2; return 1;
    case LIT_SR_TTBR0_EL1:   *crn = 2; *crm = 0; *op2 = 0; return 1;
    case LIT_SR_TTBR1_EL1:   *crn = 2; *crm = 0; *op2 = 1; return 1;
    case LIT_SR_MAIR_EL1:    *crn = 10; *crm = 2; *op2 = 0; return 1;
    case LIT_SR_CONTEXTIDR_EL1: *crn = 13; *crm = 0; *op2 = 1; return 1;
    case LIT_SR_CPACR_EL1:   *crn = 1; *op2 = 2; return 1;
    case LIT_SR_TPIDR_EL0:   *op1 = 3; *crn = 13; *crm = 0; *op2 = 2;
                             return 1;
    case LIT_SR_TPIDR_EL1:   *crn = 13; *crm = 0; *op2 = 4; return 1;
    case LIT_SR_MIDR_EL1:    *crn = 0; *crm = 0; *op2 = 0; *writable = 0;
                             return 1;
    case LIT_SR_CTR_EL0:     *op1 = 3; *crn = 0; *crm = 0; *op2 = 1;
                             *writable = 0; return 1;
    case LIT_SR_DCZID_EL0:   *op1 = 3; *crn = 0; *crm = 0; *op2 = 7;
                             *writable = 0; return 1;
    case LIT_SR_CLIDR_EL1:   *op1 = 1; *crn = 0; *crm = 0; *op2 = 1;
                             *writable = 0; return 1;
    case LIT_SR_CCSIDR_EL1:  *op1 = 1; *crn = 0; *crm = 0; *op2 = 0;
                             *writable = 0; return 1;
    case LIT_SR_CSSELR_EL1:  *op1 = 2; *crn = 0; *crm = 0; *op2 = 0;
                             return 1;
    case LIT_SR_ID_AA64MMFR0_EL1: *crn = 0; *crm = 7; *op2 = 0;
                             *writable = 0; return 1;
    case LIT_SR_ID_AA64PFR0_EL1: *crn = 0; *crm = 4; *op2 = 0;
                             *writable = 0; return 1;
    case LIT_SR_ID_AA64ISAR1_EL1: *crn = 0; *crm = 6; *op2 = 1;
                             *writable = 0; return 1;
    case LIT_SR_ICC_SRE_EL1: *crn = 12; *crm = 12; *op2 = 5; return 1;
    case LIT_SR_ICC_CTLR_EL1: *crn = 12; *crm = 12; *op2 = 4; return 1;
    case LIT_SR_ICC_PMR_EL1: *crn = 4; *crm = 6; *op2 = 0; return 1;
    case LIT_SR_ICC_BPR1_EL1: *crn = 12; *crm = 12; *op2 = 3; return 1;
    case LIT_SR_ICC_IGRPEN1_EL1: *crn = 12; *crm = 12; *op2 = 7; return 1;
    case LIT_SR_ICC_IAR1_EL1: *crn = 12; *crm = 12; *op2 = 0;
                             *writable = 0; return 1;
    case LIT_SR_ICC_EOIR1_EL1: *crn = 12; *crm = 12; *op2 = 1; return 1;
    case LIT_SR_ICC_DIR_EL1: *crn = 12; *crm = 11; *op2 = 1; return 1;
    case LIT_SR_ICC_RPR_EL1: *crn = 12; *crm = 11; *op2 = 3;
                             *writable = 0; return 1;
    case LIT_SR_ICC_HPPIR1_EL1: *crn = 12; *crm = 12; *op2 = 2;
                             *writable = 0; return 1;
    case LIT_SR_ICC_AP0R0_EL1: *crn = 12; *crm = 8; *op2 = 4; return 1;
    case LIT_SR_ICC_AP0R1_EL1: *crn = 12; *crm = 8; *op2 = 5; return 1;
    case LIT_SR_ICC_AP1R0_EL1: *crn = 12; *crm = 9; *op2 = 0; return 1;
    case LIT_SR_ICC_AP1R1_EL1: *crn = 12; *crm = 9; *op2 = 1; return 1;
    case LIT_SR_ICC_SGI1R_EL1: *crn = 12; *crm = 11; *op2 = 5; return 1;
    case LIT_SR_ICC_ASGI1R_EL1: *crn = 12; *crm = 11; *op2 = 6; return 1;
    case LIT_SR_ICC_SGI0R_EL1: *crn = 12; *crm = 11; *op2 = 7; return 1;
    default:                return 0;
    }
}

uint32_t lit_a64_mrs(int rt, int sysreg) {
    int o0, op1, crn, crm, op2, wr;
    uint64_t w;

    if (!sysreg_fields(sysreg, &o0, &op1, &crn, &crm, &op2, &wr))
        return 0;
    w = 0xD5200000u | ((uint32_t)o0 << 19) | ((uint32_t)op1 << 16)
      | ((uint32_t)crn << 12) | ((uint32_t)crm << 8)
      | ((uint32_t)op2 << 5) | ((uint32_t)rt & 31u);
    return (uint32_t)w;
}

uint32_t lit_a64_msr(int rt, int sysreg) {
    int o0, op1, crn, crm, op2, wr;
    uint64_t w;

    if (!sysreg_fields(sysreg, &o0, &op1, &crn, &crm, &op2, &wr)
        || !wr)
        return 0;
    w = 0xD5000000u | ((uint32_t)o0 << 19) | ((uint32_t)op1 << 16)
      | ((uint32_t)crn << 12) | ((uint32_t)crm << 8)
      | ((uint32_t)op2 << 5) | ((uint32_t)rt & 31u);
    return (uint32_t)w;
}

uint32_t lit_a64_svc(uint16_t imm16) {
    return 0xD4000001u | ((uint32_t)imm16 << 5);
}

uint32_t lit_a64_hvc(uint16_t imm16) {
    return 0xD4000002u | ((uint32_t)imm16 << 5);
}

uint32_t lit_a64_smc(uint16_t imm16) {
    return 0xD4000003u | ((uint32_t)imm16 << 5);
}

uint32_t lit_a64_eret(void) {
    return 0xD69F03E0u;
}
/* ----- machine helpers ------------------------------------------------ */

static uint64_t reg_read(const M *m, int lane, int reg) {
    if (lane < 0 || lane >= LIT_N || reg < 0 || reg >= LIT_REGS || reg == 31)
        return 0;
    return m->x[lane][reg];
}

static void reg_write(M *m, int lane, int reg, uint64_t value) {
    if (lane < 0 || lane >= LIT_N || reg < 0 || reg >= LIT_REGS || reg == 31)
        return;
    m->x[lane][reg] = value;
}

/* Add/subtract-immediate uses register 31 as SP, not XZR. */
static uint64_t sp_read(const M *m, int lane) {
    if (lane < 0 || lane >= LIT_N)
        return 0;
    if (m->el == 0 || m->spsel == 0)
        return m->sp_el0[lane];
    return m->sp[lane];
}

static void sp_write(M *m, int lane, uint64_t value) {
    if (lane < 0 || lane >= LIT_N)
        return;
    if (m->el == 0 || m->spsel == 0)
        m->sp_el0[lane] = value;
    else
        m->sp[lane] = value;
}

static int64_t sign_extend(uint64_t value, int bits) {
    uint64_t sign;
    uint64_t mask;

    if (bits <= 0 || bits > 64)
        return 0;
    sign = 1ull << (bits - 1);
    mask = (bits == 64) ? ~0ull : ((1ull << bits) - 1ull);
    value &= mask;
    if (value & sign)
        value |= ~mask;
    return (int64_t)value;
}

static uint64_t shift_value(uint64_t v, int kind, int amount, int sf) {
    int width = sf ? 64 : 32;
    uint64_t mask = sf ? ~0ull : LIT_A64_MASK32;

    v &= mask;
    amount &= width - 1;
    switch (kind) {
    case LIT_SHIFT_LSL:
        return (v << amount) & mask;
    case LIT_SHIFT_LSR:
        return v >> amount;
    case LIT_SHIFT_ASR:
        if (sf)
            return (uint64_t)((int64_t)v >> amount);
        return (uint64_t)((int32_t)v >> amount) & mask;
    case LIT_SHIFT_ROR:
        if (amount == 0)
            return v;
        return ((v >> amount) | (v << (width - amount))) & mask;
    default:
        return 0;
    }
}

static int cond_ok(uint8_t nzcv, int cond) {
    int n = (nzcv & 8u) != 0;
    int z = (nzcv & 4u) != 0;
    int c = (nzcv & 2u) != 0;
    int v = (nzcv & 1u) != 0;

    switch (cond) {
    case LIT_COND_EQ: return z;
    case LIT_COND_NE: return !z;
    case LIT_COND_CS: return c;
    case LIT_COND_CC: return !c;
    case LIT_COND_MI: return n;
    case LIT_COND_PL: return !n;
    case LIT_COND_VS: return v;
    case LIT_COND_VC: return !v;
    case LIT_COND_HI: return c && !z;
    case LIT_COND_LS: return !c || z;
    case LIT_COND_GE: return n == v;
    case LIT_COND_LT: return n != v;
    case LIT_COND_GT: return !z && n == v;
    case LIT_COND_LE: return z || n != v;
    case LIT_COND_AL: return 1;
    default:         return 0;
    }
}

/* Logical results set N and Z and clear C and V. */
static void flags_nz(M *m, int lane, uint64_t result, int sf) {
    uint8_t f = 0;

    if (result == 0)
        f |= 4u;
    if (result & (sf ? LIT_A64_SIGN64 : (1ull << 31)))
        f |= 8u;
    m->nzcv[lane] = f;
}

/* Add/subtract flags: C is the carry out for ADD and "no borrow" for
 * SUB; V is signed overflow.  Callers pass operands already masked to
 * the selected width. */
static void flags_addsub(
    M *m, int lane, uint64_t a, uint64_t b, uint64_t result, int sub, int sf
) {
    uint64_t sign = sf ? LIT_A64_SIGN64 : (1ull << 31);
    uint8_t f = 0;

    if (result == 0)
        f |= 4u;
    if (result & sign)
        f |= 8u;
    if (sub) {
        if (a >= b)
            f |= 2u;
        if (((a ^ b) & (a ^ result) & sign) != 0)
            f |= 1u;
    } else {
        if (result < a)
            f |= 2u;
        if (((a ^ result) & (b ^ result) & sign) != 0)
            f |= 1u;
    }
    m->nzcv[lane] = f;
}

/* ----- von Neumann memory, fetch, and exceptions ---------------------- */

static int valid_size(int size) {
    return size == 1 || size == 2 || size == 4 || size == 8;
}

static uint64_t load_le(const uint8_t *p, int size) {
    uint64_t v = 0;

    for (int i = 0; i < size; ++i)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void store_le(uint8_t *p, int size, uint64_t v) {
    for (int i = 0; i < size; ++i)
        p[i] = (uint8_t)(v >> (8 * i));
}

int m_mem_read(M *m, uint64_t addr, int size, uint64_t *out) {
    if (m == 0 || out == 0 || !valid_size(size))
        return 0;
    if (m->mem != 0 && addr < m->mem_size
        && (uint64_t)size <= m->mem_size - addr) {
        *out = load_le(m->mem + addr, size);
        return 1;
    }
    if (m->bus_read != 0)
        return m->bus_read(m->bus_ctx, addr, size, out);
    return 0;
}

int m_mem_write(M *m, uint64_t addr, int size, uint64_t value) {
    if (m == 0 || !valid_size(size))
        return 0;
    if (m->mem != 0 && addr < m->mem_size
        && (uint64_t)size <= m->mem_size - addr) {
        store_le(m->mem + addr, size, value);
        /* A write into the current 16 KiB instruction window makes it
         * stale.  The next fetch refills it, so self-modifying code
         * works with the usual one-cycle visibility.  Compare with
         * differences so a window near the top of the address space
         * cannot wrap the range check. */
        if (m->icache_valid) {
            uint64_t base = m->icache_base;
            int overlap = (addr >= base)
                ? (addr - base < LIT_ICACHE_BYTES)
                : (base - addr < (uint64_t)size);

            if (overlap)
                m->icache_valid = 0;
        }
        return 1;
    }
    if (m->bus_write != 0)
        return m->bus_write(m->bus_ctx, addr, size, value);
    return 0;
}

static int mmu_on(const M *m) {
    return (m->sctlr & 1u) != 0;
}

static int pc_ok(const M *m, uint64_t pc) {
    if ((pc & 3u) != 0)
        return 0;
    if (mmu_on(m))
        return 1;                       /* the MMU walk validates the VA */
    if (m->mem != 0)
        return pc < m->mem_size;
    return pc < (uint64_t)m->prog_len * 4u;
}

#define LIT_PA_MASK 0x000000FFFFFFFFFFull
#define LIT_TABLE_MASK 0x0000FFFFFFFFF000ull

/* Stage-1 EL1&0 translation, 4 KiB granule.  The model walks the page
 * tables on every access: there is no TLB, so a page-table edit is
 * visible immediately.  `write` and `fetch` select the permission
 * checks; `fsc` receives a Data/Instruction Abort fault status code on
 * failure.  Only the architecture's 4 KiB granule is accepted. */
static int mmu_translate(M *m, uint64_t va, int write, int fetch,
                         uint64_t *pa, uint32_t *fsc) {
    uint32_t t0sz;
    uint32_t t1sz;
    uint32_t tsz;
    uint32_t va_bits;
    int levels;
    int start;
    int use_ttbr1;
    uint64_t table;
    uint64_t final_desc = 0;

    *fsc = 0x05u;
    if (!mmu_on(m)) {
        *pa = va;
        return 1;
    }
    t0sz = (uint32_t)(m->tcr & 0x3Fu);
    t1sz = (uint32_t)((m->tcr >> 16) & 0x3Fu);
    use_ttbr1 = t1sz != 0 && va >= (1ull << (64u - t1sz));
    tsz = use_ttbr1 ? t1sz : t0sz;
    if (tsz == 0 || tsz > 52)
        return 0;
    va_bits = 64u - tsz;
    if (va_bits < 12u || va_bits > 48u)
        return 0;
    levels = (int)((va_bits - 12u + 8u) / 9u);
    if (levels < 1 || levels > 4)
        return 0;
    start = 4 - levels;
    table = (use_ttbr1 ? m->ttbr1 : m->ttbr0) & LIT_TABLE_MASK;

    for (int level = start; level <= 3; ++level) {
        uint32_t shift = (uint32_t)(12 + 9 * (3 - level));
        uint64_t index = (va >> shift) & 0x1FFu;
        uint64_t desc;
        uint64_t desc_addr = table + index * 8u;

        if (!m_mem_read(m, desc_addr, 8, &desc))
            return 0;
        if ((desc & 1u) == 0)
            return 0;
        if (level < 3) {
            if ((desc & 3u) == 3u) {
                table = desc & LIT_TABLE_MASK;
                continue;
            }
            if ((desc & 3u) == 1u && level >= 1) {
                uint64_t block_shift = (uint64_t)(12 + 9 * (3 - level));
                uint64_t block_mask = (1ull << block_shift) - 1ull;
                uint64_t out = (desc & ~block_mask) & LIT_PA_MASK;

                final_desc = desc;
                *pa = out | (va & block_mask);
                break;
            }
            return 0;
        }
        if ((desc & 3u) == 3u) {
            final_desc = desc;
            *pa = ((desc & LIT_PA_MASK) & ~0xFFFull) | (va & 0xFFFu);
            break;
        }
        return 0;
    }
    if (final_desc == 0)
        return 0;

    {
        int af = (int)((final_desc >> 10) & 1u);
        int ap = (int)((final_desc >> 6) & 3u);
        int uxn = (int)((final_desc >> 54) & 1u);
        int pxn = (int)((final_desc >> 53) & 1u);

        if (!af) {
            *fsc = 0x0Bu;
            return 0;
        }
        if (fetch) {
            if ((m->el == 0 && uxn) || (m->el == 1 && pxn)) {
                *fsc = 0x0Fu;
                return 0;
            }
        } else if (m->el == 0) {
            if ((ap & 1) == 0) {
                *fsc = 0x0Fu;
                return 0;
            }
            if (write && ap != 1) {
                *fsc = 0x0Fu;
                return 0;
            }
        } else if (write && (ap & 2) != 0) {
            *fsc = 0x0Fu;
            return 0;
        }
    }
    return 1;
}

static int data_read(M *m, uint64_t va, int n, uint64_t *out, LaneFault *f) {
    uint64_t pa;
    uint32_t fsc;

    if (!mmu_on(m))
        return m_mem_read(m, va, n, out);
    if (!mmu_translate(m, va, 0, 0, &pa, &fsc)) {
        f->fsc = fsc;
        return 0;
    }
    return m_mem_read(m, pa, n, out);
}

static int data_write(M *m, uint64_t va, int n, uint64_t value, LaneFault *f) {
    uint64_t pa;
    uint32_t fsc;

    if (!mmu_on(m))
        return m_mem_write(m, va, n, value);
    if (!mmu_translate(m, va, 1, 0, &pa, &fsc)) {
        f->fsc = fsc;
        return 0;
    }
    return m_mem_write(m, pa, n, value);
}

/* Fetch one word.  With RAM attached the PC is a 64-bit address and
 * prog[] is a 16 KiB window filled from RAM; without RAM prog[] is the
 * store and the PC is an offset into it.  One vCPU has one PC, so the
 * window is fetched once per group issue. */
static int fetch_word(M *m, uint64_t pc, uint32_t *insn, uint32_t *fsc) {
    *fsc = 0x05u;
    if (mmu_on(m)) {
        uint64_t pa;

        if ((pc & 3u) != 0 || !mmu_translate(m, pc, 0, 1, &pa, fsc))
            return 0;
        if (m->mem == 0 || pa >= m->mem_size)
            return 0;
        *insn = (uint32_t)load_le(m->mem + pa, 4);
        return 1;
    }
    if (m->mem != 0) {
        if ((pc & 3u) != 0 || pc >= m->mem_size)
            return 0;
        if (!m->icache_valid
            || pc < m->icache_base
            || pc >= m->icache_base + LIT_ICACHE_BYTES) {
            uint64_t base = pc & ~(uint64_t)(LIT_ICACHE_BYTES - 1u);
            uint64_t avail = m->mem_size - base;

            if (avail > LIT_ICACHE_BYTES)
                avail = LIT_ICACHE_BYTES;
            for (uint32_t i = 0; i < LIT_ICACHE_WORDS; ++i) {
                uint64_t off = (uint64_t)i * 4u;

                m->prog[i] = (off + 4u <= avail)
                    ? (uint32_t)load_le(m->mem + base + off, 4)
                    : 0u;
            }
            m->icache_base = base;
            m->icache_valid = 1;
        }
        *insn = m->prog[(size_t)((pc - m->icache_base) >> 2)];
        return 1;
    }
    if (pc >= (uint64_t)m->prog_len * 4u)
        return 0;
    *insn = m->prog[(size_t)(pc >> 2)];
    return 1;
}

static uint64_t pstate_from(const M *m, int lane) {
    uint64_t v = (m->el == 0) ? 0u : (m->spsel ? 5u : 4u);
    uint8_t nzcv = m->nzcv[lane];

    if (nzcv & 8u)
        v |= 1ull << 31;
    if (nzcv & 4u)
        v |= 1ull << 30;
    if (nzcv & 2u)
        v |= 1ull << 29;
    if (nzcv & 1u)
        v |= 1ull << 28;
    v |= (uint64_t)(m->daif[lane] & 0xFu) << 6;
    return v;
}

static void pstate_to(M *m, int lane, uint64_t spsr) {
    uint8_t f = 0;

    if (spsr & (1ull << 31))
        f |= 8u;
    if (spsr & (1ull << 30))
        f |= 4u;
    if (spsr & (1ull << 29))
        f |= 2u;
    if (spsr & (1ull << 28))
        f |= 1u;
    m->nzcv[lane] = f;
    m->daif[lane] = (uint8_t)((spsr >> 6) & 0xFu);
}

/* Take a synchronous exception to EL1 on the whole group.  The vector is
 * VBAR_EL1 + 0x200 for same-EL synchronous exceptions.  ELR/ESR/FAR are
 * scalar vCPU state; SPSR_EL1 is saved per lane and DAIF is masked in
 * every lane.  With no usable vector table the group halts, which is the
 * legacy machine's contract.  Returns 1 and sets *next when the
 * exception was taken, 0 when the group halted. */
static int raise_sync(
    M *m, uint32_t ec, uint32_t iss, int il,
    uint64_t elr, uint64_t far, uint64_t *next
) {
    uint64_t vec;

    if (m->vbar == 0 || (m->vbar & 0x7FFu) != 0) {
        m->halted = 1;
        return 0;
    }
    {
        uint64_t off = (m->el == 0) ? 0x400u : 0x200u;

        if (m->vbar > UINT64_MAX - off) {
            m->halted = 1;
            return 0;
        }
        vec = m->vbar + off;
    }
    if (!pc_ok(m, vec)) {
        m->halted = 1;
        return 0;
    }
    m->elr = elr;
    m->esr = ((uint64_t)(ec & 0x3Fu) << 26)
           | ((uint64_t)(il ? 1 : 0) << 25)
           | (iss & 0x1FFFFFFu);
    m->far = far;
    for (int lane = 0; lane < LIT_N; ++lane) {
        m->spsr[lane] = (uint32_t)pstate_from(m, lane);
        m->daif[lane] = 0xFu;
    }
    m->el = 1;
    m->spsel = 1;
    *next = vec;
    return 1;
}

/* Every lane must have the matching DAIF bit clear.  An async interrupt
 * is a group event: taking it for only part of the robot group would
 * break the shared-PC contract, so a mixed mask defers it. */
static int lanes_unmasked(const M *m, uint8_t bit) {
    for (int lane = 0; lane < LIT_N; ++lane) {
        if ((m->daif[lane] & bit) != 0)
            return 0;
    }
    return 1;
}

/* The vCPU IRQ line is the board/GIC input.  The architected timer
 * exposes its state through timer_irq; a board routes that level into
 * the GIC, and the GIC then drives this line.  Keeping the timer out of
 * the line directly lets GIC enable, priority, and mask semantics gate
 * it exactly like any other interrupt. */
static int irq_asserted(const M *m) {
    return (m->irq_state & M_IRQ_PENDING) != 0 || m->gicv3_irq != 0;
}

static int gicv3_best(const M *m) {
    uint64_t live;
    int best = -1;
    uint32_t best_pri = 0x100u;

    if (!m->gicv3_dist_on || (m->icc_sre & 1u) == 0
        || (m->icc_igrpen1 & 1u) == 0)
        return -1;
    live = m->gicv3_enabled & m->gicv3_pending & ~m->gicv3_active;
    if (m->gicv3_spi != 0) {
        const LitGicv3Spi *g = m->gicv3_spi;

        live |= g->enabled & g->pending & ~g->active;
    }
    for (int irq = 0; irq < 64; ++irq) {
        uint32_t pri;

        if ((live & (1ull << irq)) == 0)
            continue;
        pri = irq < 32 ? m->gicv3_priority[irq]
                       : (m->gicv3_spi != 0
                          ? m->gicv3_spi->priority[irq] : 0xFFu);
        if (pri >= m->icc_pmr)
            continue;
        if (pri < best_pri) {
            best_pri = pri;
            best = irq;
        }
    }
    return best;
}

void m_gicv3_refresh(M *m) {
    if (m != 0)
        m->gicv3_irq = gicv3_best(m) >= 0 ? 1u : 0u;
}

void m_gicv3_set_dist(M *m, int on) {
    if (m == 0)
        return;
    m->gicv3_dist_on = on ? 1u : 0u;
    m_gicv3_refresh(m);
}

void m_gicv3_set_line(M *m, int irq, int level) {
    if (m == 0 || irq < 0 || irq >= 64)
        return;
    if (level)
        m->gicv3_pending |= 1ull << irq;
    else
        m->gicv3_pending &= ~(1ull << irq);
    m_gicv3_refresh(m);
}

void m_gicv3_set_sgi_cb(M *m, void *ctx,
                        void (*fn)(void *ctx, uint32_t sgi,
                                   uint64_t targets, int all_other)) {
    if (m == 0)
        return;
    m->gicv3_sgi_ctx = ctx;
    m->gicv3_sgi = fn;
}

/* Take an asynchronous IRQ/FIQ at an instruction boundary.  ELR_EL1 is
 * the shared PC of the instruction that has not issued yet, so ERET
 * resumes there.  IRQ/FIQ do not write ESR_EL1 or FAR_EL1.  With no
 * usable vector table the group halts, matching raise_sync(). */
static int raise_async(M *m, int fiq) {
    uint64_t vec;

    if (m->vbar == 0 || (m->vbar & 0x7FFu) != 0) {
        m->halted = 1;
        return 0;
    }
    {
        uint64_t off = (m->el == 0) ? (fiq ? 0x500u : 0x480u)
                                    : (fiq ? 0x300u : 0x280u);

        if (m->vbar > UINT64_MAX - off) {
            m->halted = 1;
            return 0;
        }
        vec = m->vbar + off;
    }
    if (!pc_ok(m, vec)) {
        m->halted = 1;
        return 0;
    }
    m->elr = m->pc;
    for (int lane = 0; lane < LIT_N; ++lane) {
        m->spsr[lane] = (uint32_t)pstate_from(m, lane);
        m->daif[lane] = 0xFu;
    }
    m->el = 1;
    m->spsel = 1;
    m->irq_state &= (uint8_t)~(fiq ? M_FIQ_PENDING : M_IRQ_PENDING);
    m->irq_state &= (uint8_t)~(M_WFI_WAIT | M_WFE_WAIT);
    m->pc = vec;
    return 1;
}

/* A control instruction whose per-lane predicates or indirect targets
 * disagree is a control-divergence fault: EC 0x00 (Unknown reason),
 * ISS 0, and ELR = the branch word.  With VBAR_EL1 == 0 the group
 * halts without recording ESR/ELR/FAR. */
static void group_divergence(M *m, uint64_t pc, uint64_t *next) {
    uint64_t vec;

    if (raise_sync(m, 0x00u, 0, 0, pc, 0, &vec))
        *next = vec;
}

/* A store by any lane invalidates every lane's monitor for that
 * address, matching the architecture's requirement that another PE's
 * write makes a later STXR fail. */
static void excl_clear_addr(M *m, uint64_t addr) {
    for (int lane = 0; lane < LIT_N; ++lane) {
        if (m->excl_valid[lane] != 0 && m->excl_addr[lane] == addr)
            m->excl_valid[lane] = 0;
    }
}

/* Perform the memory half of a single-register load or store for one
 * lane once the effective address is known.  opc is the A64 opc field:
 * 0 store, 1 load, 2 signed load to X, 3 signed load to W.  size is the
 * log2 access width.  PRFM is a no-op.  A fault is reported to the group
 * driver, which stops the remaining lanes. */
static void ldst_scalar(
    M *m, int lane, int size, int opc, int rt, uint64_t addr, LaneFault *f
) {
    int nbytes = 1 << size;
    uint64_t value;
    int sign = 0;

    if (opc == 2 && size == 3)
        return;                                 /* PRFM */
    if (opc == 3 && size >= 2) {
        f->undef = 1;                           /* unallocated */
        return;
    }
    if (opc == 2)
        sign = 64;                              /* LDRS X */
    else if (opc == 3)
        sign = 32;                              /* LDRS W */
    if (opc == 0) {                             /* store */
        excl_clear_addr(m, addr);
        if (!data_write(m, addr, nbytes, reg_read(m, lane, rt), f)) {
            f->fault = 1;
            f->write = 1;
            f->far = addr;
        }
        return;
    }
    if (!data_read(m, addr, nbytes, &value, f)) {
        f->fault = 1;
        f->write = 0;
        f->far = addr;
        return;
    }
    if (sign == 64)
        value = (uint64_t)sign_extend(value, nbytes * 8);
    else if (sign == 32)
        value = (uint64_t)sign_extend(value, nbytes * 8) & LIT_A64_MASK32;
    reg_write(m, lane, rt, value);
}

static int sysreg_id(int o0, int op1, int crn, int crm, int op2) {
    if (o0 == 3 && op1 == 0 && crn == 0 && crm == 0 && op2 == 5)
        return LIT_SR_MPIDR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 4 && crm == 2 && op2 == 2)
        return LIT_SR_CURRENTEL;
    if (o0 == 3 && op1 == 3 && crn == 4 && crm == 2 && op2 == 1)
        return LIT_SR_DAIF;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 0 && op2 == 0)
        return LIT_SR_VBAR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 5 && crm == 2 && op2 == 0)
        return LIT_SR_ESR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 4 && crm == 0 && op2 == 1)
        return LIT_SR_ELR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 4 && crm == 0 && op2 == 0)
        return LIT_SR_SPSR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 6 && crm == 0 && op2 == 0)
        return LIT_SR_FAR_EL1;
    if (o0 == 3 && op1 == 3 && crn == 13 && crm == 0 && op2 == 3)
        return LIT_SR_TPIDRRO_EL0;
    if (o0 == 3 && op1 == 3 && crn == 14 && crm == 0 && op2 == 0)
        return LIT_SR_CNTFRQ_EL0;
    if (o0 == 3 && op1 == 3 && crn == 14 && crm == 0 && op2 == 1)
        return LIT_SR_CNTPCT_EL0;
    if (o0 == 3 && op1 == 3 && crn == 14 && crm == 0 && op2 == 2)
        return LIT_SR_CNTVCT_EL0;
    if (o0 == 3 && op1 == 3 && crn == 14 && crm == 2 && op2 == 0)
        return LIT_SR_CNTP_TVAL_EL0;
    if (o0 == 3 && op1 == 3 && crn == 14 && crm == 2 && op2 == 1)
        return LIT_SR_CNTP_CTL_EL0;
    if (o0 == 3 && op1 == 3 && crn == 14 && crm == 2 && op2 == 2)
        return LIT_SR_CNTP_CVAL_EL0;
    if (o0 == 3 && op1 == 3 && crn == 14 && crm == 3 && op2 == 0)
        return LIT_SR_CNTV_TVAL_EL0;
    if (o0 == 3 && op1 == 3 && crn == 14 && crm == 3 && op2 == 1)
        return LIT_SR_CNTV_CTL_EL0;
    if (o0 == 3 && op1 == 3 && crn == 14 && crm == 3 && op2 == 2)
        return LIT_SR_CNTV_CVAL_EL0;
    if (o0 == 3 && op1 == 4 && crn == 14 && crm == 0 && op2 == 3)
        return LIT_SR_CNTVOFF_EL2;
    if (o0 == 3 && op1 == 0 && crn == 14 && crm == 1 && op2 == 0)
        return LIT_SR_CNTKCTL_EL1;
    if (o0 == 3 && op1 == 0 && crn == 4 && crm == 1 && op2 == 0)
        return LIT_SR_SP_EL0;
    if (o0 == 3 && op1 == 0 && crn == 4 && crm == 2 && op2 == 0)
        return LIT_SR_SPSEL;
    if (o0 == 3 && op1 == 0 && crn == 1 && crm == 0 && op2 == 0)
        return LIT_SR_SCTLR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 2 && crm == 0 && op2 == 2)
        return LIT_SR_TCR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 2 && crm == 0 && op2 == 0)
        return LIT_SR_TTBR0_EL1;
    if (o0 == 3 && op1 == 0 && crn == 2 && crm == 0 && op2 == 1)
        return LIT_SR_TTBR1_EL1;
    if (o0 == 3 && op1 == 0 && crn == 10 && crm == 2 && op2 == 0)
        return LIT_SR_MAIR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 13 && crm == 0 && op2 == 1)
        return LIT_SR_CONTEXTIDR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 1 && crm == 0 && op2 == 2)
        return LIT_SR_CPACR_EL1;
    if (o0 == 3 && op1 == 3 && crn == 13 && crm == 0 && op2 == 2)
        return LIT_SR_TPIDR_EL0;
    if (o0 == 3 && op1 == 0 && crn == 13 && crm == 0 && op2 == 4)
        return LIT_SR_TPIDR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 0 && crm == 0 && op2 == 0)
        return LIT_SR_MIDR_EL1;
    if (o0 == 3 && op1 == 3 && crn == 0 && crm == 0 && op2 == 1)
        return LIT_SR_CTR_EL0;
    if (o0 == 3 && op1 == 3 && crn == 0 && crm == 0 && op2 == 7)
        return LIT_SR_DCZID_EL0;
    if (o0 == 3 && op1 == 1 && crn == 0 && crm == 0 && op2 == 1)
        return LIT_SR_CLIDR_EL1;
    if (o0 == 3 && op1 == 1 && crn == 0 && crm == 0 && op2 == 0)
        return LIT_SR_CCSIDR_EL1;
    if (o0 == 3 && op1 == 2 && crn == 0 && crm == 0 && op2 == 0)
        return LIT_SR_CSSELR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 0 && crm == 7 && op2 == 0)
        return LIT_SR_ID_AA64MMFR0_EL1;
    if (o0 == 3 && op1 == 0 && crn == 0 && crm == 4 && op2 == 0)
        return LIT_SR_ID_AA64PFR0_EL1;
    if (o0 == 3 && op1 == 0 && crn == 0 && crm == 6 && op2 == 1)
        return LIT_SR_ID_AA64ISAR1_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 12 && op2 == 5)
        return LIT_SR_ICC_SRE_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 12 && op2 == 4)
        return LIT_SR_ICC_CTLR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 4 && crm == 6 && op2 == 0)
        return LIT_SR_ICC_PMR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 12 && op2 == 3)
        return LIT_SR_ICC_BPR1_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 12 && op2 == 7)
        return LIT_SR_ICC_IGRPEN1_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 12 && op2 == 0)
        return LIT_SR_ICC_IAR1_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 12 && op2 == 1)
        return LIT_SR_ICC_EOIR1_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 11 && op2 == 1)
        return LIT_SR_ICC_DIR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 11 && op2 == 3)
        return LIT_SR_ICC_RPR_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 12 && op2 == 2)
        return LIT_SR_ICC_HPPIR1_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 8 && op2 == 4)
        return LIT_SR_ICC_AP0R0_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 8 && op2 == 5)
        return LIT_SR_ICC_AP0R1_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 9 && op2 == 0)
        return LIT_SR_ICC_AP1R0_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 9 && op2 == 1)
        return LIT_SR_ICC_AP1R1_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 11 && op2 == 5)
        return LIT_SR_ICC_SGI1R_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 11 && op2 == 6)
        return LIT_SR_ICC_ASGI1R_EL1;
    if (o0 == 3 && op1 == 0 && crn == 12 && crm == 11 && op2 == 7)
        return LIT_SR_ICC_SGI0R_EL1;
    return -1;
}

static int sysreg_writable(int id) {
    if (id == LIT_SR_MPIDR_EL1 || id == LIT_SR_CURRENTEL
        || id == LIT_SR_TPIDRRO_EL0 || id == LIT_SR_CNTFRQ_EL0
        || id == LIT_SR_CNTPCT_EL0 || id == LIT_SR_CNTVCT_EL0
        || id == LIT_SR_MIDR_EL1 || id == LIT_SR_CTR_EL0
        || id == LIT_SR_DCZID_EL0 || id == LIT_SR_CLIDR_EL1
        || id == LIT_SR_CCSIDR_EL1 || id == LIT_SR_ID_AA64MMFR0_EL1
        || id == LIT_SR_ID_AA64PFR0_EL1 || id == LIT_SR_ID_AA64ISAR1_EL1
        || id == LIT_SR_ICC_IAR1_EL1
        || id == LIT_SR_ICC_RPR_EL1 || id == LIT_SR_ICC_HPPIR1_EL1)
        return 0;
    return 1;
}

/* Recompute the read-only ISTATUS bits and the timer's contribution to
 * the vCPU IRQ line.  ENABLE and IMASK live in the low two bits of each
 * control word; ISTATUS is bit 2.  The condition is true when the
 * counter has reached CVAL, even while the timer is disabled, as the
 * architecture specifies. */
static void timer_refresh(M *m) {
    uint64_t vcount = m->timer_count - m->cntvoff;
    int p_hit = m->timer_count >= m->cntp_cval;
    int v_hit = vcount >= m->cntv_cval;
    int p_on = (m->cntp_ctl & 1u) != 0 && (m->cntp_ctl & 2u) == 0;
    int v_on = (m->cntv_ctl & 1u) != 0 && (m->cntv_ctl & 2u) == 0;

    m->cntp_ctl = (m->cntp_ctl & 3u) | (p_hit ? 4u : 0u);
    m->cntv_ctl = (m->cntv_ctl & 3u) | (v_hit ? 4u : 0u);
    m->timer_irq = (uint8_t)((p_on && p_hit) || (v_on && v_hit));
}

/* MPIDR_EL1 identifies the vCPU, not the lane: every lane of one M
 * reads the same value.  DAIF and SPSR_EL1 are per-lane PSTATE; the
 * exception registers are scalar vCPU state. */
static uint64_t sysreg_read(M *m, int lane, int id) {
    switch (id) {
    case LIT_SR_MPIDR_EL1:
        return 0x40000000ull | (uint64_t)m->id;
    case LIT_SR_CURRENTEL:
        return (uint64_t)m->el << 2;
    case LIT_SR_DAIF:
        return (uint64_t)(m->daif[lane] & 0xFu) << 6;
    case LIT_SR_VBAR_EL1:
        return m->vbar;
    case LIT_SR_ESR_EL1:
        return m->esr;
    case LIT_SR_ELR_EL1:
        return m->elr;
    case LIT_SR_SPSR_EL1:
        return m->spsr[lane];
    case LIT_SR_FAR_EL1:
        return m->far;
    case LIT_SR_TPIDRRO_EL0:
        return m->lane_id[lane];
    case LIT_SR_CNTFRQ_EL0:
        return LIT_CNTFRQ_HZ;
    case LIT_SR_CNTPCT_EL0:
        return m->timer_count;
    case LIT_SR_CNTVCT_EL0:
        return m->timer_count - m->cntvoff;
    case LIT_SR_CNTP_TVAL_EL0:
        return (uint64_t)(int64_t)(int32_t)
               (m->cntp_cval - m->timer_count);
    case LIT_SR_CNTP_CTL_EL0:
        return m->cntp_ctl & 7u;
    case LIT_SR_CNTP_CVAL_EL0:
        return m->cntp_cval;
    case LIT_SR_CNTV_TVAL_EL0:
        return (uint64_t)(int64_t)(int32_t)
               (m->cntv_cval - (m->timer_count - m->cntvoff));
    case LIT_SR_CNTV_CTL_EL0:
        return m->cntv_ctl & 7u;
    case LIT_SR_CNTV_CVAL_EL0:
        return m->cntv_cval;
    case LIT_SR_CNTVOFF_EL2:
        return m->cntvoff;
    case LIT_SR_CNTKCTL_EL1:
        return 0;
    case LIT_SR_SP_EL0:
        return m->sp_el0[lane];
    case LIT_SR_SPSEL:
        return m->spsel ? 1u : 0u;
    case LIT_SR_SCTLR_EL1:
        return m->sctlr;
    case LIT_SR_TCR_EL1:
        return m->tcr;
    case LIT_SR_TTBR0_EL1:
        return m->ttbr0;
    case LIT_SR_TTBR1_EL1:
        return m->ttbr1;
    case LIT_SR_MAIR_EL1:
        return m->mair;
    case LIT_SR_CONTEXTIDR_EL1:
        return m->contextidr;
    case LIT_SR_CPACR_EL1:
        return m->cpacr;
    case LIT_SR_TPIDR_EL0:
        return m->tpidr_el0;
    case LIT_SR_TPIDR_EL1:
        return m->tpidr_el1;
    case LIT_SR_MIDR_EL1:
        return 0x410FD034ull;            /* Cortex-A53-class identity */
    case LIT_SR_CTR_EL0:
        return 0x8444C004ull;            /* 64-byte I/D lines, no caches */
    case LIT_SR_DCZID_EL0:
        return 0x10ull;                  /* DC ZVA prohibited */
    case LIT_SR_CLIDR_EL1:
        return 0;                        /* no data caches */
    case LIT_SR_CCSIDR_EL1:
        return 0;
    case LIT_SR_CSSELR_EL1:
        return 0;
    case LIT_SR_ID_AA64MMFR0_EL1:
        return 0x22ull;                  /* 40-bit PA, 16-bit ASID */
    case LIT_SR_ID_AA64PFR0_EL1:
        return 0x00110011ull;              /* EL0/EL1, FP and AdvSIMD */
    case LIT_SR_ID_AA64ISAR1_EL1:
        return 0x0000100000000000ull;      /* BF16 field [47:44] = FEAT_BF16 */
    case LIT_SR_ICC_SRE_EL1:
        return m->icc_sre;
    case LIT_SR_ICC_CTLR_EL1:
        return m->icc_ctlr;
    case LIT_SR_ICC_PMR_EL1:
        return m->icc_pmr;
    case LIT_SR_ICC_BPR1_EL1:
        return m->icc_bpr1;
    case LIT_SR_ICC_IGRPEN1_EL1:
        return m->icc_igrpen1;
    case LIT_SR_ICC_IAR1_EL1: {
        int irq = gicv3_best(m);

        if (irq < 0)
            return 1023u;
        if (irq < 32) {
            m->gicv3_pending &= ~(1ull << irq);
            m->gicv3_active |= 1ull << irq;
        } else if (m->gicv3_spi != 0) {
            m->gicv3_spi->pending &= ~(1ull << irq);
            m->gicv3_spi->active |= 1ull << irq;
        }
        m_gicv3_refresh(m);
        return (uint64_t)irq;
    }
    case LIT_SR_ICC_RPR_EL1: {
        int irq = gicv3_best(m);

        if (irq < 0)
            return 0xFFu;
        return irq < 32 ? m->gicv3_priority[irq]
                        : (m->gicv3_spi != 0
                           ? m->gicv3_spi->priority[irq] : 0xFFu);
    }
    case LIT_SR_ICC_HPPIR1_EL1: {
        int irq = gicv3_best(m);

        return irq < 0 ? 1023u : (uint64_t)irq;
    }
    case LIT_SR_ICC_AP0R0_EL1:
    case LIT_SR_ICC_AP0R1_EL1:
    case LIT_SR_ICC_AP1R0_EL1:
    case LIT_SR_ICC_AP1R1_EL1:
        return 0;
    case LIT_SR_ICC_SGI1R_EL1:
    case LIT_SR_ICC_ASGI1R_EL1:
    case LIT_SR_ICC_SGI0R_EL1:
        return 0;
    default:
        return 0;
    }
}

/* The lanes execute in fixed order 0..127, so when several lanes write
 * one scalar sysreg the highest lane wins. */
static void sysreg_write(M *m, int lane, int id, uint64_t value) {
    switch (id) {
    case LIT_SR_DAIF:
        m->daif[lane] = (uint8_t)((value >> 6) & 0xFu);
        break;
    case LIT_SR_VBAR_EL1:
        m->vbar = value;
        break;
    case LIT_SR_ESR_EL1:
        m->esr = value;
        break;
    case LIT_SR_ELR_EL1:
        m->elr = value;
        break;
    case LIT_SR_SPSR_EL1:
        m->spsr[lane] = (uint32_t)value;
        break;
    case LIT_SR_FAR_EL1:
        m->far = value;
        break;
    case LIT_SR_CNTP_TVAL_EL0:
        m->cntp_cval = m->timer_count
                     + (uint64_t)(int64_t)(int32_t)value;
        timer_refresh(m);
        break;
    case LIT_SR_CNTP_CTL_EL0:
        m->cntp_ctl = (uint32_t)value & 3u;
        timer_refresh(m);
        break;
    case LIT_SR_CNTP_CVAL_EL0:
        m->cntp_cval = value;
        timer_refresh(m);
        break;
    case LIT_SR_CNTV_TVAL_EL0:
        m->cntv_cval = (m->timer_count - m->cntvoff)
                     + (uint64_t)(int64_t)(int32_t)value;
        timer_refresh(m);
        break;
    case LIT_SR_CNTV_CTL_EL0:
        m->cntv_ctl = (uint32_t)value & 3u;
        timer_refresh(m);
        break;
    case LIT_SR_CNTV_CVAL_EL0:
        m->cntv_cval = value;
        timer_refresh(m);
        break;
    case LIT_SR_CNTVOFF_EL2:
        m->cntvoff = value;
        timer_refresh(m);
        break;
    case LIT_SR_CNTKCTL_EL1:
        break;                          /* no EL0 counter access in this model */
    case LIT_SR_SP_EL0:
        m->sp_el0[lane] = value;
        break;
    case LIT_SR_SPSEL:
        m->spsel = (uint8_t)(value & 1u);
        break;
    case LIT_SR_SCTLR_EL1:
        m->sctlr = value;
        break;
    case LIT_SR_TCR_EL1:
        m->tcr = value;
        break;
    case LIT_SR_TTBR0_EL1:
        m->ttbr0 = value;
        break;
    case LIT_SR_TTBR1_EL1:
        m->ttbr1 = value;
        break;
    case LIT_SR_MAIR_EL1:
        m->mair = value;
        break;
    case LIT_SR_CONTEXTIDR_EL1:
        m->contextidr = value;
        break;
    case LIT_SR_CPACR_EL1:
        m->cpacr = value;
        break;
    case LIT_SR_TPIDR_EL0:
        m->tpidr_el0 = value;
        break;
    case LIT_SR_TPIDR_EL1:
        m->tpidr_el1 = value;
        break;
    case LIT_SR_CSSELR_EL1:
        break;                          /* no cache selection */
    case LIT_SR_ICC_SRE_EL1:
        m->icc_sre = (uint32_t)value & 7u;
        m_gicv3_refresh(m);
        break;
    case LIT_SR_ICC_CTLR_EL1:
        m->icc_ctlr = (uint32_t)value & 3u;
        break;
    case LIT_SR_ICC_PMR_EL1:
        m->icc_pmr = (uint32_t)value & 0xFFu;
        m_gicv3_refresh(m);
        break;
    case LIT_SR_ICC_BPR1_EL1:
        m->icc_bpr1 = (uint32_t)value & 7u;
        break;
    case LIT_SR_ICC_IGRPEN1_EL1:
        m->icc_igrpen1 = (uint32_t)value & 1u;
        m_gicv3_refresh(m);
        break;
    case LIT_SR_ICC_EOIR1_EL1:
    case LIT_SR_ICC_DIR_EL1: {
        uint32_t irq = (uint32_t)value & 0xFFFFFFu;

        if (irq < 32) {
            m->gicv3_active &= ~(1ull << irq);
        } else if (irq < 64 && m->gicv3_spi != 0) {
            m->gicv3_spi->active &= ~(1ull << irq);
        }
        m_gicv3_refresh(m);
        break;
    }
    case LIT_SR_ICC_AP0R0_EL1:
    case LIT_SR_ICC_AP0R1_EL1:
    case LIT_SR_ICC_AP1R0_EL1:
    case LIT_SR_ICC_AP1R1_EL1:
        break;
    case LIT_SR_ICC_SGI1R_EL1:
    case LIT_SR_ICC_ASGI1R_EL1:
    case LIT_SR_ICC_SGI0R_EL1:
        if (m->gicv3_sgi != 0) {
            uint32_t sgi = (uint32_t)((value >> 24) & 0xFu);
            uint64_t targets = value & 0xFFFFu;
            int all = (int)((value >> 40) & 1u);

            m->gicv3_sgi(m->gicv3_sgi_ctx, sgi, targets, all);
        }
        break;
    default:
        break;
    }
}

/* Execute one decoded word on one lane.  This covers the data-processing
 * and memory instructions, plus MRS/MSR (which touch per-lane PSTATE).
 * Control flow, HLT, ERET, SVC, and BRK are group decisions handled by
 * vcpu_issue_one() before the lane loop.  *next is the fall-through; a
 * lane never redirects the shared PC. */
static float bits_to_f(uint32_t bits) {
    float f;

    memcpy(&f, &bits, sizeof f);
    return f;
}

static uint32_t f_to_bits(float f) {
    uint32_t bits;

    memcpy(&bits, &f, sizeof bits);
    return bits;
}

static uint64_t vget_d(const M *m, int lane, int reg) {
    return m->v[lane][reg & 31][0];
}

static uint32_t vget_s(const M *m, int lane, int reg) {
    return (uint32_t)m->v[lane][reg & 31][0];
}

static void vset_d(M *m, int lane, int reg, uint64_t value) {
    m->v[lane][reg & 31][0] = value;
    m->v[lane][reg & 31][1] = 0;
}

static void vset_s(M *m, int lane, int reg, uint32_t value) {
    m->v[lane][reg & 31][0] = value;
    m->v[lane][reg & 31][1] = 0;
}

/* One 32-bit or 16-bit element of a 128-bit vector register.  These do
 * not clear the unrelated elements; multi-lane operations use them. */
static uint32_t vget_w(const M *m, int lane, int reg, int idx) {
    return (uint32_t)(m->v[lane][reg & 31][idx >> 1]
                      >> ((idx & 1) * 32));
}

static void vset_w(M *m, int lane, int reg, int idx, uint32_t value) {
    int word = idx >> 1;
    int shift = (idx & 1) * 32;
    uint64_t mask = 0xFFFFFFFFull << shift;

    m->v[lane][reg & 31][word] =
        (m->v[lane][reg & 31][word] & ~mask)
        | ((uint64_t)value << shift);
}

static uint16_t vget_h(const M *m, int lane, int reg, int idx) {
    return (uint16_t)(m->v[lane][reg & 31][idx >> 2]
                      >> ((idx & 3) * 16));
}

/* FP32 -> BF16 with round-to-nearest-even.  BF16 keeps the FP32
 * exponent width, so subnormals and overflow round in place; NaNs keep
 * a nonzero payload and infinities stay infinities. */
static uint16_t f32_to_bf16(uint32_t bits) {
    uint32_t frac = bits & 0x7FFFFFFFu;
    uint16_t top = (uint16_t)(bits >> 16);

    if (frac > 0x7F800000u)
        return (uint16_t)(top | 0x0040u);
    if (frac == 0x7F800000u)
        return top;
    return (uint16_t)((bits + 0x7FFFu + ((bits >> 16) & 1u)) >> 16);
}

/* BF16 -> FP32 is exact: the BF16 payload is the top half. */
static uint32_t bf16_to_f32(uint16_t half) {
    return (uint32_t)half << 16;
}

/* Dot product of the two BF16 elements in each 32-bit word. */
static float bf16_pair_dot(uint32_t e1, uint32_t e2) {
    float lo = bits_to_f(bf16_to_f32((uint16_t)e1))
             * bits_to_f(bf16_to_f32((uint16_t)e2));
    float hi = bits_to_f(e1 & 0xFFFF0000u)
             * bits_to_f(e2 & 0xFFFF0000u);

    return lo + hi;
}

static double bits_to_d(uint64_t bits) {
    double d;

    memcpy(&d, &bits, sizeof d);
    return d;
}

static uint64_t d_to_bits(double d) {
    uint64_t bits;

    memcpy(&bits, &d, sizeof bits);
    return bits;
}

static void exec_lane(
    M *m, int lane, uint32_t insn, uint64_t *next, LaneFault *f
) {
    uint64_t pc = m->pc;
    int sf = (int)(insn >> 31);
    uint32_t rd;
    uint32_t rn;
    uint32_t rm;
    uint64_t a;
    uint64_t b;
    uint64_t r;

    *next = pc + 4u;

    /* SIMD&FP load/store, unsigned immediate.  Q/D/S only; an
     * unaligned or unsupported form falls through to undefined. */
    if ((insn & 0x3F000000u) == 0x3D000000u) {
        int size = (int)(insn >> 30);
        int load = (insn & 0x00400000u) != 0;
        int rt = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        uint32_t imm12 = (insn >> 10) & 0xFFFu;
        int nbytes = size == 0 ? 16 : (size == 3 ? 8 : (size == 2 ? 4 : 0));
        uint64_t base = rn == 31 ? sp_read(m, lane) : reg_read(m, lane, rn);
        uint64_t addr = base + (uint64_t)imm12 * (uint64_t)nbytes;

        if (nbytes == 0)
            goto not_fp;
        if (size == 0) {
            uint64_t lo = 0, hi = 0;

            if (load) {
                if (!data_read(m, addr, 8, &lo, f)
                    || !data_read(m, addr + 8u, 8, &hi, f)) {
                    f->fault = 1;
                    f->write = 0;
                    f->far = addr;
                    return;
                }
                m->v[lane][rt][0] = lo;
                m->v[lane][rt][1] = hi;
            } else {
                if (!data_write(m, addr, 8, m->v[lane][rt][0], f)
                    || !data_write(m, addr + 8u, 8, m->v[lane][rt][1], f)) {
                    f->fault = 1;
                    f->write = 1;
                    f->far = addr;
                    return;
                }
            }
        } else {
            uint64_t value = 0;

            if (load) {
                if (!data_read(m, addr, nbytes, &value, f)) {
                    f->fault = 1;
                    f->write = 0;
                    f->far = addr;
                    return;
                }
                m->v[lane][rt][0] = value;
                m->v[lane][rt][1] = 0;
            } else {
                value = m->v[lane][rt][0];
                if (!data_write(m, addr, nbytes, value, f)) {
                    f->fault = 1;
                    f->write = 1;
                    f->far = addr;
                    return;
                }
            }
        }
        return;
    }

    /* Scalar FP arithmetic: FADD/FSUB/FMUL/FDIV in S and D forms. */
    if ((insn & 0xFFE0FC00u) == 0x1E202800u
        || (insn & 0xFFE0FC00u) == 0x1E602800u
        || (insn & 0xFFE0FC00u) == 0x1E200800u
        || (insn & 0xFFE0FC00u) == 0x1E600800u
        || (insn & 0xFFE0FC00u) == 0x1E201800u
        || (insn & 0xFFE0FC00u) == 0x1E601800u
        || (insn & 0xFFE0FC00u) == 0x1E203800u
        || (insn & 0xFFE0FC00u) == 0x1E603800u) {
        uint32_t op = insn & 0xFFE0FC00u;
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int rm = (int)((insn >> 16) & 31u);
        int is_d = (op & 0x00400000u) != 0;

        if (is_d) {
            double a = bits_to_d(vget_d(m, lane, rn));
            double b = bits_to_d(vget_d(m, lane, rm));
            double r;

            if (op == 0x1E602800u)
                r = a + b;
            else if (op == 0x1E600800u)
                r = a * b;
            else if (op == 0x1E601800u)
                r = a / b;
            else
                r = a - b;
            vset_d(m, lane, rd, d_to_bits(r));
        } else {
            float a = bits_to_f(vget_s(m, lane, rn));
            float b = bits_to_f(vget_s(m, lane, rm));
            float r;

            if (op == 0x1E202800u)
                r = a + b;
            else if (op == 0x1E200800u)
                r = a * b;
            else if (op == 0x1E201800u)
                r = a / b;
            else
                r = a - b;
            vset_s(m, lane, rd, f_to_bits(r));
        }
        return;
    }

    /* FMOV between a general register and a scalar FP register. */
    if ((insn & 0xFFFFFC00u) == 0x9E670000u) {       /* FMOV Dd, Xn */
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);

        vset_d(m, lane, rd, reg_read(m, lane, rn));
        return;
    }
    if ((insn & 0xFFFFFC00u) == 0x9E660000u) {       /* FMOV Xd, Dn */
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);

        reg_write(m, lane, rd, vget_d(m, lane, rn));
        return;
    }
    if ((insn & 0xFFFFFC00u) == 0x1E270000u) {       /* FMOV Sd, Wn */
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);

        vset_s(m, lane, rd, (uint32_t)reg_read(m, lane, rn));
        return;
    }
    if ((insn & 0xFFFFFC00u) == 0x1E260000u) {       /* FMOV Wd, Sn */
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);

        reg_write(m, lane, rd, vget_s(m, lane, rn));
        return;
    }

    /* BF16 compatibility: BFCVT narrows one FP32 to a BF16 half.  The
     * half merges into Hd, so the rest of the vector register stays. */
    if ((insn & 0xFFFFFC00u) == 0x1E634000u) {
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        uint16_t half = f32_to_bf16(vget_s(m, lane, rn));

        m->v[lane][rd][0] =
            (m->v[lane][rd][0] & ~0xFFFFull) | half;
        return;
    }

    /* BFCVTN/BFCVTN2 narrow four FP32 lanes to BF16 halves.  Q=0 writes
     * the low 64 bits and clears the high half; Q=1 (BFCVTN2) writes the
     * high 64 bits and preserves the low half. */
    if ((insn & 0xFFFFFC00u) == 0x0EA16800u
        || (insn & 0xFFFFFC00u) == 0x4EA16800u) {
        int q = (int)((insn >> 30) & 1u);
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        uint64_t out = 0;

        for (int i = 0; i < 4; ++i)
            out |= (uint64_t)f32_to_bf16(vget_w(m, lane, rn, i))
                   << (i * 16);
        if (q) {
            m->v[lane][rd][1] = out;
        } else {
            m->v[lane][rd][0] = out;
            m->v[lane][rd][1] = 0;
        }
        return;
    }

    /* BFDOT: each 32-bit accumulator lane adds the dot product of one
     * BF16 pair from Vn and one from Vm. */
    if ((insn & 0xFFFFFC00u) == 0x2E42FC00u
        || (insn & 0xFFFFFC00u) == 0x6E42FC00u) {
        int q = (int)((insn >> 30) & 1u);
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int rm = (int)((insn >> 16) & 31u);
        int lane_count = q ? 4 : 2;

        for (int i = 0; i < lane_count; ++i) {
            float sum = bits_to_f(vget_w(m, lane, rd, i))
                      + bf16_pair_dot(vget_w(m, lane, rn, i),
                                      vget_w(m, lane, rm, i));

            vset_w(m, lane, rd, i, f_to_bits(sum));
        }
        return;
    }

    /* BFMLALB/BFMLALT: four FP32 accumulators, each multiplied by the
     * even (B) or odd (T) BF16 half of its Vn/Vm pair. */
    if ((insn & 0xFFFFFC00u) == 0x2EC2FC00u
        || (insn & 0xFFFFFC00u) == 0x6EC2FC00u) {
        int alt = (int)((insn >> 30) & 1u);
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int rm = (int)((insn >> 16) & 31u);

        for (int i = 0; i < 4; ++i) {
            uint32_t a = bf16_to_f32(vget_h(m, lane, rn, 2 * i + alt));
            uint32_t b = bf16_to_f32(vget_h(m, lane, rm, 2 * i + alt));
            float sum = bits_to_f(vget_w(m, lane, rd, i))
                      + bits_to_f(a) * bits_to_f(b);

            vset_w(m, lane, rd, i, f_to_bits(sum));
        }
        return;
    }

    /* BFMMLA: 2x2 matrix product of BF16 pairs accumulated into the
     * four FP32 lanes of Vd. */
    if ((insn & 0xFFFFFC00u) == 0x6E42EC00u) {
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int rm = (int)((insn >> 16) & 31u);
        uint32_t n0 = vget_w(m, lane, rn, 0), n1 = vget_w(m, lane, rn, 1);
        uint32_t n2 = vget_w(m, lane, rn, 2), n3 = vget_w(m, lane, rn, 3);
        uint32_t m0 = vget_w(m, lane, rm, 0), m1 = vget_w(m, lane, rm, 1);
        uint32_t m2 = vget_w(m, lane, rm, 2), m3 = vget_w(m, lane, rm, 3);
        float s0 = bits_to_f(vget_w(m, lane, rd, 0))
                 + bf16_pair_dot(n0, m0) + bf16_pair_dot(n1, m1);
        float s1 = bits_to_f(vget_w(m, lane, rd, 1))
                 + bf16_pair_dot(n0, m2) + bf16_pair_dot(n1, m3);
        float s2 = bits_to_f(vget_w(m, lane, rd, 2))
                 + bf16_pair_dot(n2, m0) + bf16_pair_dot(n3, m1);
        float s3 = bits_to_f(vget_w(m, lane, rd, 3))
                 + bf16_pair_dot(n2, m2) + bf16_pair_dot(n3, m3);

        vset_w(m, lane, rd, 0, f_to_bits(s0));
        vset_w(m, lane, rd, 1, f_to_bits(s1));
        vset_w(m, lane, rd, 2, f_to_bits(s2));
        vset_w(m, lane, rd, 3, f_to_bits(s3));
        return;
    }

    /* BFDOT by element: broadcast one BF16 pair from Vm. */
    if ((insn & 0xBFC0F400u) == 0x0F40F000u) {
        int q = (int)((insn >> 30) & 1u);
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int rm = (int)((insn >> 16) & 31u);
        int idx = (int)((((insn >> 11) & 1u) << 1)
                        | ((insn >> 21) & 1u));
        int lane_count = q ? 4 : 2;
        uint32_t mword = vget_w(m, lane, rm, idx);

        for (int i = 0; i < lane_count; ++i) {
            float sum = bits_to_f(vget_w(m, lane, rd, i))
                      + bf16_pair_dot(vget_w(m, lane, rn, i), mword);

            vset_w(m, lane, rd, i, f_to_bits(sum));
        }
        return;
    }

    /* BFMLALB/BFMLALT by element: broadcast one BF16 half from Vm. */
    if ((insn & 0xBFC0F400u) == 0x0FC0F000u) {
        int alt = (int)((insn >> 30) & 1u);
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int rm = (int)((insn >> 16) & 15u);
        int idx = (int)((((insn >> 11) & 1u) << 2)
                        | ((insn >> 20) & 3u));
        float b = bits_to_f(bf16_to_f32(vget_h(m, lane, rm, idx)));

        for (int i = 0; i < 4; ++i) {
            float a = bits_to_f(
                bf16_to_f32(vget_h(m, lane, rn, 2 * i + alt)));
            float sum = bits_to_f(vget_w(m, lane, rd, i)) + a * b;

            vset_w(m, lane, rd, i, f_to_bits(sum));
        }
        return;
    }

    /* Vector integer ADD/SUB (2D/4S) and bitwise AND/ORR/EOR (16B). */
    if ((insn & 0xFFE0FC00u) == 0x4EE08400u
        || (insn & 0xFFE0FC00u) == 0x6EE08400u
        || (insn & 0xFFE0FC00u) == 0x4EA08400u
        || (insn & 0xFFE0FC00u) == 0x6EA08400u) {
        uint32_t op = insn & 0xFFE0FC00u;
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int rm = (int)((insn >> 16) & 31u);
        int lanes = (op & 0x00400000u) != 0 ? 2 : 4;
        int bits = lanes == 2 ? 64 : 32;

        for (int i = 0; i < lanes; ++i) {
            uint64_t mask = bits == 64 ? UINT64_MAX : 0xFFFFFFFFull;
            uint64_t a, b, r;
            int word = (i * bits) / 64;
            int shift = (i * bits) % 64;

            a = (m->v[lane][rn][word] >> shift) & mask;
            b = (m->v[lane][rm][word] >> shift) & mask;
            r = ((op & 0x20000000u) != 0) ? (a - b) : (a + b);
            m->v[lane][rd][word] =
                (m->v[lane][rd][word] & ~(mask << shift))
                | ((r & mask) << shift);
        }
        return;
    }
    if ((insn & 0xFFE0FC00u) == 0x4E201C00u
        || (insn & 0xFFE0FC00u) == 0x4EA01C00u
        || (insn & 0xFFE0FC00u) == 0x6E201C00u) {
        uint32_t op = insn & 0xFFE0FC00u;
        int rd = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int rm = (int)((insn >> 16) & 31u);

        for (int w = 0; w < 2; ++w) {
            uint64_t a = m->v[lane][rn][w];
            uint64_t b = m->v[lane][rm][w];
            uint64_t r = op == 0x4E201C00u ? (a & b)
                       : (op == 0x4EA01C00u ? (a | b) : (a ^ b));
            m->v[lane][rd][w] = r;
        }
        return;
    }

not_fp:
    if ((insn & 0xFFC00000u) == 0xD5000000u
        && ((insn >> 19) & 3u) != 3u) {
        /* SYS/SYSL: DC, IC, TLBI, AT and other system instructions.
         * The model has no caches, TLB, or address-translation probe,
         * so Linux mode treats them as no-ops.  Native guests keep the
         * official "unsupported word" contract. */
        if (m->linux_mode) {
            *next = pc + 4u;
            return;
        }
        f->undef = 1;
        return;
    }
    if ((insn & 0xFFC00000u) == 0xD5000000u) {  /* MRS / MSR */
        int is_read = (insn & 0x00200000u) != 0;
        int o0 = (int)((insn >> 19) & 3u);
        int op1 = (int)((insn >> 16) & 7u);
        int crn = (int)((insn >> 12) & 15u);
        int crm = (int)((insn >> 8) & 15u);
        int op2 = (int)((insn >> 5) & 7u);
        int id = sysreg_id(o0, op1, crn, crm, op2);

        if (id < 0) {
            /* Linux probes a large system-register space during early
             * boot.  In Linux mode an unmodelled register is RAZ/WI;
             * native LIT guests keep the strict undefined-instruction
             * contract.  This also gives SYS (DC/IC/TLBI/AT) its
             * architectural no-op behavior when Rt is XZR. */
            if (m->linux_mode) {
                if (is_read)
                    reg_write(m, lane, (int)(insn & 31u), 0);
                return;
            }
            f->undef = 1;
            return;
        }
        if (is_read) {
            uint64_t value;

            if (id == LIT_SR_ICC_IAR1_EL1 && m->icc_iar_valid) {
                value = m->icc_iar_cache;
            } else {
                value = sysreg_read(m, lane, id);
                if (id == LIT_SR_ICC_IAR1_EL1) {
                    m->icc_iar_cache = value;
                    m->icc_iar_valid = 1;
                }
            }
            reg_write(m, lane, (int)(insn & 31u), value);
        } else {
            if (!sysreg_writable(id)) {
                f->undef = 1;
                return;
            }
            sysreg_write(m, lane, id,
                         reg_read(m, lane, (int)(insn & 31u)));
        }
        return;
    }

    if ((insn & 0x3FA07C00u) == 0x08A07C00u) {
        /* CAS/CASA/CASL/CASAL: compare Rs with memory, conditionally
         * store Rt, and return the old memory value in Rs.  The lanes
         * execute in fixed order, so same-address CAS operations are
         * serialized lane 0..127. */
        int size = (int)(insn >> 30);
        int nbytes = 1 << size;
        int rs = (int)((insn >> 16) & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int rt = (int)(insn & 31u);
        uint64_t mask = (size == 3)
                      ? UINT64_MAX
                      : ((1ull << (8u << size)) - 1ull);
        uint64_t addr = (rn == 31) ? sp_read(m, lane)
                                   : reg_read(m, lane, rn);
        uint64_t expected = reg_read(m, lane, rs) & mask;
        uint64_t oldv;

        m->excl_valid[lane] = 0;
        if (!data_read(m, addr, nbytes, &oldv, f)) {
            f->fault = 1;
            f->write = 1;
            f->far = addr;
            return;
        }
        oldv &= mask;
        if (oldv == expected) {
            excl_clear_addr(m, addr);
            if (!data_write(m, addr, nbytes,
                             reg_read(m, lane, rt) & mask, f)) {
                f->fault = 1;
                f->write = 1;
                f->far = addr;
                return;
            }
        }
        reg_write(m, lane, rs, oldv);
        return;
    }
    if ((insn & 0x3FE07C00u) == 0x08407C00u) {
        /* LDXR/LDAXR: load and open this lane's exclusive monitor. */
        int size = (int)(insn >> 30);
        int nbytes = 1 << size;
        int rn = (int)((insn >> 5) & 31u);
        int rt = (int)(insn & 31u);
        uint64_t addr = (rn == 31) ? sp_read(m, lane)
                                   : reg_read(m, lane, rn);
        uint64_t value;

        if (!data_read(m, addr, nbytes, &value, f)) {
            f->fault = 1;
            f->write = 0;
            f->far = addr;
            return;
        }
        m->excl_addr[lane] = addr;
        m->excl_valid[lane] = 1;
        reg_write(m, lane, rt, value);
        return;
    }
    if ((insn & 0x3FE07C00u) == 0x08007C00u) {
        /* STXR/STLXR: store only if this lane's monitor still covers
         * the address.  Ws receives 0 on success and 1 on failure. */
        int size = (int)(insn >> 30);
        int nbytes = 1 << size;
        int rs = (int)((insn >> 16) & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int rt = (int)(insn & 31u);
        uint64_t addr = (rn == 31) ? sp_read(m, lane)
                                   : reg_read(m, lane, rn);
        int ok = m->excl_valid[lane] != 0
              && m->excl_addr[lane] == addr;

        m->excl_valid[lane] = 0;
        if (!ok) {
            reg_write(m, lane, rs, 1);
            return;
        }
        excl_clear_addr(m, addr);
        if (!data_write(m, addr, nbytes, reg_read(m, lane, rt), f)) {
            f->fault = 1;
            f->write = 1;
            f->far = addr;
            return;
        }
        reg_write(m, lane, rs, 0);
        return;
    }
    if ((insn & 0x3F200C00u) == 0x38200000u) {
        /* LSE atomic memory operations: LDADD/LDCLR/LDEOR/LDSET/
         * LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP.  The lanes execute in
         * fixed order, so same-address atomics are serialized lane
         * 0..127; the acquire/release bits do not change that order
         * in this single-threaded model. */
        int size = (int)(insn >> 30);
        int op = (int)((insn >> 12) & 0xFu);
        int rs = (int)((insn >> 16) & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int rt = (int)(insn & 31u);
        int nbytes = 1 << size;
        uint64_t mask = (size == 3)
                      ? UINT64_MAX
                      : ((1ull << (8u << size)) - 1ull);
        uint64_t addr = reg_read(m, lane, rn);
        uint64_t src = reg_read(m, lane, rs) & mask;
        uint64_t oldv;
        uint64_t newv;

        if (op > 8) {
            f->undef = 1;
            return;
        }
        if (!data_read(m, addr, nbytes, &oldv, f)) {
            f->fault = 1;
            f->write = 1;
            f->far = addr;
            return;
        }
        oldv &= mask;
        switch (op) {
        case 0: newv = oldv + src; break;               /* LDADD */
        case 1: newv = oldv & ~src; break;              /* LDCLR */
        case 2: newv = oldv ^ src; break;               /* LDEOR */
        case 3: newv = oldv | src; break;               /* LDSET */
        case 4: {                                       /* LDSMAX */
            int64_t a = sign_extend(oldv, nbytes * 8);
            int64_t b = sign_extend(src, nbytes * 8);
            newv = (uint64_t)(a > b ? a : b);
            break;
        }
        case 5: {                                       /* LDSMIN */
            int64_t a = sign_extend(oldv, nbytes * 8);
            int64_t b = sign_extend(src, nbytes * 8);
            newv = (uint64_t)(a < b ? a : b);
            break;
        }
        case 6: newv = oldv > src ? oldv : src; break;  /* LDUMAX */
        case 7: newv = oldv < src ? oldv : src; break;  /* LDUMIN */
        default: newv = src; break;                     /* SWP */
        }
        newv &= mask;
        if (!data_write(m, addr, nbytes, newv, f)) {
            f->fault = 1;
            f->write = 1;
            f->far = addr;
            return;
        }
        reg_write(m, lane, rt,
                  size == 3 ? oldv : (uint64_t)(uint32_t)oldv);
        return;
    }

    if ((insn & 0x3F000000u) == 0x3A000000u
        || (insn & 0x3F000000u) == 0x3B000000u) {
        /* Unallocated load/store register space. */
        f->undef = 1;
        return;
    }

    if ((insn & 0x3F000000u) == 0x39000000u
        || (insn & 0x3F000000u) == 0x38000000u) {  /* LDR/STR */
        int size = (int)(insn >> 30);
        int opc = (int)((insn >> 22) & 3u);
        int form = ((insn & 0x3F000000u) == 0x39000000u) ? 1 : 0;
        int rt = (int)(insn & 31u);
        int rn = (int)((insn >> 5) & 31u);
        uint64_t base;
        uint64_t addr;

        if (form == 0 && (insn & 0x00200000u) != 0) {
            /* The register-offset form sits in the same bits 29:24
             * space as the unscaled form.  Bit 21 is 1 and bits 11:10
             * are 10; atomics also set bit 21 but keep bits 11:10 00. */
            int rm = (int)((insn >> 16) & 31u);
            int option = (int)((insn >> 13) & 7u);
            int scaled = (insn & 0x00001000u) != 0;
            uint64_t off;

            if (((insn >> 10) & 3u) != 2u) {
                f->undef = 1;
                return;
            }
            if (opc == 2 && size == 3) {        /* PRFM (register) */
                if (option != 3 || scaled) {
                    f->undef = 1;
                    return;
                }
                return;
            }
            off = reg_read(m, lane, rm);
            switch (option) {
            case 2:                             /* UXTW */
                off &= LIT_A64_MASK32;
                break;
            case 3:                             /* LSL */
                break;
            case 6:                             /* SXTW */
                off = (uint64_t)sign_extend(off, 32);
                break;
            case 7:                             /* SXTX */
                break;
            default:
                f->undef = 1;
                return;
            }
            off <<= scaled ? size : 0;
            base = (rn == 31) ? sp_read(m, lane)
                              : reg_read(m, lane, rn);
            ldst_scalar(m, lane, size, opc, rt, base + off, f);
            return;
        }
        base = (rn == 31) ? sp_read(m, lane)
                          : reg_read(m, lane, rn);
        if (form == 1) {                        /* unsigned offset */
            addr = base + ((uint64_t)((insn >> 10) & 0xFFFu) << size);
        } else {
            int32_t off9 = (int32_t)sign_extend(
                (insn >> 12) & 0x1FFu, 9);
            uint32_t amode = (insn >> 10) & 3u;

            if (amode == 0) {                   /* unscaled */
                addr = base + (uint64_t)(int64_t)off9;
            } else if (amode == 1) {            /* post-index */
                addr = base;
                if (rn == 31)
                    sp_write(m, lane, base + (uint64_t)(int64_t)off9);
                else
                    reg_write(m, lane, rn,
                              base + (uint64_t)(int64_t)off9);
            } else if (amode == 3) {            /* pre-index */
                addr = base + (uint64_t)(int64_t)off9;
                if (rn == 31)
                    sp_write(m, lane, addr);
                else
                    reg_write(m, lane, rn, addr);
            } else {                            /* unprivileged */
                f->undef = 1;
                return;
            }
        }
        ldst_scalar(m, lane, size, opc, rt, addr, f);
        return;
    }

    if ((insn & 0x3E000000u) == 0x28000000u) {  /* LDP/STP */
        int opc_pair = (int)((insn >> 30) & 3u);
        int sf_pair = (opc_pair == 2);
        int sign_pair = (opc_pair == 1);
        int load = (insn & 0x00400000u) != 0;
        int rt = (int)(insn & 31u);
        int rt2 = (int)((insn >> 10) & 31u);
        int rn = (int)((insn >> 5) & 31u);
        int mode = (int)((((insn >> 24) & 1u) << 1)
                         | ((insn >> 23) & 1u));
        int32_t off = (int32_t)sign_extend((insn >> 15) & 0x7Fu, 7)
                    * (sf_pair ? 8 : 4);
        int elem = sf_pair ? 8 : 4;
        uint64_t base = (rn == 31) ? sp_read(m, lane)
                                   : reg_read(m, lane, rn);
        uint64_t addr;
        uint64_t wb;
        uint64_t v1;
        uint64_t v2;

        if (opc_pair == 3 || (opc_pair == 1 && !load)) {
            /* STGP/STZ2G share opc=01 with LDPSW, and opc=11 is
             * unallocated for the integer pair forms. */
            f->undef = 1;
            return;
        }
        if (mode == 3) {                        /* pre-index */
            addr = base + (uint64_t)(int64_t)off;
            wb = addr;
        } else if (mode == 1) {                 /* post-index */
            addr = base;
            wb = base + (uint64_t)(int64_t)off;
        } else {                                /* offset / non-temporal */
            addr = base + (uint64_t)(int64_t)off;
            wb = 0;
        }
        if (load) {
            if (!data_read(m, addr, elem, &v1, f)
                || !data_read(m, addr + (uint64_t)elem, elem, &v2, f)) {
                f->fault = 1;
                f->write = 0;
                f->far = addr;
                return;
            }
            if (sign_pair) {                    /* LDPSW */
                v1 = (uint64_t)sign_extend(v1, 32);
                v2 = (uint64_t)sign_extend(v2, 32);
            }
            reg_write(m, lane, rt, v1);
            reg_write(m, lane, rt2, v2);
        } else {
            if (!data_write(m, addr, elem, reg_read(m, lane, rt), f)
                || !data_write(m, addr + (uint64_t)elem, elem,
                                reg_read(m, lane, rt2), f)) {
                f->fault = 1;
                f->write = 1;
                f->far = addr;
                return;
            }
        }
        if (mode == 1 || mode == 3) {
            if (rn == 31)
                sp_write(m, lane, wb);
            else
                reg_write(m, lane, rn, wb);
        }
        return;
    }

    if ((insn & 0x3F000000u) == 0x18000000u) {  /* LDR literal */
        int opc = (int)(insn >> 30);
        int rt = (int)(insn & 31u);
        /* Shift the unsigned encoding: left-shifting a negative signed
         * value is undefined in C.  The two's-complement addition below
         * is still exactly the A64 PC-relative address. */
        uint64_t off = (uint64_t)sign_extend((insn >> 5) & 0x7FFFFu, 19) << 2;
        uint64_t addr = pc + off;
        uint64_t value;

        if (opc == 3)
            return;                             /* PRFM literal */
        if (!data_read(m, addr, (opc == 1) ? 8 : 4, &value, f)) {
            f->fault = 1;
            f->write = 0;
            f->far = addr;
            return;
        }
        if (opc == 2)
            value = (uint64_t)sign_extend(value, 32);
        reg_write(m, lane, rt, value);
        return;
    }

    if ((insn & 0x1F000000u) == 0x10000000u) {  /* ADR / ADRP */
        uint32_t immlo = (insn >> 29) & 3u;
        uint64_t immhi = (insn >> 5) & 0x7FFFFu;
        int64_t imm21 = sign_extend((immhi << 2) | immlo, 21);

        if ((insn & 0x80000000u) != 0)
            reg_write(m, lane, (int)(insn & 31u),
                      ((uint64_t)pc & ~0xFFFull)
                      + ((uint64_t)imm21 << 12));
        else
            reg_write(m, lane, (int)(insn & 31u),
                      (uint64_t)pc + (uint64_t)imm21);
        return;
    }

    if ((insn & 0x1F800000u) == 0x12000000u) {  /* logical immediate */
        int op = (int)((insn >> 29) & 3u);
        int n = (int)((insn >> 22) & 1u);
        int immr = (int)((insn >> 16) & 0x3Fu);
        int imms = (int)((insn >> 10) & 0x3Fu);
        uint64_t mask = 0;

        if (n != sf || !decode_bitmask(sf, n, imms, immr, &mask)) {
            f->undef = 1;
            return;
        }
        rn = (insn >> 5) & 31u;
        rd = insn & 31u;
        a = reg_read(m, lane, (int)rn);
        if (!sf)
            a &= LIT_A64_MASK32;
        if (op == LIT_LOGIC_AND || op == LIT_LOGIC_ANDS)
            r = a & mask;
        else if (op == LIT_LOGIC_ORR)
            r = a | mask;
        else
            r = a ^ mask;
        if (!sf)
            r &= LIT_A64_MASK32;
        if (op == LIT_LOGIC_ANDS)
            flags_nz(m, lane, r, sf);
        reg_write(m, lane, (int)rd, r);
        return;
    }

    if ((insn & 0x3FE00800u) == 0x1A800000u) {  /* CSEL family */
        int op = (int)((insn >> 30) & 1u);
        int o2 = (int)((insn >> 10) & 1u);
        int cond = (int)((insn >> 12) & 0xFu);

        rn = (insn >> 5) & 31u;
        rm = (insn >> 16) & 31u;
        rd = insn & 31u;
        if (cond_ok(m->nzcv[lane], cond)) {
            r = reg_read(m, lane, (int)rn);
        } else {
            r = reg_read(m, lane, (int)rm);
            if (op == 0) {
                if (o2)
                    r += 1;
            } else {
                if (o2)
                    r = (uint64_t)0 - r;
                else
                    r = ~r;
            }
        }
        if (!sf)
            r &= LIT_A64_MASK32;
        reg_write(m, lane, (int)rd, r);
        return;
    }

    if ((insn & 0x1F800000u) == 0x12800000u) {  /* MOVN/MOVZ/MOVK */
        uint32_t opc = (insn >> 29) & 3u;
        uint32_t hw = (insn >> 21) & 3u;
        uint32_t imm16 = (insn >> 5) & 0xFFFFu;

        rd = insn & 31u;
        if (!sf && hw > 1u) {
            f->undef = 1;
            return;
        }
        if (opc == 0u) {
            r = ~((uint64_t)imm16 << (hw * 16u));
            if (!sf)
                r &= LIT_A64_MASK32;
        } else if (opc == 2u) {
            r = (uint64_t)imm16 << (hw * 16u);
            if (!sf)
                r &= LIT_A64_MASK32;
        } else if (opc == 3u) {
            uint64_t old = reg_read(m, lane, (int)rd);
            uint64_t mask = 0xFFFFull << (hw * 16u);

            r = (old & ~mask) | ((uint64_t)imm16 << (hw * 16u));
            if (!sf)
                r &= LIT_A64_MASK32;
        } else {
            f->undef = 1;
            return;
        }
        reg_write(m, lane, (int)rd, r);
        return;
    }
    if ((insn & 0x1F000000u) == 0x11000000u) {  /* ADD/SUB immediate */
        int sub = (insn >> 30) & 1;
        int setflags = (insn >> 29) & 1;
        uint32_t sh = (insn >> 22) & 1u;
        uint32_t imm12 = (insn >> 10) & 0xFFFu;
        uint64_t imm = (uint64_t)imm12 << (sh ? 12 : 0);

        rn = (insn >> 5) & 31u;
        rd = insn & 31u;
        a = (rn == 31u) ? sp_read(m, lane)
                        : reg_read(m, lane, (int)rn);
        b = imm;
        if (!sf) {
            a &= LIT_A64_MASK32;
            b &= LIT_A64_MASK32;
        }
        r = sub ? (a - b) : (a + b);
        if (!sf)
            r &= LIT_A64_MASK32;
        if (setflags)
            flags_addsub(m, lane, a, b, r, sub, sf);
        if (rd == 31u) {
            if (!setflags)              /* S=1 names XZR, S=0 names SP */
                sp_write(m, lane, r);
        } else {
            reg_write(m, lane, (int)rd, r);
        }
        return;
    }
    if ((insn & 0x1F200000u) == 0x0B000000u) {  /* ADD/SUB register */
        int sub = (insn >> 30) & 1;
        int setflags = (insn >> 29) & 1;
        int shift = (int)((insn >> 22) & 3u);
        int amount = (int)((insn >> 10) & 0x3Fu);

        /* Add/subtract shifted register allows only LSL, LSR and ASR;
         * shift=3 (ROR) is a reserved encoding.  The 32-bit form also
         * requires bit 5 of the amount field to be zero. */
        if (shift == LIT_SHIFT_ROR || (!sf && amount > 31)) {
            f->undef = 1;
            return;
        }
        rn = (insn >> 5) & 31u;
        rm = (insn >> 16) & 31u;
        rd = insn & 31u;
        a = reg_read(m, lane, (int)rn);
        b = shift_value(reg_read(m, lane, (int)rm), shift, amount, sf);
        if (!sf) {
            a &= LIT_A64_MASK32;
            b &= LIT_A64_MASK32;
        }
        r = sub ? (a - b) : (a + b);
        if (!sf)
            r &= LIT_A64_MASK32;
        if (setflags)
            flags_addsub(m, lane, a, b, r, sub, sf);
        reg_write(m, lane, (int)rd, r);
        return;
    }
    if ((insn & 0x1F000000u) == 0x0A000000u) {  /* logical register */
        int opc = (int)((insn >> 29) & 3u);
        int invert = (insn >> 21) & 1;
        int shift = (int)((insn >> 22) & 3u);
        int amount = (int)((insn >> 10) & 0x3Fu);

        /* Logical shifted register allows all four shifts, but the
         * 32-bit form still requires bit 5 of the amount to be zero. */
        if (!sf && amount > 31) {
            f->undef = 1;
            return;
        }
        rn = (insn >> 5) & 31u;
        rm = (insn >> 16) & 31u;
        rd = insn & 31u;
        a = reg_read(m, lane, (int)rn);
        b = shift_value(reg_read(m, lane, (int)rm), shift, amount, sf);
        if (invert)
            b = ~b;
        if (!sf) {
            a &= LIT_A64_MASK32;
            b &= LIT_A64_MASK32;
        }
        if (opc == LIT_LOGIC_AND || opc == LIT_LOGIC_ANDS)
            r = a & b;
        else if (opc == LIT_LOGIC_ORR)
            r = a | b;
        else
            r = a ^ b;
        if (!sf)
            r &= LIT_A64_MASK32;
        if (opc == LIT_LOGIC_ANDS)
            flags_nz(m, lane, r, sf);
        reg_write(m, lane, (int)rd, r);
        return;
    }
    if ((insn & 0x1F000000u) == 0x1B000000u) {  /* MADD / MSUB */
        int sub = (insn >> 15) & 1;
        uint32_t ra = (insn >> 10) & 31u;

        rn = (insn >> 5) & 31u;
        rm = (insn >> 16) & 31u;
        rd = insn & 31u;
        a = reg_read(m, lane, (int)rn);
        b = reg_read(m, lane, (int)rm);
        if (!sf) {
            a &= LIT_A64_MASK32;
            b &= LIT_A64_MASK32;
        }
        r = a * b;
        if (sub)
            r = reg_read(m, lane, (int)ra) - r;
        else
            r += reg_read(m, lane, (int)ra);
        if (!sf)
            r &= LIT_A64_MASK32;
        reg_write(m, lane, (int)rd, r);
        return;
    }
    if ((insn & 0x1F800000u) == 0x13000000u) {  /* bitfield */
        uint32_t opc = (insn >> 29) & 3u;
        uint32_t nbit = (insn >> 22) & 1u;
        uint32_t immr = (insn >> 16) & 0x3Fu;
        uint32_t imms = (insn >> 10) & 0x3Fu;
        int width = sf ? 64 : 32;
        uint32_t bot;
        uint32_t top;
        uint32_t bits;
        uint64_t mask;
        uint64_t width_mask = sf ? ~0ull : LIT_A64_MASK32;

        if (opc == 1u || opc == 3u || nbit != (uint32_t)sf) {
            f->undef = 1;
            return;
        }
        if ((int)immr >= width || (int)imms >= width) {
            f->undef = 1;
            return;
        }
        rn = (insn >> 5) & 31u;
        rd = insn & 31u;
        a = reg_read(m, lane, (int)rn) & width_mask;
        bot = immr;
        top = imms;
        if (top < bot) {
            /* Low top+1 source bits move to bit width-bot. */
            bits = top + 1u;
            mask = (bits >= 64u) ? ~0ull : ((1ull << bits) - 1ull);
            r = ((a & mask) << (width - (int)bot)) & width_mask;
        } else {
            /* Source bits top:bot land at the low end. */
            bits = top - bot + 1u;
            mask = (bits >= 64u) ? ~0ull : ((1ull << bits) - 1ull);
            r = (a >> bot) & mask;
        }
        if (opc == 0u && bits < (uint32_t)width) {   /* SBFM */
            int signpos = (top < bot)
                        ? (width - (int)bot + (int)bits - 1)
                        : ((int)bits - 1);
            uint64_t sign = 1ull << signpos;
            uint64_t fill = 0;

            /* The sign is the top bit of the placed source field, not
             * the field mask.  Using the mask would sign-extend every
             * SBFM, even when the source's top field bit is zero. */
            if ((r & sign) != 0 && signpos + 1 < width)
                fill = (~0ull << (signpos + 1)) & width_mask;
            r |= fill;
        }
        r &= width_mask;
        /* UBFM/SBFM do not touch NZCV. */
        reg_write(m, lane, (int)rd, r);
        return;
    }
    if ((insn & 0x1FE0FC00u) == 0x1AC00800u
        || (insn & 0x1FE0FC00u) == 0x1AC00C00u) {  /* UDIV/SDIV */
        int is_signed = (insn & 0x400u) != 0;

        rn = (insn >> 5) & 31u;
        rm = (insn >> 16) & 31u;
        rd = insn & 31u;
        a = reg_read(m, lane, (int)rn);
        b = reg_read(m, lane, (int)rm);
        if (!sf) {
            a &= LIT_A64_MASK32;
            b &= LIT_A64_MASK32;
        }
        r = 0;
        if (b != 0) {
            if (is_signed) {
                if (sf) {
                    int64_t sa = (int64_t)a;
                    int64_t sb = (int64_t)b;

                    r = (sa == INT64_MIN && sb == -1)
                      ? (uint64_t)INT64_MIN
                      : (uint64_t)(sa / sb);
                } else {
                    int32_t sa = (int32_t)a;
                    int32_t sb = (int32_t)b;

                    r = (sa == INT32_MIN && sb == -1)
                      ? (uint64_t)(uint32_t)INT32_MIN
                      : (uint64_t)(uint32_t)(sa / sb);
                }
            } else {
                r = a / b;
            }
        }
        if (!sf)
            r &= LIT_A64_MASK32;
        reg_write(m, lane, (int)rd, r);
        return;
    }
    if ((insn & 0x1FE0FC00u) == 0x1AC02000u
        || (insn & 0x1FE0FC00u) == 0x1AC02400u
        || (insn & 0x1FE0FC00u) == 0x1AC02800u) {  /* LSLV/LSRV/ASRV */
        int kind = (int)((insn >> 10) & 3u);
        int amount;

        rn = (insn >> 5) & 31u;
        rm = (insn >> 16) & 31u;
        rd = insn & 31u;
        a = reg_read(m, lane, (int)rn);
        b = reg_read(m, lane, (int)rm);
        amount = (int)(b & (uint64_t)(sf ? 63 : 31));
        r = shift_value(a, kind, amount, sf);
        reg_write(m, lane, (int)rd, r);
        return;
    }

    /* Any other word is outside this subset: UNDEFINED.  With a vector
     * table installed this enters the handler; otherwise the group
     * halts. */
    f->undef = 1;
}

/* Issue one instruction to the whole robot group.  The shared PC is
 * validated and fetched exactly once.  Control flow is a group decision:
 * B.cond, CBZ, and CBNZ are taken only when every lane's predicate is
 * true and not taken only when every predicate is false; BR/BLR/RET
 * require one target from all lanes.  Anything mixed is a divergence
 * fault.  Data-processing and memory instructions run lane 0..127 in
 * fixed order; a lane fault stops the later lanes and raises one group
 * exception. */
static void vcpu_issue_one(M *m) {
    uint64_t pc = m->pc;
    uint64_t next = pc + 4u;
    uint64_t vec = 0;
    uint32_t insn;
    LaneFault f;

    if (m->halted)
        return;

    /* Async interrupts are taken before the next guest instruction.  A
     * WFI wait consumes cycles without advancing the shared PC; a
     * pending interrupt ends the wait, and is taken if unmasked. */
    if ((m->irq_state & M_FIQ_PENDING) != 0 && lanes_unmasked(m, 1u)) {
        (void)raise_async(m, 1);
        return;
    }
    if (irq_asserted(m) && lanes_unmasked(m, 2u)) {
        (void)raise_async(m, 0);
        return;
    }
    if ((m->irq_state & M_WFE_WAIT) != 0) {
        if ((m->irq_state & M_EVENT) != 0) {
            m->irq_state &= (uint8_t)~(M_EVENT | M_WFE_WAIT);
        } else if ((m->irq_state & M_FIQ_PENDING) == 0
                   && !irq_asserted(m)) {
            return;                         /* keep waiting at the same PC */
        } else {
            m->irq_state &= (uint8_t)~M_WFE_WAIT;
        }
    }
    if ((m->irq_state & M_WFI_WAIT) != 0) {
        if ((m->irq_state & M_FIQ_PENDING) == 0 && !irq_asserted(m))
            return;                         /* keep waiting at the same PC */
        m->irq_state &= (uint8_t)~M_WFI_WAIT;
    }

    if ((pc & 3u) != 0) {
        uint32_t ec = (m->el == 0) ? 0x20u : 0x21u;

        if (raise_sync(m, ec, 0x21u, 1, pc, pc, &vec))
            m->pc = vec;
        return;
    }
    {
        uint32_t ifsc = 0x05u;
        int fetched = pc_ok(m, pc) && fetch_word(m, pc, &insn, &ifsc);

        if (!fetched) {
            uint32_t ec = (m->el == 0) ? 0x20u : 0x21u;

            if (raise_sync(m, ec, ifsc, 1, pc, pc, &vec))
                m->pc = vec;
            return;
        }
    }

    memset(&f, 0, sizeof f);
    m->icc_iar_valid = 0;

    if (insn == 0xD503201Fu) {                  /* NOP */
        next = pc + 4u;
        goto finish;
    }
    if ((insn & 0xFFFFF0FFu) == 0xD50340DFu) {  /* MSR DAIFSet, #imm */
        uint8_t set = (uint8_t)((insn >> 8) & 0xFu);

        for (int lane = 0; lane < LIT_N; ++lane)
            m->daif[lane] |= set;
        next = pc + 4u;
        goto finish;
    }
    if ((insn & 0xFFFFF0FFu) == 0xD50340FFu) {  /* MSR DAIFClr, #imm */
        uint8_t clr = (uint8_t)((insn >> 8) & 0xFu);

        for (int lane = 0; lane < LIT_N; ++lane)
            m->daif[lane] &= (uint8_t)~clr;
        next = pc + 4u;
        goto finish;
    }
    if ((insn & 0xFFFFF0FFu) == 0xD50040BFu) {  /* MSR SPSel, #imm */
        m->spsel = (uint8_t)((insn >> 8) & 1u);
        next = pc + 4u;
        goto finish;
    }
    if ((insn & 0xFFE0001Fu) == 0xD4400000u) {  /* HLT */
        m->halted = 1;
        return;
    }
    /* WFI parks the group until an interrupt is pending.  The shared PC
     * advances past WFI; the wait cycles issue no instruction but still
     * commit the graph and advance the board timer. */
    if (insn == 0xD503207Fu) {                  /* WFI */
        m->irq_state |= M_WFI_WAIT;
        next = pc + 4u;
        goto finish;
    }
    if (insn == 0xD503205Fu) {                  /* WFE */
        if ((m->irq_state & M_EVENT) != 0)
            m->irq_state &= (uint8_t)~M_EVENT;
        else if ((m->irq_state & M_FIQ_PENDING) == 0 && !irq_asserted(m))
            m->irq_state |= M_WFE_WAIT;
        next = pc + 4u;
        goto finish;
    }
    if (insn == 0xD503209Fu) {                  /* SEV */
        m->irq_state |= M_EVENT;
        next = pc + 4u;
        goto finish;
    }
    /* The remaining hints and barriers are no-ops: there are no caches
     * and no weak memory model to order. */
    if (insn == 0xD503203Fu || insn == 0xD50320BFu) {
        next = pc + 4u;                         /* YIELD/SEVL */
        goto finish;
    }
    if ((insn & 0xFFFFF0FFu) == 0xD503309Fu
        || (insn & 0xFFFFF0FFu) == 0xD50330BFu
        || (insn & 0xFFFFF0FFu) == 0xD50330DFu) {  /* DSB/DMB/ISB */
        next = pc + 4u;
        goto finish;
    }
    if ((insn & 0xFFE0001Fu) == 0xD4200000u) {  /* BRK */
        uint32_t imm16 = (insn >> 5) & 0xFFFFu;

        if (raise_sync(m, 0x3Cu, imm16, 1, pc + 4u, 0, &vec))
            next = vec;
        goto finish;
    }
    if ((insn & 0xFFE0001Fu) == 0xD4000002u
        || (insn & 0xFFE0001Fu) == 0xD4000003u) {  /* HVC / SMC */
        if (m->linux_mode && m->psci != 0) {
            uint64_t ret = ~0ull;
            int ok = m->psci(m->psci_ctx, (uint32_t)m->x[0][0],
                             m->x[0][1], m->x[0][2], m->x[0][3], &ret);

            if (ok) {
                for (int lane = 0; lane < LIT_N; ++lane)
                    reg_write(m, lane, 0, ret);
                next = pc + 4u;
                goto finish;
            }
        }
        if (raise_sync(m, 0x00u, 0, 0, pc, 0, &vec))
            next = vec;
        goto finish;
    }
    if ((insn & 0xFFE0001Fu) == 0xD4000001u) {  /* SVC */
        uint32_t imm16 = (insn >> 5) & 0xFFFFu;

        if (raise_sync(m, 0x15u, imm16, 1, pc + 4u, 0, &vec))
            next = vec;
        goto finish;
    }
    if (insn == 0xD69F03E0u) {                  /* ERET */
        uint64_t target = m->elr;
        uint32_t mbits = m->spsr[0] & 0xFu;
        int mixed = 0;

        /* The shared PC comes from scalar ELR_EL1; each lane restores
         * its own NZCV/DAIF.  The exception level is vCPU state, so all
         * lanes must agree on the SPSR.M field; a mixed return is a
         * control divergence rather than a per-lane privilege split. */
        for (int lane = 1; lane < LIT_N; ++lane) {
            if ((m->spsr[lane] & 0xFu) != mbits) {
                mixed = 1;
                break;
            }
        }
        if (mixed) {
            group_divergence(m, pc, &next);
            goto finish;
        }
        if (mbits == 0) {
            m->el = 0;
            m->spsel = 0;
        } else {
            m->el = 1;
            m->spsel = (mbits == 5) ? 1u : 0u;
        }
        for (int lane = 0; lane < LIT_N; ++lane)
            pstate_to(m, lane, m->spsr[lane]);
        next = target;
        goto finish;
    }
    if ((insn & 0x7C000000u) == 0x14000000u) {  /* B / BL */
        uint64_t off = (uint64_t)sign_extend(insn & 0x03FFFFFFu, 26) << 2;

        if ((insn & 0x80000000u) != 0) {
            for (int lane = 0; lane < LIT_N; ++lane)
                reg_write(m, lane, 30, pc + 4u);
        }
        next = pc + off;
        goto finish;
    }
    if ((insn & 0xFF000010u) == 0x54000000u) {  /* B.cond */
        int cond = (int)(insn & 0xFu);
        int any = 0;
        int all = 1;

        for (int lane = 0; lane < LIT_N; ++lane) {
            int take = cond_ok(m->nzcv[lane], cond);

            any |= take;
            all &= take;
        }
        if (any && !all) {
            group_divergence(m, pc, &next);
            goto finish;
        }
        /* Condition 1111 is NV: a valid B.cond encoding that is never
         * taken.  cond_ok() returns false for it. */
        if (any)
            next = pc + ((uint64_t)sign_extend((insn >> 5) & 0x7FFFFu, 19)
                         << 2);
        else
            next = pc + 4u;
        goto finish;
    }
    if ((insn & 0x7E000000u) == 0x34000000u) {  /* CBZ / CBNZ */
        int nz = (insn & 0x01000000u) != 0;
        int sf_cbz = (int)(insn >> 31);
        int rt = (int)(insn & 31u);
        int any = 0;
        int all = 1;

        for (int lane = 0; lane < LIT_N; ++lane) {
            uint64_t a = reg_read(m, lane, rt);
            int take;

            if (!sf_cbz)
                a &= LIT_A64_MASK32;
            take = nz ? (a != 0) : (a == 0);
            any |= take;
            all &= take;
        }
        if (any && !all) {
            group_divergence(m, pc, &next);
            goto finish;
        }
        if (any)
            next = pc + ((uint64_t)sign_extend((insn >> 5) & 0x7FFFFu, 19)
                         << 2);
        else
            next = pc + 4u;
        goto finish;
    }
    if ((insn & 0xFFFFFC1Fu) == 0xD61F0000u
        || (insn & 0xFFFFFC1Fu) == 0xD63F0000u
        || (insn & 0xFFFFFC1Fu) == 0xD65F0000u) {  /* BR / BLR / RET */
        int rn = (int)((insn >> 5) & 31u);
        int is_blr = (insn & 0xFFFFFC1Fu) == 0xD63F0000u;
        uint64_t first = reg_read(m, 0, rn);
        int same = 1;

        for (int lane = 1; lane < LIT_N; ++lane)
            if (reg_read(m, lane, rn) != first)
                same = 0;
        /* BLR writes the link before the shared-PC decision; on a bad
         * or divergent target the link write stands. */
        if (is_blr) {
            for (int lane = 0; lane < LIT_N; ++lane)
                reg_write(m, lane, 30, pc + 4u);
        }
        if (!same) {
            group_divergence(m, pc, &next);
            goto finish;
        }
        next = first;
        goto finish;
    }

    for (int lane = 0; lane < LIT_N; ++lane) {
        exec_lane(m, lane, insn, &next, &f);
        if (f.undef || f.fault)
            break;
    }
    if (f.undef) {
        if (raise_sync(m, 0x00u, 0, 0, pc, 0, &vec))
            next = vec;
        goto finish;
    }
    if (f.fault) {
        uint32_t fsc = f.fsc ? f.fsc : 0x05u;
        uint32_t iss = fsc | (f.write ? 0x40u : 0u);
        uint32_t ec = (m->el == 0) ? 0x24u : 0x25u;

        if (raise_sync(m, ec, iss, 1, pc, f.far, &vec))
            next = vec;
        goto finish;
    }
    next = pc + 4u;

finish:
    if (m->halted)
        return;
    if (!pc_ok(m, next)) {
        uint32_t dfsc = ((next & 3u) != 0) ? 0x21u : 0x05u;

        if (raise_sync(m, 0x21u, dfsc, 1, next, next, &vec))
            m->pc = vec;
    } else {
        m->pc = next;
    }
}

/* ----- machine API ---------------------------------------------------- */

void m_clear(M *m) {
    if (m == 0)
        return;
    memset(m, 0, sizeof *m);
    m->el = 1;                      /* cold reset enters EL1h */
    m->spsel = 1;
}

int m_load_program(M *m, const uint32_t *code, int n) {
    if (m == 0 || n < 0 || n > LIT_PROG_MAX || (n > 0 && code == 0))
        return -1;
    if (m->mem != 0) {
        if ((uint64_t)n * 4u > m->mem_size)
            return -1;
        for (int i = 0; i < n; ++i)
            store_le(m->mem + (uint64_t)i * 4u, 4, code[i]);
        m->icache_valid = 0;
    }
    for (int i = 0; i < n; ++i)
        m->prog[i] = code[i];
    m->prog_len = n;
    m_reset(m);
    return n;
}

void m_reset(M *m) {
    if (m == 0)
        return;
    m->pc = 0;
    m->halted = 0;
    m->done = 0;
    m->irq_state = 0;
    m->cycle.active = 0;
    m->cycle.issued = 0;
}

void m_broadcast(M *m, uint32_t insn) {
    if (m == 0)
        return;
    if (m->mem != 0 && m->mem_size >= 4) {
        store_le(m->mem, 4, insn);
        m->icache_valid = 0;
    }
    m->prog[0] = insn;
    m->prog_len = 1;
    m_reset(m);
}

int m_attach_memory(M *m, void *ram, uint64_t size,
                    lit_bus_read_fn bus_read, lit_bus_write_fn bus_write,
                    void *ctx) {
    if (m == 0)
        return 0;
    if (ram == 0 || size == 0) {
        m_detach_memory(m);
        return 0;
    }
#if SIZE_MAX < UINT64_MAX
    /* On a 32-bit host the addressable buffer tops out at SIZE_MAX even
     * though the model's addresses are 64-bit. */
    if (size > (uint64_t)SIZE_MAX)
        return 0;
#endif
    m->mem = (uint8_t *)ram;
    m->mem_size = size;
    m->bus_read = bus_read;
    m->bus_write = bus_write;
    m->bus_ctx = ctx;
    m->icache_valid = 0;
    return 1;
}

void m_detach_memory(M *m) {
    if (m == 0)
        return;
    m->mem = 0;
    m->mem_size = 0;
    m->bus_read = 0;
    m->bus_write = 0;
    m->bus_ctx = 0;
    m->icache_valid = 0;
}

void m_set_vbar(M *m, uint64_t vbar) {
    if (m == 0)
        return;
    m->vbar = vbar;
}

void m_set_irq(M *m, int level) {
    if (m == 0)
        return;
    if (level)
        m->irq_state |= M_IRQ_PENDING;
    else
        m->irq_state &= (uint8_t)~M_IRQ_PENDING;
}

void m_set_fiq(M *m, int level) {
    if (m == 0)
        return;
    if (level)
        m->irq_state |= M_FIQ_PENDING;
    else
        m->irq_state &= (uint8_t)~M_FIQ_PENDING;
}

int m_irq_pending(const M *m) {
    return m != 0 && irq_asserted(m);
}

int m_fiq_pending(const M *m) {
    return m != 0 && (m->irq_state & M_FIQ_PENDING) != 0;
}

int m_wfx_waiting(const M *m) {
    return m != 0
        && (m->irq_state & (M_WFI_WAIT | M_WFE_WAIT)) != 0;
}

void m_set_event(M *m) {
    if (m != 0)
        m->irq_state |= M_EVENT;
}

void m_set_psci(M *m, void *ctx,
                int (*fn)(void *ctx, uint32_t fn, uint64_t a1,
                          uint64_t a2, uint64_t a3, uint64_t *ret)) {
    if (m == 0)
        return;
    m->psci_ctx = ctx;
    m->psci = fn;
}

int m_event_pending(const M *m) {
    return m != 0 && (m->irq_state & M_EVENT) != 0;
}

void m_timer_tick(M *m, uint64_t count) {
    if (m == 0)
        return;
    m->timer_count = count;
    timer_refresh(m);
}

int m_timer_level(const M *m) {
    return m != 0 && m->timer_irq != 0;
}

uint64_t m_timer_count(const M *m) {
    return m != 0 ? m->timer_count : 0;
}

uint64_t m_get_esr(const M *m) {
    return m != 0 ? m->esr : 0;
}

uint64_t m_get_elr(const M *m) {
    return m != 0 ? m->elr : 0;
}

uint64_t m_get_far(const M *m) {
    return m != 0 ? m->far : 0;
}

uint32_t m_get_spsr(const M *m, int lane) {
    if (m == 0 || lane < 0 || lane >= LIT_N)
        return 0;
    return m->spsr[lane];
}

void m_set_vcpu_id(M *m, uint32_t id) {
    if (m == 0)
        return;
    m->id = id;
}

uint32_t m_get_vcpu_id(const M *m) {
    return m != 0 ? m->id : 0;
}

void m_set_reg(M *m, int lane, int reg, uint64_t value) {
    if (m == 0 || reg < 0 || reg >= LIT_REGS || reg == 31)
        return;
    reg_write(m, lane, reg, value);
}

uint64_t m_get_reg(const M *m, int lane, int reg) {
    return reg_read(m, lane, reg);
}

void m_set_sp(M *m, int lane, uint64_t value) {
    if (m == 0)
        return;
    sp_write(m, lane, value);
}

uint64_t m_get_sp(const M *m, int lane) {
    return sp_read(m, lane);
}

void m_set_pc(M *m, uint64_t pc) {
    if (m == 0)
        return;
    m->pc = pc;
}

uint64_t m_get_pc(const M *m) {
    return m != 0 ? m->pc : 0;
}

/* ----- per-vCPU robot-group control ----------------------------------- */

void m_vcpu_reset(M *m, uint64_t entry) {
    if (m == 0)
        return;

    /* A vCPU reset clears every lane's architectural state, including
     * the graph quartet x0..x3 of every slot.  A board that resets the
     * vCPU therefore re-seeds the slots it wants to survive. */
    for (int lane = 0; lane < LIT_N; ++lane) {
        for (int r = 0; r < LIT_REGS; ++r)
            m->x[lane][r] = 0;
        memset(m->v[lane], 0, sizeof m->v[lane]);
        m->fpcr[lane] = 0;
        m->fpsr[lane] = 0;
        m->sp[lane] = 0;
        m->sp_el0[lane] = 0;
        m->nzcv[lane] = 0;
        m->daif[lane] = 0;
        m->spsr[lane] = 0;
        m->lane_id[lane] = 0;
        m->excl_addr[lane] = 0;
        m->excl_valid[lane] = 0;
    }
    memset(m->g_v, 0, sizeof m->g_v);
    memset(m->g_src, 0, sizeof m->g_src);
    memset(m->g_gain, 0, sizeof m->g_gain);
    memset(m->g_weight, 0, sizeof m->g_weight);
    m->pc = entry;
    m->halted = 0;
    m->done = 0;
    m->vbar = 0;
    m->elr = 0;
    m->esr = 0;
    m->far = 0;
    m->el = 1;
    m->spsel = 1;
    m->sctlr = 0;
    m->tcr = 0;
    m->ttbr0 = 0;
    m->ttbr1 = 0;
    m->mair = 0;
    m->contextidr = 0;
    m->cpacr = 0;
    m->tpidr_el0 = 0;
    m->tpidr_el1 = 0;
    m->gicv3_enabled = 0;
    m->gicv3_pending = 0;
    m->gicv3_active = 0;
    m->gicv3_group = 0;
    memset(m->gicv3_priority, 0, sizeof m->gicv3_priority);
    m->icc_sre = 0;
    m->icc_ctlr = 0;
    m->icc_pmr = 0;
    m->icc_bpr1 = 0;
    m->icc_igrpen1 = 0;
    m->gicv3_dist_on = 0;
    m->gicv3_irq = 0;
    m->icc_iar_cache = 0;
    m->icc_iar_valid = 0;
    m->gicv3_sgi = 0;
    m->gicv3_sgi_ctx = 0;
    m->irq_state = 0;
    m->timer_count = 0;
    m->cntp_cval = 0;
    m->cntv_cval = 0;
    m->cntvoff = 0;
    m->cntp_ctl = 0;
    m->cntv_ctl = 0;
    m->timer_irq = 0;
    m->cycle.active = 0;
    m->cycle.issued = 0;
}

void m_vcpu_start(M *m, uint64_t entry) {
    if (m == 0)
        return;
    m->pc = entry;
    m->halted = 0;
    m->done = 0;
    m->irq_state &= (uint8_t)~(M_WFI_WAIT | M_WFE_WAIT);
}

void m_vcpu_stop(M *m) {
    if (m == 0)
        return;
    m->halted = 1;
    m->done = 1;
}

int m_vcpu_running(const M *m) {
    if (m == 0)
        return 0;
    return !m->halted;
}

/* ----- split machine cycle ------------------------------------------- */

/* The cycle snapshot lives inside one M (m->cycle), so two M instances
 * may have cycles open at the same time.  A host that runs lanes on
 * several threads must still serialize the calls for one M, because the
 * instruction window and the register file are shared. */
int m_cycle_begin(M *m) {
    if (m == 0 || m->done || m->cycle.active)
        return 0;

    /* Phase 1: snapshot V and the weights for every slot.  The graph
     * assignment is global over all 128 lanes and uses the F registers
     * as they stand at the cycle boundary; an A64 write to src/gain in
     * the issue phase reconnects the graph on the following cycle. */
    for (int lane = 0; lane < LIT_N; ++lane) {
        m->cycle.old_v[lane] = slot_v(m, lane);
        m->cycle.old_w[lane] = (uint32_t)slot_weight(m, lane);
    }
    if (m->halted) {
        m->done = 1;
        return 0;
    }
    for (int lane = 0; lane < LIT_N; ++lane)
        m->cycle.next_v[lane] = graph_next_slot(m, lane, m->cycle.old_v);

    m->cycle.active = 1;
    m->cycle.issued = 0;
    return 1;
}

void m_cycle_step(M *m) {
    if (m == 0 || !m->cycle.active || m->cycle.issued)
        return;
    m->cycle.issued = 1;
    vcpu_issue_one(m);
}

uint64_t m_cycle_commit(M *m) {
    uint64_t dist = 0;

    if (m == 0 || !m->cycle.active)
        return 0;

    /* A host may commit without stepping; the group issue is mandatory
     * once per cycle, so it happens here if it has not happened yet. */
    if (!m->cycle.issued) {
        m->cycle.issued = 1;
        vcpu_issue_one(m);
    }

    /* Phase 3: the graph commit is global over all 128 lanes.  A halted
     * group still commits this cycle's transition; a collapse F
     * therefore collapses all 128 slots in one step and d counts all
     * 128.  x0 is architectural V, so an A64 write to x0 is visible to
     * the instruction but is overwritten here. */
    for (int lane = 0; lane < LIT_N; ++lane) {
        if (m->linux_mode)
            m->g_v[lane] = m->cycle.next_v[lane];
        else
            m->x[lane][LIT_GRAPH_V] = m->cycle.next_v[lane];
        dist += (uint64_t)m->cycle.old_w[lane]
              * popcount_u64(m->cycle.old_v[lane]
                             ^ m->cycle.next_v[lane]);
    }
    m->distance = dist;
    m->cycle.active = 0;

    if (m->halted)
        m->done = 1;
    return dist;
}

void m_step(M *m) {
    if (m == 0 || m->done)
        return;
    if (!m_cycle_begin(m))
        return;
    m_cycle_step(m);
    (void)m_cycle_commit(m);
}

uint64_t m_run(M *m, uint64_t max_steps) {
    uint64_t steps = 0;

    if (m == 0)
        return 0;
    while (steps < max_steps && !m->done) {
        m_step(m);
        ++steps;
    }
    return steps;
}

int m_done(const M *m) {
    return m ? m->done : 1;
}

/* ----- graph register map -------------------------------------------- */

/* Slot indices use the low 7 bits.  Masking here keeps a value written
 * directly into a register from indexing outside the machine. */
static unsigned graph_slot_index(uint64_t src) {
    return (unsigned)(src & (uint64_t)(LIT_N - 1));
}

static uint64_t graph_term(
    const uint64_t old_v[LIT_N], uint64_t src, uint64_t gain
) {
    return old_v[graph_slot_index(src)] * gain;
}

/* The graph slots live in x0..x3 for native LIT guests and in the
 * g_* shadow arrays for Linux-compatible vCPUs.  These accessors keep
 * the cycle and the public graph API unaware of which ABI is active. */
static uint64_t slot_v(const M *m, int i) {
    return m->linux_mode ? m->g_v[i] : m->x[i][LIT_GRAPH_V];
}

static uint64_t slot_src(const M *m, int i) {
    return m->linux_mode ? m->g_src[i] : m->x[i][LIT_GRAPH_SRC];
}

static uint64_t slot_gain(const M *m, int i) {
    return m->linux_mode ? m->g_gain[i] : m->x[i][LIT_GRAPH_GAIN];
}

static uint64_t slot_weight(const M *m, int i) {
    return m->linux_mode ? m->g_weight[i] : m->x[i][LIT_GRAPH_WEIGHT];
}

/* Compute one slot from the old V snapshot and the F registers.  The
 * potential at src is multiplied by this slot's gain and assigned
 * straight to its out-edge; there is nothing to sum or merge. */
static uint64_t graph_next_slot(
    const M *m, int i, const uint64_t old_v[LIT_N]
) {
    return graph_term(old_v, slot_src(m, i), slot_gain(m, i));
}

void m_set_linux_mode(M *m, int on) {
    if (m != 0)
        m->linux_mode = on ? 1u : 0u;
}

int m_linux_mode(const M *m) {
    return m != 0 && m->linux_mode != 0;
}

void m_graph_init(M *m) {
    if (m == 0)
        return;
    for (int i = 0; i < LIT_N; ++i) {
        if (m->linux_mode) {
            m->g_v[i] = 0;
            m->g_src[i] = (uint64_t)i;
            m->g_gain[i] = 0;
            m->g_weight[i] = 1;
        } else {
            uint64_t *x = m->x[i];

            x[LIT_GRAPH_V] = 0;
            x[LIT_GRAPH_SRC] = (uint64_t)i;
            x[LIT_GRAPH_GAIN] = 0;
            x[LIT_GRAPH_WEIGHT] = 1;
        }
    }
}

int m_graph_set_edge(M *m, int i, uint32_t src, uint64_t gain) {
    if (m == 0 || i < 0 || i >= LIT_N || src >= (uint32_t)LIT_N)
        return 0;
    if (m->linux_mode) {
        m->g_src[i] = src;
        m->g_gain[i] = gain;
    } else {
        m->x[i][LIT_GRAPH_SRC] = src;
        m->x[i][LIT_GRAPH_GAIN] = gain;
    }
    return 1;
}

uint64_t m_graph_distance(const M *m) {
    return m ? m->distance : 0;
}

static int popcount_u64(uint64_t x) {
    int n = 0;

    while (x != 0) {
        x &= x - 1;
        ++n;
    }
    return n;
}

uint64_t distance_hamming(
    const uint64_t a[LIT_N], const uint64_t b[LIT_N],
    const uint32_t w[LIT_N]
) {
    uint64_t d = 0;

    for (int i = 0; i < LIT_N; ++i) {
        uint64_t diff = a[i] ^ b[i];

        d += (uint64_t)w[i] * (uint64_t)popcount_u64(diff);
    }
    return d;
}
