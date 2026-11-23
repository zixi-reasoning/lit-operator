/*
 * LIT CPU parameters
 *
 * The CPU has one flat 64-bit address space.  This board still maps
 * 1 MiB of RAM at zero and MMIO at 0x2_0000_0000 (8 GiB); the 40-bit
 * target physical/virtual width covers that window and matches the
 * model's widened PC.  QEMU does not own a >1 MiB RAM backend yet.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef LIT_CPU_PARAM_H
#define LIT_CPU_PARAM_H

#define TARGET_PAGE_BITS 12
#define TARGET_PHYS_ADDR_SPACE_BITS 40
#define TARGET_VIRT_ADDR_SPACE_BITS 40

#define TCG_GUEST_DEFAULT_MO 0

#endif /* LIT_CPU_PARAM_H */
