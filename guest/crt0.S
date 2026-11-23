/* crt0.S - freestanding entry for LIT ELF guests.
 *
 * x0..x3 are the LIT graph and must never be used as C scratch.
 * The SoC boot protocol already gives each hart a stack; the fallback
 * here only matters if an image is entered by some other loader.
 *
 * main is void main(void): the LIT C ABI has no argument or return
 * registers, because x0..x3 belong to the machine. */

#include "lit_mmio.h"

    .section .text.entry, "ax", @progbits
    .global _start
    .type _start, %function
_start:
    mov     x4, sp
    cbnz    x4, 1f
    adrp    x4, __stack_top
    add     x4, x4, :lo12:__stack_top
    mov     sp, x4
1:
    bl      main

    /* main returned without powering off: exit with code 0.  The
     * address comes from the shared board header, so a future MMIO move
     * cannot leave this fallback pointing at the old page. */
    movz    x4, #(LIT_SOC_EXIT_BASE & 0xffff)
    movk    x4, #((LIT_SOC_EXIT_BASE >> 16) & 0xffff), lsl #16
    movk    x4, #((LIT_SOC_EXIT_BASE >> 32) & 0xffff), lsl #32
    movk    x4, #((LIT_SOC_EXIT_BASE >> 48) & 0xffff), lsl #48
    str     wzr, [x4]
2:
    b       2b
    .size _start, .-_start

    .section .note.GNU-stack, "", @progbits
