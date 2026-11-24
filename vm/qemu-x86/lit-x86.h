#ifndef LIT_X86_H
#define LIT_X86_H

#include <stdbool.h>
#include <stdint.h>

struct CPUState;
struct TranslationBlock;

/* Execute one already-translated TB on the LIT group and return the
 * lane-0 TCG exit value.  Must be called instead of tcg_qemu_tb_exec()
 * for a LIT CPU. */
uintptr_t lit_x86_exec_tb(struct CPUState *cpu, struct TranslationBlock *tb);

/* Group port I/O: cluster 0 performs the transaction, hidden clusters
 * replay the value (IN) or skip the write (OUT).  Return true when the
 * LIT layer handled the access.  `env` is a CPUX86State pointer. */
bool lit_x86_group_in(void *env, uint32_t port, int size, uint32_t *value);
bool lit_x86_group_out(void *env, uint32_t port, int size, uint32_t data);

#endif
