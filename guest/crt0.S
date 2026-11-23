/* crt0.S - freestanding entry for LIT ELF guests.
 *
 * x0..x3 are the LIT graph and must never be used as C scratch.
 * The SoC boot protocol already gives each hart a stack; the fallback
 * here only matters if an image is entered by some other loader.
 *
 * main is void main(void): the LIT C ABI has no argument or return
 * registers, because x0..x3 belong to the machine. */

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

    /* main returned without powering off: exit with code 0. */
    movz    x4, #0x4000, lsl #16
    add     x4, x4, #0x3000
    str     wzr, [x4]
2:
    b       2b
    .size _start, .-_start

    .section .note.GNU-stack, "", @progbits
