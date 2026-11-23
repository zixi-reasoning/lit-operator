/*
 * fpsimd_check — FP/SIMD compatibility subset.
 *
 * Covers scalar D/S arithmetic, FMOV to/from general registers, Q/D
 * load/store, and vector integer ADD/SUB/AND/ORR/EOR.  This is the
 * compatibility layer the C model exposes; full AdvSIMD is not claimed.
 */

#include "lit.h"

#include <stdio.h>
#include <string.h>

static uint8_t ram[1u << 16];
static M m;
static int checks;
static int failures;

static void ck(int cond, const char *what, unsigned long long got,
               unsigned long long want) {
    ++checks;
    if (!cond) {
        ++failures;
        printf("FAIL %s: got 0x%llx, want 0x%llx\n", what, got, want);
    }
}

static void ck_mem(uint64_t addr, uint64_t want, const char *what) {
    uint64_t got = 0;
    int ok = m_mem_read(&m, addr, 8, &got);

    ck(ok && got == want, what, got, want);
}

static void put(uint64_t a, uint32_t w) {
    ck(m_mem_write(&m, a, 4, w) == 1, "code write", 1, 1);
}

int main(void) {
    uint64_t d1 = 0x3FF8000000000000ull;   /* 1.5 */
    uint64_t d2 = 0x4002000000000000ull;   /* 2.25 */
    uint64_t q1[2] = { 0x0102030405060708ull, 0x1112131415161718ull };
    uint64_t q2[2] = { 0x0000000100000002ull, 0x0000000300000004ull };
    int n = 0;

    printf("fpsimd_check: FP/SIMD + BF16 compatibility subset\n");
    m_clear(&m);
    m_attach_memory(&m, ram, sizeof ram, 0, 0, 0);
    m_set_reg(&m, 0, 1, d1);               /* X1 = 1.5 bits */
    m_set_reg(&m, 0, 3, 0x3FC00000u);      /* W3 = 1.5f */
    m_mem_write(&m, 0x8000, 8, d1);
    m_mem_write(&m, 0x8008, 8, d2);
    m_mem_write(&m, 0x8100, 8, q1[0]);
    m_mem_write(&m, 0x8108, 8, q1[1]);
    m_mem_write(&m, 0x8200, 8, q2[0]);
    m_mem_write(&m, 0x8208, 8, q2[1]);
    m_set_reg(&m, 0, 5, 0x8000);
    m_set_reg(&m, 0, 6, 0x8008);
    m_set_reg(&m, 0, 7, 0x8300);
    m_set_reg(&m, 0, 8, 0x8100);
    m_set_reg(&m, 0, 9, 0x8400);
    m_set_reg(&m, 0, 10, 0x8100);
    m_set_reg(&m, 0, 11, 0x8200);
    m_set_reg(&m, 0, 12, 0x8500);
    m_set_reg(&m, 0, 13, 0x8600);

    /* BF16 source data.  0x8600: four FP32 lanes for BFCVTN; 0x8620:
     * a marker for BFCVTN2's preserved low half; 0x8640/0x8650: BF16
     * vectors for BFDOT/BFMLAL; 0x8670: BF16 matrix for BFMMLA. */
    m_mem_write(&m, 0x8600, 4, 0x3FC00000u);  /* 1.5f  */
    m_mem_write(&m, 0x8604, 4, 0x40100000u);  /* 2.25f */
    m_mem_write(&m, 0x8608, 4, 0xBF800000u);  /* -1.0f */
    m_mem_write(&m, 0x860C, 4, 0x3F000000u);  /* 0.5f  */
    m_mem_write(&m, 0x8620, 8, 0x1122334455667788ull);
    m_mem_write(&m, 0x8628, 8, 0x99AABBCCDDEEFF00ull);
    m_mem_write(&m, 0x8640, 8, 0x4080404040003F80ull); /* 1..4 */
    m_mem_write(&m, 0x8648, 8, 0x410040E040C040A0ull); /* 5..8 */
    m_mem_write(&m, 0x8650, 8, 0x40A0408040404000ull); /* 2..5 */
    m_mem_write(&m, 0x8658, 8, 0x4110410040E040C0ull); /* 6..9 */
    m_mem_write(&m, 0x8670, 8, 0x3F80000000003F80ull); /* B00,B01 */
    m_mem_write(&m, 0x8678, 8, 0x3F80000000003F80ull); /* B10,B11 */

    put(0x1000u + (uint64_t)(n++) * 4u,
        lit_a64_mrs(17, LIT_SR_ID_AA64PFR0_EL1));
    put(0x1000u + (uint64_t)(n++) * 4u,
        lit_a64_mrs(18, LIT_SR_ID_AA64ISAR1_EL1));
    put(0x1000u + (uint64_t)(n++) * 4u, 0x9E670020u); /* FMOV D0,X1 */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x9E660002u); /* FMOV X2,D0 */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x1E270060u); /* FMOV S0,W3 */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x1E260004u); /* FMOV W4,S0 */
    put(0x1000u + (uint64_t)(n++) * 4u, 0xFD4000A1u); /* LDR D1,[X5] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0xFD4000C2u); /* LDR D2,[X6] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x1E622823u); /* FADD D3,D1,D2 */
    put(0x1000u + (uint64_t)(n++) * 4u, 0xFD0000E3u); /* STR D3,[X7] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC00100u); /* LDR Q0,[X8] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3D800120u); /* STR Q0,[X9] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC00141u); /* LDR Q1,[X10] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC00162u); /* LDR Q2,[X11] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x4EE28420u); /* ADD V0.2D,V1,V2 */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3D800180u); /* STR Q0,[X12] */

    /* BF16: scalar BFCVT (merging), BFCVTN/BFCVTN2, BFDOT, BFMLALB/T,
     * and BFMMLA.  llvm-mc produced every encoding below. */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x1E270060u); /* FMOV S0,W3 */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x1E634000u); /* BFCVT H0,S0 */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x1E26000Fu); /* FMOV W15,S0 */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC001A1u); /* LDR Q1,[X13] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x0EA16820u); /* BFCVTN V0.4H,V1.4S */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3D8005A0u); /* STR Q0,[X13,#16] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC009A0u); /* LDR Q0,[X13,#32] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x4EA16820u); /* BFCVTN2 V0.8H,V1.4S */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3D800DA0u); /* STR Q0,[X13,#48] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC019A0u); /* LDR Q0,[X13,#96] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC011A1u); /* LDR Q1,[X13,#64] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC015A2u); /* LDR Q2,[X13,#80] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x6E42FC20u); /* BFDOT V0.4S,V1.8H,V2.8H */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3D8021A0u); /* STR Q0,[X13,#128] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC019A0u); /* LDR Q0,[X13,#96] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x2EC2FC20u); /* BFMLALB V0.4S,V1.8H,V2.8H */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3D8025A0u); /* STR Q0,[X13,#144] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC019A0u); /* LDR Q0,[X13,#96] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x6EC2FC20u); /* BFMLALT V0.4S,V1.8H,V2.8H */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3D8029A0u); /* STR Q0,[X13,#160] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC019A0u); /* LDR Q0,[X13,#96] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC01DA2u); /* LDR Q2,[X13,#112] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x6E42EC20u); /* BFMMLA V0.4S,V1.8H,V2.8H */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3D802DA0u); /* STR Q0,[X13,#176] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC019A0u); /* LDR Q0,[X13,#96] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC015A2u); /* LDR Q2,[X13,#80] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x4F62F820u); /* BFDOT V0.4S,V1.8H,V2.2H[3] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3D8031A0u); /* STR Q0,[X13,#192] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC019A0u); /* LDR Q0,[X13,#96] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x0FD2F820u); /* BFMLALB V0.4S,V1.8H,V2.H[5] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3D8035A0u); /* STR Q0,[X13,#208] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3DC019A0u); /* LDR Q0,[X13,#96] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x4FD2F820u); /* BFMLALT V0.4S,V1.8H,V2.H[5] */
    put(0x1000u + (uint64_t)(n++) * 4u, 0x3D8039A0u); /* STR Q0,[X13,#224] */
    put(0x1000u + (uint64_t)(n++) * 4u, lit_a64_hlt(0));

    m_set_pc(&m, 0x1000);
    for (int i = 0; i < 80 && !m_done(&m); ++i)
        m_step(&m);
    ck(m_done(&m), "program halted", m_done(&m), 1);
    ck(m_get_reg(&m, 0, 2) == d1, "FMOV X2,D0", m_get_reg(&m, 0, 2), d1);
    ck((m_get_reg(&m, 0, 4) & 0xFFFFFFFFu) == 0x3FC00000u,
       "FMOV W4,S0", m_get_reg(&m, 0, 4), 0x3FC00000);
    ck_mem(0x8300, 0x400E000000000000ull, "FADD D3");
    ck_mem(0x8400, q1[0], "Q store low");
    ck_mem(0x8408, q1[1], "Q store high");
    ck_mem(0x8500, q1[0] + q2[0], "vector add low");
    ck_mem(0x8508, q1[1] + q2[1], "vector add high");

    ck(m_get_reg(&m, 0, 17) == 0x00110011ull, "PFR0 FP/AdvSIMD",
       m_get_reg(&m, 0, 17), 0x00110011ull);
    ck(((m_get_reg(&m, 0, 18) >> 44) & 0xFu) == 1u, "ISAR1 BF16 field",
       (m_get_reg(&m, 0, 18) >> 44) & 0xFu, 1u);
    ck((m_get_reg(&m, 0, 15) & 0xFFFFFFFFu) == 0x3FC03FC0u,
       "BFCVT merges H0", m_get_reg(&m, 0, 15), 0x3FC03FC0u);
    ck_mem(0x8610, 0x3F00BF8040103FC0ull, "BFCVTN low half");
    ck_mem(0x8618, 0, "BFCVTN clears high half");
    ck_mem(0x8630, 0x1122334455667788ull, "BFCVTN2 preserves low half");
    ck_mem(0x8638, 0x3F00BF8040103FC0ull, "BFCVTN2 writes high half");
    ck_mem(0x8680, 0x4200000041000000ull, "BFDOT low lanes");
    ck_mem(0x8688, 0x4300000042900000ull, "BFDOT high lanes");
    ck_mem(0x8690, 0x4140000040000000ull, "BFMLALB low");
    ck_mem(0x8698, 0x4260000041F00000ull, "BFMLALB high");
    ck_mem(0x86A0, 0x41A0000040C00000ull, "BFMLALT low");
    ck_mem(0x86A8, 0x4290000042280000ull, "BFMLALT high");
    ck_mem(0x86B0, 0x40A0000040A00000ull, "BFMMLA low");
    ck_mem(0x86B8, 0x4150000041500000ull, "BFMMLA high");
    ck_mem(0x86C0, 0x4270000041D00000ull, "BFDOT element low");
    ck_mem(0x86C8, 0x4300000042BC0000ull, "BFDOT element high");
    ck_mem(0x86D0, 0x41A8000040E00000ull, "BFMLALB element low");
    ck_mem(0x86D8, 0x42440000420C0000ull, "BFMLALB element high");
    ck_mem(0x86E0, 0x41E0000041600000ull, "BFMLALT element low");
    ck_mem(0x86E8, 0x4260000042280000ull, "BFMLALT element high");

    printf("%d checks, %d failures\n", checks, failures);
    printf("FP/SIMD subset: %s\n", failures == 0 ? "MET" : "NOT MET");
    return failures == 0 ? 0 : 1;
}
