/*
 * LIT CPU parameters
 *
 * The board has one flat 32-bit address space: 1 MiB of RAM at zero and
 * MMIO at 0x4000_0000.  Guest instructions and data share that space.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef LIT_CPU_PARAM_H
#define LIT_CPU_PARAM_H

#define TARGET_PAGE_BITS 12
#define TARGET_PHYS_ADDR_SPACE_BITS 32
#define TARGET_VIRT_ADDR_SPACE_BITS 32

#define TCG_GUEST_DEFAULT_MO 0

#endif /* LIT_CPU_PARAM_H */
