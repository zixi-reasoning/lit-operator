#ifndef HW_LIT_LIT_DTB_H
#define HW_LIT_LIT_DTB_H

#include <stddef.h>
#include <stdint.h>

/* Build a flattened device tree for the lit-soc machine.  Returns the
 * blob size, or 0 if the caller's buffer is too small. */
uint64_t lit_dtb_build(void *buffer, size_t cap, uint64_t ram_size,
                       const char *cmdline,
                       uint64_t initrd_start, uint64_t initrd_end);

#endif
