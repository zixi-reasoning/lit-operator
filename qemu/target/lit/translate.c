/*
 * QEMU LIT CPU translation
 *
 * There is no private LIT instruction format: the guest bytes are
 * official A64 words and the C model decodes them.  TCG exists here only
 * to reach helper_lit_cycle(), which advances every hart through
 * one machine cycle.  Each translation block therefore holds exactly one
 * call and one exit back to the main loop.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/exec-all.h"
#include "exec/translation-block.h"
#include "exec/translator.h"
#include "exec/helper-proto.h"
#include "exec/helper-gen.h"
#include "tcg/tcg-op.h"

#define HELPER_H "helper.h"
#include "exec/helper-info.c.inc"
#undef HELPER_H

typedef struct DisasContext {
    DisasContextBase base;
} DisasContext;

static void lit_tr_init_disas_context(DisasContextBase *db, CPUState *cs)
{
}

static void lit_tr_tb_start(DisasContextBase *db, CPUState *cs)
{
}

static void lit_tr_insn_start(DisasContextBase *db, CPUState *cs)
{
    tcg_gen_insn_start(db->pc_next);
}

static void lit_tr_translate_insn(DisasContextBase *db, CPUState *cs)
{
    gen_helper_lit_cycle(tcg_env);
    db->pc_next += 4;
    db->is_jmp = DISAS_TOO_MANY;
}

static void lit_tr_tb_stop(DisasContextBase *db, CPUState *cs)
{
    switch (db->is_jmp) {
    case DISAS_NORETURN:
        break;
    case DISAS_TOO_MANY:
        tcg_gen_exit_tb(NULL, 0);
        break;
    default:
        g_assert_not_reached();
    }
}

static const TranslatorOps lit_tr_ops = {
    .init_disas_context = lit_tr_init_disas_context,
    .tb_start = lit_tr_tb_start,
    .insn_start = lit_tr_insn_start,
    .translate_insn = lit_tr_translate_insn,
    .tb_stop = lit_tr_tb_stop,
};

void lit_translate_init(void)
{
}

void lit_translate_code(CPUState *cs, TranslationBlock *tb,
                        int *max_insns, vaddr pc, void *host_pc)
{
    DisasContext dc = { };
    translator_loop(cs, tb, max_insns, pc, host_pc, &lit_tr_ops,
                    &dc.base);
}
