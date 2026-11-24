/* LIT SoC bare-metal multiboot2 entry.
 *
 * GRUB enters in 32-bit protected mode with %eax = 0x36d76289 and
 * %ebx = multiboot2 information physical address.  Set up identity
 * paging for the first 4 GiB with 2 MiB pages, enter long mode, and
 * call lit_main().
 */
    .set MB2_MAGIC, 0xe85250d6

    .section .multiboot2, "a"
    .align 8
mb_header:
    .long MB2_MAGIC
    .long 0
    .long mb_header_end - mb_header
    .long -(MB2_MAGIC + 0 + (mb_header_end - mb_header))
    /* end tag */
    .short 0
    .short 0
    .long 8
mb_header_end:

    .section .text
    .code32
    .global _start
    .type _start, @function
_start:
    cli
    cld
    movl %ebx, boot_mb_info
    movl $stack_top, %esp

    /* Zero PML4, PDPT and four PDs (six 4 KiB pages). */
    movl $pml4, %edi
    xorl %eax, %eax
    movl $(6 * 1024), %ecx
    rep stosl

    /* PML4[0] -> PDPT */
    movl $pdpt, %eax
    orl $3, %eax
    movl %eax, pml4
    movl $0, pml4 + 4

    /* PDPT[0..3] -> pd0..pd3 */
    movl $pd0, %eax
    orl $3, %eax
    movl %eax, pdpt
    movl $0, pdpt + 4
    movl $pd1, %eax
    orl $3, %eax
    movl %eax, pdpt + 8
    movl $0, pdpt + 12
    movl $pd2, %eax
    orl $3, %eax
    movl %eax, pdpt + 16
    movl $0, pdpt + 20
    movl $pd3, %eax
    orl $3, %eax
    movl %eax, pdpt + 24
    movl $0, pdpt + 28

    /* 4 x 512 huge pages = 4 GiB identity map. */
    movl $pd0, %edi
    xorl %ebx, %ebx
    movl $2048, %ecx
1:
    movl %ebx, %eax
    orl $0x83, %eax
    movl %eax, (%edi)
    movl $0, 4(%edi)
    addl $0x200000, %ebx
    addl $8, %edi
    loop 1b

    movl %cr4, %eax
    orl $0x620, %eax                /* PAE | OSFXSR | OSXMMEXCPT */
    movl %eax, %cr4

    movl $pml4, %eax
    movl %eax, %cr3

    movl $0xc0000080, %ecx          /* IA32_EFER */
    rdmsr
    orl $0x100, %eax                /* LME */
    wrmsr

    movl %cr0, %eax
    orl $0x80000001, %eax           /* PG | PE */
    movl %eax, %cr0

    lgdt gdt_desc
    ljmpl $0x08, $long_mode

    .code64
long_mode:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    xorw %ax, %ax
    movw %ax, %fs
    movw %ax, %gs
    movq $stack_top, %rsp
    movl boot_mb_info(%rip), %edi
    call lit_main

2:
    cli
    hlt
    jmp 2b

    .section .rodata
    .align 8
gdt:
    .quad 0
    .quad 0x00af9a000000ffff        /* 64-bit code, DPL 0 */
    .quad 0x00af92000000ffff        /* 64-bit data, DPL 0 */
gdt_end:
gdt_desc:
    .word gdt_end - gdt - 1
    .long gdt

    .section .data
    .align 4
boot_mb_info:
    .long 0

    .section .bss.boot, "aw", @nobits
    .align 4096
pml4:
    .skip 4096
pdpt:
    .skip 4096
pd0:
    .skip 4096
pd1:
    .skip 4096
pd2:
    .skip 4096
pd3:
    .skip 4096
    .align 16
stack_bottom:
    .skip 65536
stack_top:
