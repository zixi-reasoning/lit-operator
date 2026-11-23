/*
 * lit.c — one 128-core AArch64 processor with the LIT graph
 *
 * The machine has LIT_N cores.  Every core owns 32 integer registers,
 * a program counter, and an NZCV byte.  When the host attaches RAM the
 * machine is von Neumann: instructions and data share one flat address
 * space, and fetch reads RAM 16 KiB at a time into the prog[] window.
 * Without RAM, prog[] is the whole code store and the old register-file
 * machine is unchanged.  Instructions are real 32-bit AArch64 encodings;
 * the subset is listed in lit.h and docs/en/isa.md.
 *
 * The graph is not a second machine and not a second state array.  It
 * is a fixed register map inside the same file:
 *
 *     x0 = V, x1 = src, x2 = gain, x3 = weight.
 *
 * Each slot has one in-edge.  Each machine cycle snapshots V, computes
 *
 *     V_next[i] = V[src[i]] * gain[i]
 *
 * from that snapshot and the current F registers, issues one A64
 * instruction on every live core, and commits V_next to x0.  The A64
 * program is therefore the reconnection mechanism: writing x1/x2
 * changes the graph from the next cycle onward.
 *
 * Core c can identify itself with
 *
 *     MRS Xd, MPIDR_EL1
 *
 * which returns c.  There is no FP/SIMD, no MMU, and no dynamic
 * allocation.  The register file is 128 * 32 * 8 = 32 KiB; the whole M
 * stays in static/global storage and grows by the instruction window
 * and exception state (see sizeof(M) in the checks).
 *
 * Build:
 *   cc -std=c11 -Wall -Wextra -Werror -O2 -c lit.c
 */

#include "lit.h"
#include "lit_ooo.h"

#include <stdint.h>
#include <string.h>

#define LIT_A64_SIGN64 0x8000000000000000ull
#define LIT_A64_MASK32 0xFFFFFFFFull

static int popcount_u64(uint64_t x);
static uint64_t reg_read(const M *m, int core, int reg);
static void reg_write(M *m, int core, int reg, uint64_t value);
static int64_t sign_extend(uint64_t value, int bits);
static uint64_t shift_value(uint64_t v, int kind, int amount, int sf);
static int cond_ok(uint8_t nzcv, int cond);
static void flags_nz(M *m, int core, uint64_t result, int sf);
static void flags_addsub(
    M *m, int core, uint64_t a, uint64_t b, uint64_t result, int sub, int sf
);
static void branch_to(M *m, int core, uint64_t target, uint32_t *next);
static void exec_insn(M *m, int core, uint32_t insn, uint32_t *next);
static uint64_t graph_next_slot(
    const M *m, int i, const uint64_t old_v[LIT_N]
);

static int pc_ok(const M *m, uint32_t pc);
static int fetch_word(M *m, int core, uint32_t pc, uint32_t *insn);
static int raise_sync(
    M *m, int core, uint32_t ec, uint32_t iss, int il,
    uint64_t elr, uint64_t far, uint32_t *next
);
static void undef_insn(M *m, int core, uint32_t *next);
static uint64_t pstate_from(const M *m, int core);
static void pstate_to(M *m, int core, uint64_t spsr);
static int sysreg_id(int o0, int op1, int crn, int crm, int op2);
static int sysreg_writable(int id);
static uint64_t sysreg_read(const M *m, int core, int id);
static void sysreg_write(M *m, int core, int id, uint64_t value);
static int decode_bitmask(
    int sf, int n, int imms, int immr, uint64_t *out
);

/* One machine cycle uses these buffers to hold the old V snapshot and
 * the computed next V.  They are static so m_step() never allocates. */
static uint64_t graph_old_v[LIT_N];
static uint64_t graph_next_v[LIT_N];
static uint32_t graph_old_w[LIT_N];

/* A host that runs harts on different threads can open one cycle with
 * m_cycle_begin(), feed each hart with m_cycle_step(), and close it with
 * m_cycle_commit().  The snapshot buffers above are still process-wide,
 * so only one cycle may be open at a time and the host must serialize
 * the calls for that cycle.  m_step() uses the same path. */
static int graph_cycle_active;
static M *graph_cycle_m;
static uint8_t graph_cycle_arrived[LIT_N];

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

uint32_t lit_a64_nop(void) {
    return 0xD503201Fu;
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
    int64_t delta = (int64_t)(target & ~0xFFFull)
                  - (int64_t)(pc & ~0xFFFull);
    int64_t pages;

    if ((delta % 4096) != 0)
        return 0;
    pages = delta / 4096;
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

uint32_t lit_a64_eret(void) {
    return 0xD69F03E0u;
}

/* ----- machine helpers ------------------------------------------------ */

static uint64_t reg_read(const M *m, int core, int reg) {
    if (core < 0 || core >= LIT_N || reg < 0 || reg >= LIT_REGS || reg == 31)
        return 0;
    return m->x[core][reg];
}

static void reg_write(M *m, int core, int reg, uint64_t value) {
    if (core < 0 || core >= LIT_N || reg < 0 || reg >= LIT_REGS || reg == 31)
        return;
    m->x[core][reg] = value;
}

/* Add/subtract-immediate uses register 31 as SP, not XZR. */
static uint64_t sp_read(const M *m, int core) {
    if (core < 0 || core >= LIT_N)
        return 0;
    return m->sp[core];
}

static void sp_write(M *m, int core, uint64_t value) {
    if (core < 0 || core >= LIT_N)
        return;
    m->sp[core] = value;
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
static void flags_nz(M *m, int core, uint64_t result, int sf) {
    uint8_t f = 0;

    if (result == 0)
        f |= 4u;
    if (result & (sf ? LIT_A64_SIGN64 : (1ull << 31)))
        f |= 8u;
    m->nzcv[core] = f;
}

/* Add/subtract flags: C is the carry out for ADD and "no borrow" for
 * SUB; V is signed overflow.  Callers pass operands already masked to
 * the selected width. */
static void flags_addsub(
    M *m, int core, uint64_t a, uint64_t b, uint64_t result, int sub, int sf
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
    m->nzcv[core] = f;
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
         * works with the usual one-cycle visibility. */
        if (m->icache_valid
            && addr < (uint64_t)m->icache_base + LIT_ICACHE_BYTES
            && addr + (uint64_t)size > (uint64_t)m->icache_base)
            m->icache_valid = 0;
        return 1;
    }
    if (m->bus_write != 0)
        return m->bus_write(m->bus_ctx, addr, size, value);
    return 0;
}

static int pc_ok(const M *m, uint32_t pc) {
    if ((pc & 3u) != 0)
        return 0;
    if (m->mem != 0)
        return (uint64_t)pc < m->mem_size;
    return (uint64_t)pc < (uint64_t)(uint32_t)m->prog_len * 4u;
}

/* Fetch one word.  With RAM attached the PC is an address and prog[] is
 * a 16 KiB window filled from RAM; without RAM prog[] is the store. */
static int fetch_word(M *m, int core, uint32_t pc, uint32_t *insn) {
    (void)core;
    if (m->mem != 0) {
        if ((pc & 3u) != 0 || (uint64_t)pc >= m->mem_size)
            return 0;
        if (!m->icache_valid
            || pc < m->icache_base
            || (uint64_t)pc >= (uint64_t)m->icache_base + LIT_ICACHE_BYTES) {
            uint32_t base = pc & ~(uint32_t)(LIT_ICACHE_BYTES - 1u);
            uint64_t avail = m->mem_size - (uint64_t)base;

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
        *insn = m->prog[(pc - m->icache_base) >> 2];
        return 1;
    }
    if ((uint64_t)pc >= (uint64_t)(uint32_t)m->prog_len * 4u)
        return 0;
    *insn = m->prog[pc >> 2];
    return 1;
}

static uint64_t pstate_from(const M *m, int core) {
    uint64_t v = 5;                 /* PSTATE.M = EL1h */
    uint8_t nzcv = m->nzcv[core];

    if (nzcv & 8u)
        v |= 1ull << 31;
    if (nzcv & 4u)
        v |= 1ull << 30;
    if (nzcv & 2u)
        v |= 1ull << 29;
    if (nzcv & 1u)
        v |= 1ull << 28;
    v |= (uint64_t)(m->daif[core] & 0xFu) << 6;
    return v;
}

static void pstate_to(M *m, int core, uint64_t spsr) {
    uint8_t f = 0;

    if (spsr & (1ull << 31))
        f |= 8u;
    if (spsr & (1ull << 30))
        f |= 4u;
    if (spsr & (1ull << 29))
        f |= 2u;
    if (spsr & (1ull << 28))
        f |= 1u;
    m->nzcv[core] = f;
    m->daif[core] = (uint8_t)((spsr >> 6) & 0xFu);
}

/* Take a synchronous exception to EL1.  The vector is VBAR_EL1 + 0x200
 * for same-EL synchronous exceptions.  With no usable vector table the
 * core halts, which is the legacy machine's contract.  Returns 1 and
 * sets *next when the exception was taken, 0 when the core halted. */
static int raise_sync(
    M *m, int core, uint32_t ec, uint32_t iss, int il,
    uint64_t elr, uint64_t far, uint32_t *next
) {
    uint64_t vbar = m->vbar[core];
    uint64_t vec;

    if (vbar == 0 || (vbar & 0x7FFu) != 0) {
        m->halted[core] = 1;
        return 0;
    }
    vec = vbar + 0x200u;
    if (vec > 0xFFFFFFFFull || !pc_ok(m, (uint32_t)vec)) {
        m->halted[core] = 1;
        return 0;
    }
    m->elr[core] = elr;
    m->esr[core] = ((uint64_t)(ec & 0x3Fu) << 26)
                 | ((uint64_t)(il ? 1 : 0) << 25)
                 | (iss & 0x1FFFFFFu);
    m->far[core] = far;
    m->spsr[core] = (uint32_t)pstate_from(m, core);
    m->daif[core] = 0xFu;
    *next = (uint32_t)vec;
    return 1;
}

static void undef_insn(M *m, int core, uint32_t *next) {
    uint32_t vec;

    if (raise_sync(m, core, 0x00u, 0, 0, m->pc[core], 0, &vec))
        *next = vec;
}

/* Perform the memory half of a single-register load or store once the
 * effective address is known.  opc is the A64 opc field: 0 store,
 * 1 load, 2 signed load to X, 3 signed load to W.  size is the log2
 * access width.  PRFM is a no-op. */
static void ldst_scalar(
    M *m, int core, uint32_t pc, int size, int opc,
    int rt, uint64_t addr, uint32_t *next
) {
    int nbytes = 1 << size;
    uint64_t value;
    int sign = 0;

    if (opc == 2 && size == 3)
        return;                                 /* PRFM */
    if (opc == 3 && size >= 2) {
        undef_insn(m, core, next);              /* unallocated */
        return;
    }
    if (opc == 2)
        sign = 64;                              /* LDRS X */
    else if (opc == 3)
        sign = 32;                              /* LDRS W */
    if (opc == 0) {                             /* store */
        uint32_t vec = 0;

        if (!m_mem_write(m, addr, nbytes, reg_read(m, core, rt))) {
            if (raise_sync(m, core, 0x25u, 0x45u, 1, pc, addr, &vec))
                *next = vec;
        }
        return;
    }
    {
        uint32_t vec = 0;

        if (!m_mem_read(m, addr, nbytes, &value)) {
            if (raise_sync(m, core, 0x25u, 0x05u, 1, pc, addr, &vec))
                *next = vec;
            return;
        }
    }
    if (sign == 64)
        value = (uint64_t)sign_extend(value, nbytes * 8);
    else if (sign == 32)
        value = (uint64_t)sign_extend(value, nbytes * 8) & LIT_A64_MASK32;
    reg_write(m, core, rt, value);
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
    return -1;
}

static int sysreg_writable(int id) {
    return id != LIT_SR_MPIDR_EL1 && id != LIT_SR_CURRENTEL;
}

static uint64_t sysreg_read(const M *m, int core, int id) {
    switch (id) {
    case LIT_SR_MPIDR_EL1:
        return 0x40000000ull | (uint64_t)(uint32_t)core;
    case LIT_SR_CURRENTEL:
        return 4ull;                    /* EL1 << 2 */
    case LIT_SR_DAIF:
        return (uint64_t)(m->daif[core] & 0xFu) << 6;
    case LIT_SR_VBAR_EL1:
        return m->vbar[core];
    case LIT_SR_ESR_EL1:
        return m->esr[core];
    case LIT_SR_ELR_EL1:
        return m->elr[core];
    case LIT_SR_SPSR_EL1:
        return m->spsr[core];
    case LIT_SR_FAR_EL1:
        return m->far[core];
    default:
        return 0;
    }
}

static void sysreg_write(M *m, int core, int id, uint64_t value) {
    switch (id) {
    case LIT_SR_DAIF:
        m->daif[core] = (uint8_t)((value >> 6) & 0xFu);
        break;
    case LIT_SR_VBAR_EL1:
        m->vbar[core] = value;
        break;
    case LIT_SR_ESR_EL1:
        m->esr[core] = value;
        break;
    case LIT_SR_ELR_EL1:
        m->elr[core] = value;
        break;
    case LIT_SR_SPSR_EL1:
        m->spsr[core] = (uint32_t)value;
        break;
    case LIT_SR_FAR_EL1:
        m->far[core] = value;
        break;
    default:
        break;
    }
}

static void branch_to(M *m, int core, uint64_t target, uint32_t *next) {
    uint32_t vec;

    if (target > 0xFFFFFFFFull) {
        if (raise_sync(m, core, 0x21u, 0x05u, 1,
                       (uint64_t)m->pc[core], target, &vec))
            *next = vec;
        return;
    }
    /* Misalignment and out-of-range targets trap on the next fetch, so
     * the ELR is the target, exactly as an instruction abort should be. */
    *next = (uint32_t)target;
}

/* Execute one decoded word.  *next is the fall-through or branch
 * target; the caller stores it when the core stays alive. */
static void exec_insn(M *m, int core, uint32_t insn, uint32_t *next) {
    uint32_t pc = m->pc[core];
    int sf = (int)(insn >> 31);
    uint32_t rd;
    uint32_t rn;
    uint32_t rm;
    uint64_t a;
    uint64_t b;
    uint64_t r;

    *next = pc + 4u;

    if (insn == 0xD503201Fu) {            /* NOP */
        return;
    }
    if ((insn & 0xFFE0001Fu) == 0xD4400000u) {  /* HLT */
        m->halted[core] = 1;
        return;
    }
    /* Hints and barriers are no-ops here: there are no caches, no weak
     * memory model to order, and no interrupts to wait for. */
    if (insn == 0xD503203Fu || insn == 0xD503205Fu
        || insn == 0xD503207Fu || insn == 0xD503209Fu
        || insn == 0xD50320BFu) {               /* YIELD/WFE/WFI/SEV/SEVL */
        return;
    }
    if ((insn & 0xFFFFF0FFu) == 0xD503309Fu
        || (insn & 0xFFFFF0FFu) == 0xD50330BFu
        || (insn & 0xFFFFF0FFu) == 0xD50330DFu) {  /* DSB/DMB/ISB */
        return;
    }
    if ((insn & 0xFFE0001Fu) == 0xD4200000u) {  /* BRK */
        uint32_t vec = 0;
        uint32_t imm16 = (insn >> 5) & 0xFFFFu;

        raise_sync(m, core, 0x3Cu, imm16, 1, (uint64_t)pc + 4u, 0, &vec);
        if (!m->halted[core])
            *next = vec;
        return;
    }
    if ((insn & 0xFFE0001Fu) == 0xD4000001u) {  /* SVC */
        uint32_t vec = 0;
        uint32_t imm16 = (insn >> 5) & 0xFFFFu;

        raise_sync(m, core, 0x15u, imm16, 1, (uint64_t)pc + 4u, 0, &vec);
        if (!m->halted[core])
            *next = vec;
        return;
    }
    if (insn == 0xD69F03E0u) {                  /* ERET */
        uint64_t target = m->elr[core];

        pstate_to(m, core, m->spsr[core]);
        if (target > 0xFFFFFFFFull) {
            uint32_t vec = 0;

            if (raise_sync(m, core, 0x21u, 0x05u, 1,
                           target, target, &vec))
                *next = vec;
            return;
        }
        *next = (uint32_t)target;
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
            undef_insn(m, core, next);
            return;
        }
        if (is_read) {
            reg_write(m, core, (int)(insn & 31u),
                      sysreg_read(m, core, id));
        } else {
            if (!sysreg_writable(id)) {
                undef_insn(m, core, next);
                return;
            }
            sysreg_write(m, core, id,
                         reg_read(m, core, (int)(insn & 31u)));
        }
        return;
    }

    if ((insn & 0x3F000000u) == 0x3A000000u
        || (insn & 0x3F000000u) == 0x3B000000u) {
        /* Unallocated load/store register space. */
        undef_insn(m, core, next);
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
                undef_insn(m, core, next);
                return;
            }
            if (opc == 2 && size == 3) {        /* PRFM (register) */
                if (option != 3 || scaled) {
                    undef_insn(m, core, next);
                    return;
                }
                return;
            }
            off = reg_read(m, core, rm);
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
                undef_insn(m, core, next);
                return;
            }
            off <<= scaled ? size : 0;
            base = (rn == 31) ? sp_read(m, core)
                              : reg_read(m, core, rn);
            ldst_scalar(m, core, pc, size, opc, rt, base + off, next);
            return;
        }
        base = (rn == 31) ? sp_read(m, core)
                          : reg_read(m, core, rn);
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
                    sp_write(m, core, base + (uint64_t)(int64_t)off9);
                else
                    reg_write(m, core, rn,
                              base + (uint64_t)(int64_t)off9);
            } else if (amode == 3) {            /* pre-index */
                addr = base + (uint64_t)(int64_t)off9;
                if (rn == 31)
                    sp_write(m, core, addr);
                else
                    reg_write(m, core, rn, addr);
            } else {                            /* unprivileged */
                undef_insn(m, core, next);
                return;
            }
        }
        ldst_scalar(m, core, pc, size, opc, rt, addr, next);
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
        uint64_t base = (rn == 31) ? sp_read(m, core)
                                   : reg_read(m, core, rn);
        uint64_t addr;
        uint64_t wb;
        uint64_t v1;
        uint64_t v2;
        uint32_t vec = 0;

        if (opc_pair == 3 || (opc_pair == 1 && !load)) {
            /* STGP/STZ2G share opc=01 with LDPSW, and opc=11 is
             * unallocated for the integer pair forms. */
            undef_insn(m, core, next);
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
            if (!m_mem_read(m, addr, elem, &v1)
                || !m_mem_read(m, addr + (uint64_t)elem, elem, &v2)) {
                if (raise_sync(m, core, 0x25u, 0x05u, 1,
                               pc, addr, &vec))
                    *next = vec;
                return;
            }
            if (sign_pair) {                    /* LDPSW */
                v1 = (uint64_t)sign_extend(v1, 32);
                v2 = (uint64_t)sign_extend(v2, 32);
            }
            reg_write(m, core, rt, v1);
            reg_write(m, core, rt2, v2);
        } else {
            if (!m_mem_write(m, addr, elem, reg_read(m, core, rt))
                || !m_mem_write(m, addr + (uint64_t)elem, elem,
                                reg_read(m, core, rt2))) {
                if (raise_sync(m, core, 0x25u, 0x45u, 1,
                               pc, addr, &vec))
                    *next = vec;
                return;
            }
        }
        if (mode == 1 || mode == 3) {
            if (rn == 31)
                sp_write(m, core, wb);
            else
                reg_write(m, core, rn, wb);
        }
        return;
    }

    if ((insn & 0x3F000000u) == 0x18000000u) {  /* LDR literal */
        int opc = (int)(insn >> 30);
        int rt = (int)(insn & 31u);
        int64_t off = sign_extend((insn >> 5) & 0x7FFFFu, 19) << 2;
        uint64_t addr = (uint64_t)pc + (uint64_t)off;
        uint64_t value;
        uint32_t vec = 0;

        if (opc == 3)
            return;                             /* PRFM literal */
        if (!m_mem_read(m, addr, (opc == 1) ? 8 : 4, &value)) {
            if (raise_sync(m, core, 0x25u, 0x05u, 1, pc, addr, &vec))
                *next = vec;
            return;
        }
        if (opc == 2)
            value = (uint64_t)sign_extend(value, 32);
        reg_write(m, core, rt, value);
        return;
    }

    if ((insn & 0x1F000000u) == 0x10000000u) {  /* ADR / ADRP */
        uint32_t immlo = (insn >> 29) & 3u;
        uint64_t immhi = (insn >> 5) & 0x7FFFFu;
        int64_t imm21 = sign_extend((immhi << 2) | immlo, 21);

        if ((insn & 0x80000000u) != 0)
            reg_write(m, core, (int)(insn & 31u),
                      ((uint64_t)pc & ~0xFFFull)
                      + ((uint64_t)imm21 << 12));
        else
            reg_write(m, core, (int)(insn & 31u),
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
            undef_insn(m, core, next);
            return;
        }
        rn = (insn >> 5) & 31u;
        rd = insn & 31u;
        a = reg_read(m, core, (int)rn);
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
            flags_nz(m, core, r, sf);
        reg_write(m, core, (int)rd, r);
        return;
    }

    if ((insn & 0x3FE00800u) == 0x1A800000u) {  /* CSEL family */
        int op = (int)((insn >> 30) & 1u);
        int o2 = (int)((insn >> 10) & 1u);
        int cond = (int)((insn >> 12) & 0xFu);

        rn = (insn >> 5) & 31u;
        rm = (insn >> 16) & 31u;
        rd = insn & 31u;
        if (cond_ok(m->nzcv[core], cond)) {
            r = reg_read(m, core, (int)rn);
        } else {
            r = reg_read(m, core, (int)rm);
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
        reg_write(m, core, (int)rd, r);
        return;
    }
    if ((insn & 0x7C000000u) == 0x14000000u) {  /* B / BL */
        uint64_t off = (uint64_t)sign_extend(insn & 0x03FFFFFFu, 26) << 2;
        uint64_t target = (uint64_t)pc + off;

        if ((insn & 0x80000000u) != 0)
            reg_write(m, core, 30, (uint64_t)pc + 4u);
        branch_to(m, core, target, next);
        return;
    }
    if ((insn & 0xFF000010u) == 0x54000000u) {  /* B.cond */
        int cond = (int)(insn & 0xFu);

        /* Condition 1111 is NV: a valid B.cond encoding that is never
         * taken.  cond_ok() returns false for it. */
        if (cond_ok(m->nzcv[core], cond)) {
            uint64_t off =
                (uint64_t)sign_extend((insn >> 5) & 0x7FFFFu, 19) << 2;
            branch_to(m, core, (uint64_t)pc + off, next);
        }
        return;
    }
    if ((insn & 0x7E000000u) == 0x34000000u) {  /* CBZ / CBNZ */
        int nz = (insn & 0x01000000u) != 0;
        int take;

        rd = insn & 31u;
        a = reg_read(m, core, (int)rd);
        if (!sf)
            a &= LIT_A64_MASK32;
        take = nz ? (a != 0) : (a == 0);
        if (take) {
            uint64_t off =
                (uint64_t)sign_extend((insn >> 5) & 0x7FFFFu, 19) << 2;
            branch_to(m, core, (uint64_t)pc + off, next);
        }
        return;
    }
    if ((insn & 0xFFFFFC1Fu) == 0xD61F0000u) {  /* BR */
        rn = (insn >> 5) & 31u;
        branch_to(m, core, reg_read(m, core, (int)rn), next);
        return;
    }
    if ((insn & 0xFFFFFC1Fu) == 0xD63F0000u) {  /* BLR */
        uint64_t target;

        rn = (insn >> 5) & 31u;
        target = reg_read(m, core, (int)rn);
        reg_write(m, core, 30, (uint64_t)pc + 4u);
        branch_to(m, core, target, next);
        return;
    }
    if ((insn & 0xFFFFFC1Fu) == 0xD65F0000u) {  /* RET */
        rn = (insn >> 5) & 31u;
        branch_to(m, core, reg_read(m, core, (int)rn), next);
        return;
    }

    if ((insn & 0x1F800000u) == 0x12800000u) {  /* MOVN/MOVZ/MOVK */
        uint32_t opc = (insn >> 29) & 3u;
        uint32_t hw = (insn >> 21) & 3u;
        uint32_t imm16 = (insn >> 5) & 0xFFFFu;

        rd = insn & 31u;
        if (!sf && hw > 1u) {
            undef_insn(m, core, next);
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
            uint64_t old = reg_read(m, core, (int)rd);
            uint64_t mask = 0xFFFFull << (hw * 16u);

            r = (old & ~mask) | ((uint64_t)imm16 << (hw * 16u));
            if (!sf)
                r &= LIT_A64_MASK32;
        } else {
            undef_insn(m, core, next);
            return;
        }
        reg_write(m, core, (int)rd, r);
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
        a = (rn == 31u) ? sp_read(m, core)
                        : reg_read(m, core, (int)rn);
        b = imm;
        if (!sf) {
            a &= LIT_A64_MASK32;
            b &= LIT_A64_MASK32;
        }
        r = sub ? (a - b) : (a + b);
        if (!sf)
            r &= LIT_A64_MASK32;
        if (setflags)
            flags_addsub(m, core, a, b, r, sub, sf);
        if (rd == 31u) {
            if (!setflags)              /* S=1 names XZR, S=0 names SP */
                sp_write(m, core, r);
        } else {
            reg_write(m, core, (int)rd, r);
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
            undef_insn(m, core, next);
            return;
        }
        rn = (insn >> 5) & 31u;
        rm = (insn >> 16) & 31u;
        rd = insn & 31u;
        a = reg_read(m, core, (int)rn);
        b = shift_value(reg_read(m, core, (int)rm), shift, amount, sf);
        if (!sf) {
            a &= LIT_A64_MASK32;
            b &= LIT_A64_MASK32;
        }
        r = sub ? (a - b) : (a + b);
        if (!sf)
            r &= LIT_A64_MASK32;
        if (setflags)
            flags_addsub(m, core, a, b, r, sub, sf);
        reg_write(m, core, (int)rd, r);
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
            undef_insn(m, core, next);
            return;
        }
        rn = (insn >> 5) & 31u;
        rm = (insn >> 16) & 31u;
        rd = insn & 31u;
        a = reg_read(m, core, (int)rn);
        b = shift_value(reg_read(m, core, (int)rm), shift, amount, sf);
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
            flags_nz(m, core, r, sf);
        reg_write(m, core, (int)rd, r);
        return;
    }
    if ((insn & 0x1F000000u) == 0x1B000000u) {  /* MADD / MSUB */
        int sub = (insn >> 15) & 1;
        uint32_t ra = (insn >> 10) & 31u;

        rn = (insn >> 5) & 31u;
        rm = (insn >> 16) & 31u;
        rd = insn & 31u;
        a = reg_read(m, core, (int)rn);
        b = reg_read(m, core, (int)rm);
        if (!sf) {
            a &= LIT_A64_MASK32;
            b &= LIT_A64_MASK32;
        }
        r = a * b;
        if (sub)
            r = reg_read(m, core, (int)ra) - r;
        else
            r += reg_read(m, core, (int)ra);
        if (!sf)
            r &= LIT_A64_MASK32;
        reg_write(m, core, (int)rd, r);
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
            undef_insn(m, core, next);
            return;
        }
        if ((int)immr >= width || (int)imms >= width) {
            undef_insn(m, core, next);
            return;
        }
        rn = (insn >> 5) & 31u;
        rd = insn & 31u;
        a = reg_read(m, core, (int)rn) & width_mask;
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
        reg_write(m, core, (int)rd, r);
        return;
    }
    if ((insn & 0x1FE0FC00u) == 0x1AC00800u
        || (insn & 0x1FE0FC00u) == 0x1AC00C00u) {  /* UDIV/SDIV */
        int is_signed = (insn & 0x400u) != 0;

        rn = (insn >> 5) & 31u;
        rm = (insn >> 16) & 31u;
        rd = insn & 31u;
        a = reg_read(m, core, (int)rn);
        b = reg_read(m, core, (int)rm);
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
        reg_write(m, core, (int)rd, r);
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
        a = reg_read(m, core, (int)rn);
        b = reg_read(m, core, (int)rm);
        amount = (int)(b & (uint64_t)(sf ? 63 : 31));
        r = shift_value(a, kind, amount, sf);
        reg_write(m, core, (int)rd, r);
        return;
    }

    /* Any other word is outside this subset: UNDEFINED.  With a vector
     * table installed this enters the handler; otherwise it halts. */
    undef_insn(m, core, next);
}

/* ----- machine API ---------------------------------------------------- */

void m_clear(M *m) {
    if (m == 0)
        return;
    memset(m, 0, sizeof *m);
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
    for (int i = 0; i < LIT_N; ++i) {
        m->pc[i] = 0;
        m->halted[i] = 0;
    }
    m->done = 0;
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
    /* PC is 32 bits, so the addressable RAM is at most 4 GiB. */
    if (size > 0x100000000ull)
        return 0;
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

void m_set_vbar(M *m, int core, uint64_t vbar) {
    if (m == 0 || core < 0 || core >= LIT_N)
        return;
    m->vbar[core] = vbar;
}

uint64_t m_get_esr(const M *m, int core) {
    if (m == 0 || core < 0 || core >= LIT_N)
        return 0;
    return m->esr[core];
}

uint64_t m_get_elr(const M *m, int core) {
    if (m == 0 || core < 0 || core >= LIT_N)
        return 0;
    return m->elr[core];
}

uint64_t m_get_far(const M *m, int core) {
    if (m == 0 || core < 0 || core >= LIT_N)
        return 0;
    return m->far[core];
}

uint32_t m_get_spsr(const M *m, int core) {
    if (m == 0 || core < 0 || core >= LIT_N)
        return 0;
    return m->spsr[core];
}

void m_set_reg(M *m, int core, int reg, uint64_t value) {
    if (m == 0 || reg < 0 || reg >= LIT_REGS || reg == 31)
        return;
    reg_write(m, core, reg, value);
}

uint64_t m_get_reg(const M *m, int core, int reg) {
    return reg_read(m, core, reg);
}

void m_set_sp(M *m, int core, uint64_t value) {
    if (m == 0)
        return;
    sp_write(m, core, value);
}

uint64_t m_get_sp(const M *m, int core) {
    return sp_read(m, core);
}

void m_set_pc(M *m, int core, uint32_t pc) {
    if (m == 0 || core < 0 || core >= LIT_N)
        return;
    m->pc[core] = pc;
}

uint32_t m_get_pc(const M *m, int core) {
    if (m == 0 || core < 0 || core >= LIT_N)
        return 0;
    return m->pc[core];
}

/* ----- per-hart CPU control ------------------------------------------ */

void m_core_reset(M *m, int core, uint32_t entry) {
    if (m == 0 || core < 0 || core >= LIT_N)
        return;

    /* A CPU reset clears the hart's architectural state, including the
     * graph quartet x0..x3.  A board that resets one hart therefore
     * re-seeds that slot's V/src/gain/weight with m_graph_set_edge() and
     * the appropriate V. */
    for (int r = 0; r < LIT_REGS; ++r)
        m->x[core][r] = 0;
    m->sp[core] = 0;
    m->pc[core] = entry;
    m->nzcv[core] = 0;
    m->halted[core] = 0;
    m->vbar[core] = 0;
    m->elr[core] = 0;
    m->esr[core] = 0;
    m->far[core] = 0;
    m->spsr[core] = 0;
    m->daif[core] = 0;
    m->done = 0;
}

void m_core_start(M *m, int core, uint32_t entry) {
    if (m == 0 || core < 0 || core >= LIT_N)
        return;
    m->pc[core] = entry;
    m->halted[core] = 0;
    m->done = 0;
}

void m_core_stop(M *m, int core) {
    if (m == 0 || core < 0 || core >= LIT_N)
        return;
    m->halted[core] = 1;
    for (int c = 0; c < LIT_N; ++c) {
        if (!m->halted[c])
            return;
    }
    m->done = 1;
}

int m_core_running(const M *m, int core) {
    if (m == 0 || core < 0 || core >= LIT_N)
        return 0;
    return !m->halted[core];
}

int m_running_count(const M *m) {
    int n = 0;

    if (m == 0)
        return 0;
    for (int c = 0; c < LIT_N; ++c)
        n += !m->halted[c];
    return n;
}

/* Execute one official A64 instruction for one live hart.  The PC is an
 * address when RAM is attached; fetch fills the 16 KiB instruction
 * window from that address.  The write reaches every register except x0,
 * which the graph commit overwrites at the end of the cycle. */
static void cpu_issue_one(M *m, int c) {
    uint32_t pc = m->pc[c];
    uint32_t next;
    uint32_t insn;
    uint32_t vec;

    if (m->halted[c])
        return;
    if ((pc & 3u) != 0) {
        if (raise_sync(m, c, 0x21u, 0x21u, 1, pc, pc, &vec))
            m->pc[c] = vec;
        return;
    }
    if (!pc_ok(m, pc) || !fetch_word(m, c, pc, &insn)) {
        if (raise_sync(m, c, 0x21u, 0x05u, 1, pc, pc, &vec))
            m->pc[c] = vec;
        return;
    }
    exec_insn(m, c, insn, &next);
    if (!m->halted[c]) {
        if (!pc_ok(m, next)) {
            uint32_t dfsc = ((next & 3u) != 0) ? 0x21u : 0x05u;

            if (raise_sync(m, c, 0x21u, dfsc, 1,
                           next, next, &vec))
                m->pc[c] = vec;
        } else {
            m->pc[c] = next;
        }
    }
}

/* ----- split machine cycle ------------------------------------------- */

int m_cycle_begin(M *m) {
    if (m == 0 || m->done || graph_cycle_active)
        return 0;

    /* Phase 1: snapshot V and the Hamming weights, then compute V_next
     * from the old V and the F registers as they are at the start of the
     * cycle.  A src/gain written by the A64 phase reconnects the graph on
     * the following cycle. */
    for (int c = 0; c < LIT_N; ++c) {
        graph_old_v[c] = m->x[c][LIT_GRAPH_V];
        graph_old_w[c] = (uint32_t)m->x[c][LIT_GRAPH_WEIGHT];
    }
    for (int c = 0; c < LIT_N; ++c)
        graph_next_v[c] = graph_next_slot(m, c, graph_old_v);

    /* The cycle is also one issue window.  Every slot has p_i = 0
     * because the graph snapshot supplies all operands, so no slot op
     * waits on another.  The host may present harts in any order;
     * execution is out of order, while retirement below is fixed at
     * 0..LIT_N-1.  This is unconditional silicon behavior, not a mode. */
    (void)lit_ooo_begin(LIT_N);

    memset(graph_cycle_arrived, 0, sizeof graph_cycle_arrived);
    graph_cycle_m = m;
    graph_cycle_active = 1;
    return 1;
}

void m_cycle_step(M *m, int core) {
    if (m == 0 || !graph_cycle_active || graph_cycle_m != m)
        return;
    if (core < 0 || core >= LIT_N || graph_cycle_arrived[core])
        return;

    /* This hart's one instruction is its slot op.  The controller admits
     * it; every slot has p_i = 0, so admission always succeeds.  Arrival
     * order is the execution order; commit still retires in slot order. */
    if (!lit_ooo_execute(core))
        return;

    graph_cycle_arrived[core] = 1;
    cpu_issue_one(m, core);
}

uint64_t m_cycle_commit(M *m) {
    uint64_t dist = 0;

    if (m == 0 || !graph_cycle_active || graph_cycle_m != m)
        return 0;

    /* Phase 3: retire the cycle's slot ops in program order.  A hart
     * that was not stepped still owns a graph slot, so its op retires
     * as a no-op; a correct VMM steps every hart.  `lit_ooo_tick()`
     * commits from the head, so the issue order may be arbitrary but
     * the architectural order is exactly 0..LIT_N-1. */
    for (int c = 0; c < LIT_N; ++c)
        if (lit_ooo_state(c) == LIT_OP_READY)
            (void)lit_ooo_execute(c);
    (void)lit_ooo_tick();

    /* Phase 4: graph commit.  Every slot takes its new V, including
     * slots whose hart is halted or was not stepped this cycle.  x0 is
     * architectural V, so an A64 write to x0 is visible to the
     * instruction but is overwritten here. */
    for (int c = 0; c < LIT_N; ++c) {
        m->x[c][LIT_GRAPH_V] = graph_next_v[c];
        dist += (uint64_t)graph_old_w[c]
              * popcount_u64(graph_old_v[c] ^ graph_next_v[c]);
    }
    m->distance = dist;

    graph_cycle_active = 0;
    graph_cycle_m = 0;

    for (int c = 0; c < LIT_N; ++c) {
        if (!m->halted[c])
            return dist;
    }
    m->done = 1;
    return dist;
}

void m_step(M *m) {
    if (m == 0 || m->done)
        return;
    if (!m_cycle_begin(m))
        return;
    for (int c = 0; c < LIT_N; ++c)
        m_cycle_step(m, c);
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

/* Compute one slot from the old V snapshot and the F registers.  The
 * potential at src is multiplied by this slot's gain and assigned
 * straight to its out-edge; there is nothing to sum or merge. */
static uint64_t graph_next_slot(
    const M *m, int i, const uint64_t old_v[LIT_N]
) {
    const uint64_t *x = m->x[i];

    return graph_term(old_v, x[LIT_GRAPH_SRC], x[LIT_GRAPH_GAIN]);
}

void m_graph_init(M *m) {
    if (m == 0)
        return;
    for (int i = 0; i < LIT_N; ++i) {
        uint64_t *x = m->x[i];

        x[LIT_GRAPH_V] = 0;
        x[LIT_GRAPH_SRC] = (uint64_t)i;
        x[LIT_GRAPH_GAIN] = 0;
        x[LIT_GRAPH_WEIGHT] = 1;
    }
}

int m_graph_set_edge(M *m, int i, uint32_t src, uint64_t gain) {
    uint64_t *x;

    if (m == 0 || i < 0 || i >= LIT_N || src >= (uint32_t)LIT_N)
        return 0;
    x = m->x[i];
    x[LIT_GRAPH_SRC] = src;
    x[LIT_GRAPH_GAIN] = gain;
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
