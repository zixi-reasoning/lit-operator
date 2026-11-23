/* LIT guest image: one flat image below the per-hart stack area.
 * The SoC boot code puts hart 0 at ELF e_entry and gives every hart a
 * stack near the top of RAM.  Images end below LIT_SOC_IMAGE_LIMIT. */
ENTRY(_start)

SECTIONS
{
    . = 0x00010000;
    __image_start = .;

    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
    }

    .rodata : ALIGN(8) {
        *(.rodata .rodata.*)
    }

    .data : ALIGN(8) {
        *(.data .data.*)
    }

    .bss : ALIGN(8) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    }

    __image_end = .;

    /* Fallback stack if a loader enters without the SoC boot protocol. */
    __stack_top = 0x000C0000;

    /DISCARD/ : {
        *(.comment)
        *(.note .note.*)
        *(.eh_frame .eh_frame_hdr)
    }
}
