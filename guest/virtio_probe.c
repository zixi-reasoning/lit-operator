/* virtio_probe.c — verify QEMU's virtio-mmio transport is reachable. */
#include "lit_guest.h"

#define QEMU_VIRTIO_BASE 0x200010000ull

int main(void) {
    volatile uint32_t *p =
        (volatile uint32_t *)(uintptr_t)QEMU_VIRTIO_BASE;

    if (p[0] == 0x74726976u) {
        lit_putc('V');
        lit_putc('\n');
    } else {
        lit_putc('F');
        lit_putc('\n');
    }
    lit_exit(0x600D);
    return 0;
}
