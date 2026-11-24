/* LIT SoC bare-metal ELF.  Loaded by GRUB multiboot2 at 1 MiB. */
ENTRY(_start)

SECTIONS
{
    . = 1M;

    .multiboot2 : {
        KEEP(*(.multiboot2))
    }

    .text : {
        *(.text*)
    }

    .rodata : {
        *(.rodata*)
    }

    .data : {
        *(.data*)
    }

    .bss : ALIGN(4096) {
        *(.bss.boot)
        *(.bss*)
        *(COMMON)
    }

    /DISCARD/ : {
        *(.note*)
        *(.comment*)
        *(.eh_frame*)
    }
}
