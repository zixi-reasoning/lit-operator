/*
 * QEMU LIT CPU QOM header
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TARGET_LIT_CPU_QOM_H
#define TARGET_LIT_CPU_QOM_H

#include "hw/core/cpu.h"

#define TYPE_LIT_CPU "lit-cpu"

OBJECT_DECLARE_CPU_TYPE(LitCPU, LitCPUClass, LIT_CPU)

#define LIT_CPU_TYPE_SUFFIX "-" TYPE_LIT_CPU
#define LIT_CPU_TYPE_NAME(name) (name LIT_CPU_TYPE_SUFFIX)

#endif /* TARGET_LIT_CPU_QOM_H */
